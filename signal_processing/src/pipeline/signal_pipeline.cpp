// signal_pipeline.cpp
#include "pipeline/signal_pipeline.h"

#include <algorithm>
#include <cmath>
#include <string>

namespace elevsafe::sp {

// ---------------------------------------------------------------------------
// 생성자: 설정으로 부품을 한 번 준비
// 멤버는 헤더에 선언한 순서대로 초기화된다 (순서가 다르면 컴파일러가 경고)
// ---------------------------------------------------------------------------
SignalPipeline::SignalPipeline(const Config& cfg)
    : transform_(SensorPose::fromConfig(cfg)),
      polar_(PolarGridConfig::fromConfig(cfg)),
      roi_(ROIConfig::fromConfig(cfg)),
      bg_(BackgroundConfig::fromConfig(cfg)),
      outlier_(OutlierConfig::fromConfig(cfg)),
      dbscan_(DBSCANConfig::fromConfig(cfg)),
      splitter_(PeakSplitConfig::fromConfig(cfg)),
      ghost_(GhostFilterConfig::fromConfig(cfg)),
      door_est_(DoorStateConfig::fromConfig(cfg)) {
    // 설정 검사: ROI 범위와 문 상태 설정이 둘 다 말이 되어야 사용 가능
    // (추정기는 자기 설정을 밖으로 안 보여 주니, 같은 설정을 한 번 더 읽어 검사)
    ok_ = roi_.config().isValid() && DoorStateConfig::fromConfig(cfg).isValid();

    // 배경 맵: 경로가 있고 불러오기에 성공했을 때만 사용
    const std::string map_path = cfg.getPath("background.map_path", "");
    use_bg_ = !map_path.empty() && bg_.load(map_path);
}

// ---------------------------------------------------------------------------
// 프레임 하나 처리
// ---------------------------------------------------------------------------
PipelineResult SignalPipeline::process(const FrameData& frame, const FrameContext& ctx,
                                       Frame* processed_points) {
    (void)ctx;  // 지금은 참고만 (나중에 백엔드 문 상태를 쓰는 규칙이 생기면 사용)

    // 복사본으로 작업: A 가 넘긴 frame 은 그대로 두기
    Frame pts = frame.points;
    polar_.assignBins(pts);    // 격자 번호 (센서 좌표 기준이라 변환 전에)
    transform_.apply(pts);     // 센서 좌표 → 엘리베이터 좌표

    // 문 상태 추정: ROI 가 문 너머 점을 지우기 전에
    DoorState ds = door_est_.update(pts);

    // ROI
    ROIStats rs;
    Frame kept = roi_.filter(pts, &rs);
    stats_.roi += rs;

    // 정적 배경 제거
    if (use_bg_) {
        BGStats bs;
        kept = bg_.filter(kept, &bs);
        stats_.bg.input   += bs.input;
        stats_.bg.removed += bs.removed;
    }

    // Step 3: 허공 노이즈 제거 (RCS, SOR)
    OutlierStats os;
    kept = outlier_.filter(kept, &os);
    stats_.outlier.input += os.input;
    stats_.outlier.rcs_removed += os.rcs_removed;
    stats_.outlier.sor_removed += os.sor_removed;

    // DBSCAN: 점마다 덩어리 번호 기록
    const ClusteringResult cr = dbscan_.cluster(kept);
    // 봉우리를 찾으려면 점의 좌표와 DBSCAN 번호가 둘 다 필요함. 
    const SplitResult sr = splitter_.split(kept, cr);
    // 점 단위의 CSV에도 나눈 뒤의 번호가 저장되도록 sr을 사용
    for (std::size_t i = 0; i < kept.size(); ++i) {
        kept[i].cluster_id = sr.labels[i];
        if (sr.labels[i] == -1) stats_.noise++;
    }
    // 규칙이 실제로 몇 번 작동했는지 숫자로 확인하기 위함. 
    stats_.clusters += static_cast<std::size_t>(sr.num_clusters);
    stats_.splits += static_cast<std::size_t>(sr.split_count);

    // 합쳐짐 의심 덩어리 수 세기
    for(char m : sr.maybe_merged){
        if(m) stats_.merged++;
    }
    stats_.frames++;

    // 결과 만들기
    PipelineResult r;
    r.frame_id = frame.frame_id;
    r.timestamp_us = frame.timestamp_us;
    r.clusters = summarize(kept, sr);          // kept 를 넘기기 전에 요약부터!

    // 문 상태 (2-1): 사람이 문을 가로질러 지나갔으면 문은 열려 있음.
    // 유령 거르기(HALL 문 규칙)가 바뀐 상태를 쓰도록 그 전에, 거르기 전 덩어리로 봄
    //   문이 움직이는 동안은 추적을 비움 → 닫힌 뒤에는 닫힌 뒤의 관측만으로 판단
    if (door_est_.config().passage_enabled) {
        if (door_est_.moving()) passage_.reset();
        else if (passage_.update(r.clusters, frame.timestamp_us, door_est_.config()))
            ds = door_est_.markPassage();
    }

    // 유령 거르기: 걸린 덩어리는 결과에서 빼고, 그 점은 노이즈(-1)로 표시
    if (ghost_.enabled) {
        std::vector<char> drop(static_cast<std::size_t>(sr.num_clusters), 0);
        std::vector<Cluster> keep;
        keep.reserve(r.clusters.size());
        for (const Cluster& c : r.clusters) {
            if (ghost_.isGhost(c, ds)) {
                drop[static_cast<std::size_t>(c.cluster_id)] = 1;
                stats_.ghosts++;
            } else {
                keep.push_back(c);
            }
        }
        r.clusters = std::move(keep);
        for (auto& p : kept)
            if (p.cluster_id >= 0 && drop[static_cast<std::size_t>(p.cluster_id)]) p.cluster_id = -1;
    }
    r.estimated_door_state = ds;
    r.hall_enabled = roi_.config().hall_enabled;

    // 오프라인용 점 출력 (요약이 끝났으니 이제 넘겨도 됨)
    if (processed_points != nullptr) *processed_points = std::move(kept);
    return r;
}

// ---------------------------------------------------------------------------
// 문 상태 (2-1): 사람 통과 추적
// ---------------------------------------------------------------------------
bool PassageTracker::update(const std::vector<Cluster>& clusters, std::int64_t t_us,
                            const DoorStateConfig& c) {
    const auto us = [](float s) { return static_cast<std::int64_t>(s * 1e6f); };

    // 1. 오래 안 보인 줄 지우기
    tracks_.erase(std::remove_if(tracks_.begin(), tracks_.end(),
                      [&](const Track& t) { return t_us - t.last_us > us(c.passage_max_gap_s); }),
                  tracks_.end());

    // 2. 이번 프레임 후보: 서 있는 사람 크기, 문 폭 근처
    std::vector<const Cluster*> cand;
    for (const Cluster& k : clusters)
        if (k.num_points >= c.passage_min_points && k.z_top >= c.passage_min_ztop &&
            std::fabs(k.cx) <= c.passage_x)
            cand.push_back(&k);

    // 거울상 확인: 문짝 면 대칭 위치(캐빈 쪽)에 덩어리가 있으면 이 승강장 덩어리는 거울상일 수 있음
    const auto mirrored = [&](const Cluster& h) {
        const float my = 2.0f * c.passage_mirror_y - h.cy;
        for (const Cluster& k : clusters) {
            if (&k == &h || k.num_points < c.passage_mirror_min_points) continue;
            if (std::hypot(k.cx - h.cx, k.cy - my) <= c.passage_mirror_r) return true;
        }
        return false;
    };

    // 3. 가까운 줄에 잇기 (가까운 쌍부터, 한 줄에 하나)
    std::vector<char> used_t(tracks_.size(), 0), used_c(cand.size(), 0);
    struct Pair { float d; std::size_t ti, ci; };
    std::vector<Pair> pairs;
    for (std::size_t ti = 0; ti < tracks_.size(); ++ti)
        for (std::size_t ci = 0; ci < cand.size(); ++ci) {
            const float d = std::hypot(cand[ci]->cx - tracks_[ti].x, cand[ci]->cy - tracks_[ti].y);
            if (d <= c.passage_gate) pairs.push_back({d, ti, ci});
        }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.d < b.d; });
    std::vector<std::pair<std::size_t, std::size_t>> links;
    for (const Pair& p : pairs) {
        if (used_t[p.ti] || used_c[p.ci]) continue;
        used_t[p.ti] = used_c[p.ci] = 1;
        links.push_back({p.ti, p.ci});
    }
    for (std::size_t ci = 0; ci < cand.size(); ++ci)
        if (!used_c[ci]) {
            tracks_.push_back(Track{});
            links.push_back({tracks_.size() - 1, ci});
        }

    // 4. 관측 기록, 통과 확인
    bool passed = false;
    for (const auto& [ti, ci] : links) {
        Track& t = tracks_[ti];
        const Cluster& k = *cand[ci];
        t.x = k.cx; t.y = k.cy; t.last_us = t_us;
        if (k.cy >= c.passage_cabin_y) { t.cabin_seen = true; t.cabin_us = t_us; }
        if (k.cy <= c.passage_hall_y) {
            if (!t.in_hall) {                              // 새 승강장 구간 시작
                t.in_hall = true;
                t.hall_obs = t.hall_real = 0;
                t.hall_first_us = t_us;
            }
            ++t.hall_obs;
            if (!mirrored(k)) ++t.hall_real;
            t.hall_last_us = t_us;
        } else {
            t.in_hall = false;                             // 구간은 끝나도 기록은 남김 (승강장 → 캐빈 탑승)
        }
        if (!t.cabin_seen || t.hall_obs == 0) continue;
        // 캐빈 쪽 관측과 승강장 구간 사이 시간 (하차: 캐빈이 먼저, 탑승: 승강장이 먼저)
        const std::int64_t gap = t.cabin_us < t.hall_first_us ? t.hall_first_us - t.cabin_us
                               : t.cabin_us > t.hall_last_us  ? t.cabin_us - t.hall_last_us : 0;
        const bool long_enough = t.hall_last_us - t.hall_first_us >= us(c.passage_hall_min_s);
        const bool real = t.hall_real >= c.passage_hall_frames &&
                          static_cast<float>(t.hall_real) >= c.passage_real_ratio * static_cast<float>(t.hall_obs);
        if (long_enough && real && gap <= us(c.passage_cross_s)) {
            passed = true;
            t.cabin_seen = false;  t.in_hall = false;  t.hall_obs = t.hall_real = 0;   // 한 번 알린 뒤 처음부터
        }
    }
    return passed;
}

// ---------------------------------------------------------------------------
// 유령 거르기
// ---------------------------------------------------------------------------
GhostFilterConfig GhostFilterConfig::fromConfig(const Config& cfg) {
    GhostFilterConfig g;
    g.enabled = cfg.getFloat("ghost_filter.enable", 0.0f) != 0.0f;
    g.min_points = static_cast<int>(cfg.getFloat("ghost_filter.min_points", static_cast<float>(g.min_points)));
    g.zone_points = static_cast<int>(cfg.getFloat("ghost_filter.zone_points", static_cast<float>(g.zone_points)));
    g.back_y = cfg.getFloat("ghost_filter.back_y", g.back_y);
    g.sensor_radius = cfg.getFloat("ghost_filter.sensor_radius", g.sensor_radius);
    g.hall_needs_open = cfg.getFloat("ghost_filter.hall_needs_open", 0.0f) != 0.0f;
    g.door_band = cfg.getFloat("ghost_filter.door_band", 0.0f) != 0.0f;
    g.door_y_min = cfg.getFloat("ghost_filter.door_y_min", g.door_y_min);
    g.door_y_max = cfg.getFloat("ghost_filter.door_y_max", g.door_y_max);
    g.door_x = cfg.getFloat("ghost_filter.door_x", g.door_x);
    g.door_leaf = cfg.getFloat("ghost_filter.door_leaf", 0.0f) != 0.0f;
    g.leaf_ztop = cfg.getFloat("ghost_filter.leaf_ztop", g.leaf_ztop);
    g.leaf_zp50 = cfg.getFloat("ghost_filter.leaf_zp50", g.leaf_zp50);
    g.leaf_zp10 = cfg.getFloat("ghost_filter.leaf_zp10", g.leaf_zp10);
    g.leaf_x = cfg.getFloat("ghost_filter.leaf_x", g.leaf_x);
    g.leaf_y_min = cfg.getFloat("ghost_filter.leaf_y_min", g.leaf_y_min);
    g.leaf_y_max = cfg.getFloat("ghost_filter.leaf_y_max", g.leaf_y_max);
    g.sensor_x = cfg.getFloat("sensor.tx", 0.0f);
    g.sensor_y = cfg.getFloat("sensor.ty", 0.0f);
    return g;
}

bool GhostFilterConfig::isGhost(const Cluster& c) const {
    if (c.num_points < min_points) return true;
    if (door_leaf && c.z_top >= leaf_ztop && c.z_p50 >= leaf_zp50 && c.z_p10 >= leaf_zp10 && std::fabs(c.cx) <= leaf_x &&
        c.cy >= leaf_y_min && c.cy <= leaf_y_max)
        return true;   // 문짝·문틀 (점이 거의 다 문 위쪽)
    const bool in_door = door_band && c.cy >= door_y_min && c.cy <= door_y_max && std::fabs(c.cx) <= door_x;
    const bool in_zone = c.cy >= back_y ||
                         std::hypot(c.cx - sensor_x, c.cy - sensor_y) <= sensor_radius ||
                         in_door;
    return in_zone && c.num_points < zone_points;
}

bool GhostFilterConfig::isGhost(const Cluster& c, DoorState door) const {
    if (isGhost(c)) return true;
    if (!hall_needs_open || c.zone != Zone::HALL) return false;
    const bool open_family = door == DoorState::OPEN || door == DoorState::OPENING || door == DoorState::CLOSING;
    return !open_family;
}

// ---------------------------------------------------------------------------
// 덩어리 요약 (Step 5 최소판)
// ---------------------------------------------------------------------------
std::vector<Cluster> SignalPipeline::summarize(const Frame& points, const SplitResult& sr) {
    const int n_cl = sr.num_clusters;
    std::vector<Cluster> out(n_cl);
    if (n_cl == 0) return out;

    // 덩어리마다 모아 둘 것 (합은 double 로: float 로 수백 번 더하면 오차가 쌓임)
    std::vector<double> sx(n_cl, 0.0), sy(n_cl, 0.0), sz(n_cl, 0.0), sd(n_cl, 0.0);
    std::vector<double> sd2(n_cl, 0.0), sp(n_cl, 0.0);   // 도플러 제곱 합, power 합
    std::vector<int> n_door(n_cl, 0), n_cabin(n_cl, 0);
    std::vector<int> n_hall(n_cl, 0);    
    std::vector<std::vector<float>> zs(n_cl);   // z_top 계산용 높이 목록

    // 1. 점을 한 번 훑으며 모으기
    for (std::size_t i = 0; i < points.size(); ++i) {
        const int k = sr.labels[i];
        if (k < 0) continue;                    // 노이즈는 건너뜀
        const RadarPoint& p = points[i];
        Cluster& c = out[k];

        // 범위: 첫 점이면 그 점으로 시작, 아니면 넓혀 가기
        if (c.num_points == 0) {
            c.x_min = c.x_max = p.x;
            c.y_min = c.y_max = p.y;
            c.z_min = c.z_max = p.z;
        } else {
            c.x_min = std::min(c.x_min, p.x);  c.x_max = std::max(c.x_max, p.x);
            c.y_min = std::min(c.y_min, p.y);  c.y_max = std::max(c.y_max, p.y);
            c.z_min = std::min(c.z_min, p.z);  c.z_max = std::max(c.z_max, p.z);
        }

        sx[k] += p.x;  sy[k] += p.y;  sz[k] += p.z;  sd[k] += p.doppler;
        sd2[k] += static_cast<double>(p.doppler) * p.doppler;  sp[k] += p.power;
        if (p.zone == Zone::DOOR)  n_door[k]++;
        if (p.zone == Zone::CABIN) n_cabin[k]++;
        if (p.zone == Zone::HALL)  n_hall[k]++;
        zs[k].push_back(p.z);
        c.num_points++;
    }

    // 2. 덩어리마다 마무리
    for (int k = 0; k < n_cl; ++k) {
        Cluster& c = out[k];
        c.cluster_id = k;
        if (c.num_points == 0) continue;        // 안전장치 (DBSCAN 이 빈 번호를 주진 않음)

        const double n = static_cast<double>(c.num_points);
        c.cx = static_cast<float>(sx[k] / n);
        c.cy = static_cast<float>(sy[k] / n);
        c.cz = static_cast<float>(sz[k] / n);
        c.mean_doppler = static_cast<float>(sd[k] / n);
        // 표준편차 = sqrt(제곱의 평균 − 평균의 제곱). 반올림 오차로 음수가 되지 않게 0으로 막음
        const double m = sd[k] / n;
        c.doppler_std = static_cast<float>(std::sqrt(std::max(0.0, sd2[k] / n - m * m)));
        c.power_sum = static_cast<float>(sp[k]);

        // 가장 많은 zone. 같으면 DOOR > CABIN > HALL 순으로 우선
        if (n_door[k] >= n_cabin[k] && n_door[k] >= n_hall[k])  c.zone = Zone::DOOR;
        else if (n_cabin[k] >= n_hall[k])                       c.zone = Zone::CABIN;
        else                                                    c.zone = Zone::HALL;

        // z_top: 상위 95% 높이 (가장 가까운 순위 방식)
        // 예: 점 40개 → ceil(38) - 1 = 37번째(0부터) = 위에서 3번째
        std::vector<float>& z = zs[k];
        int idx = static_cast<int>(std::ceil(0.95 * z.size())) - 1;
        idx = std::max(0, std::min(idx, static_cast<int>(z.size()) - 1));
        std::nth_element(z.begin(), z.begin() + idx, z.end());
        c.z_top = z[idx];
        // z_p10, z_p50: z_top과 같은 "가장 가까운 순위" 방식
        auto rank = [&z](double q) {
            int i = static_cast<int>(std::ceil(q * z.size())) - 1;
            i = std::max(0, std::min(i, static_cast<int>(z.size()) - 1));
            std::nth_element(z.begin(), z.begin() + i, z.end());
            return z[i];
        };
        c.z_p10 = rank(0.10);
        c.z_p50 = rank(0.50);

        // 나눴거나 합쳐짐이 의심되면 C에게 알림
        c.maybe_merged = sr.maybe_merged[k]!=0;
    }
    return out;
}

}  // namespace elevsafe::sp
