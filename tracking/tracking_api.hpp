// tracking/tracking_api.hpp
// 백엔드(A)가 함수 호출로 쓰는 추적 + 상태 판단 모듈의 입구.
//
// [실시간 권장] processFrame(fd, door_state)
//   입력: B가 만든 덩어리(FrameDetections) + 이 프레임의 문 상태
//   출력: 트랙별 (공개 ID, 위치, Phase, Safety) + 전체 door_command / safety_state / 경고
//   점이 하나도 없는 프레임도 반드시 호출할 것 (시간 흐름이 트랙 생명주기·끊김 처리에 필요).
//
// [기존 호환] processDetections(fd) / processPoints(...)
//   트랙 위치·속도만 반환 (Phase/Safety 판단 없음). 시그니처는 그대로.
//   같은 엔진에서 processFrame 과 섞어 쓰지 말 것 (한 프레임에 한 번만 호출).
//
// hall_enabled: C 설정값(elevsafe::Config.hall_enabled, 기본 false).
//   false 이면 zone == HALL 인 Detection 을 매칭·게이팅 전에 버린다 (승강장 사람이 트랙을 만들지 않게).
//   켜는 날은 A·B·C가 같이 바꾼다 (인터페이스 v4 9장).
//
// 사용 예:
//   TrackingEngine engine;                                   // 기본 설정
//   FrameDetections fd = ...;                                // A 어댑터: Cluster -> Detection (zone, z_top 포함!)
//   FrameResult r = engine.processFrame(fd, elevsafe::DoorState::OPEN);
//   // r.door_command (null/OPEN/HOLD/CLOSE), r.safety_state, r.tracks[i].phase / .safety
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "id_manager/id_manager.hpp"
#include "detection/detection_loader.hpp"
#include "elevsafe_types.hpp"
#include "state_machine.hpp"
#include <algorithm>
#include <iterator>
#include <map>
#include "track_to_state.hpp"

struct TrackOutput {
    int         id = -1;                          // 공개 ID (CONFIRMED가 되면 부여, 그 전에는 -1)
    TrackState  state = TrackState::TENTATIVE;
    double      x = 0, y = 0, z = 0;              // 위치 [m]
    double      vx = 0, vy = 0, vz = 0;           // 속도 [m/s]
    int         n_points = 0;                     // 마지막 매칭 검출의 점 개수
    double      time_since_update_s = 0;          // 마지막으로 검출과 매칭된 뒤 경과 시간 [s]
    // --- 아래는 processFrame() 에서만 채워진다 ---
    elevsafe::DetZone zone = elevsafe::DetZone::UNKNOWN;   // 마지막 매칭 검출의 zone
    double      z_top = 0;                        // 마지막 매칭 검출의 z_top [m]
    bool        lost = false;                     // 현재 LOST (예측 위치)
    elevsafe::Phase  phase  = elevsafe::Phase::INSIDE;     // 위치 단계
    elevsafe::Safety safety = elevsafe::Safety::NORMAL;    // 안전 상태
    // --- 화면 표시용 (processFrame() 에서만 채워진다. 안전 판정과 무관) ---
    // CONFIRMED 이면 항상 true. LOST 이면 time_since_update_s <= display_grace 일 때만 true
    // (문이 CLOSED 이고 마지막 zone 이 CABIN 또는 DOOR 이면 cabin_closed_grace 까지: 닫힌 캐빈에서는 나갈 수 없음)
    // (예측 위치로 잠깐 이어서 그림). 승객 수 집계는 visible 이 아니라 !lost 로 할 것.
    bool        visible = true;
    float       display_alpha = 1.0f;             // 1.0 정상, LOST 유예 중이면 1.0 -> 0.3 으로 감소
};

// processFrame() 결과 (프레임당 1개)
struct FrameResult {
    int64_t frame = 0;
    int64_t timestamp_us = 0;
    std::vector<TrackOutput> tracks;               // CONFIRMED + LOST 트랙 (TENTATIVE 제외)
    elevsafe::DoorCommand door_command = elevsafe::DoorCommand::NONE;  // NONE = JSON null
    elevsafe::Safety safety_state = elevsafe::Safety::NORMAL;          // 전체 중 가장 위험한 값 (A–D JSON safety_state)
    bool        hold_exceeded = false;             // HOLD 가 hold_max_sec 초과 (경고만, HOLD 는 해제하지 않음)
    bool        door_open_limit_warning = false;   // 출입구 낙상 + 문 열림 한계 임박
    std::string reason;                            // 디버그/로그용
};

class TrackingEngine {
public:
    explicit TrackingEngine(const TrackerConfig& cfg = TrackerConfig(),
                            const ClusterParams& cluster = ClusterParams(),
                            int min_points = 21,
                            const elevsafe::Config& state_cfg = elevsafe::Config())
        : tm_(cfg), cluster_(cluster), min_points_(min_points), sm_(state_cfg) {}

    // 원시 점으로 호출 (점을 직접 묶는다). 실시간 경로에서는 쓰지 않는다 (B의 처리 결과를 버리게 됨).
    std::vector<TrackOutput> processPoints(int64_t frame, int64_t timestamp_us,
                                           const std::vector<PointIn>& points,
                                           bool confirmed_only = true) {
        FrameDetections fd;
        fd.frame = frame;
        fd.timestamp_us = timestamp_us;
        fd.detections = detectionsFromPoints(points, min_points_, cluster_);
        return processDetections(fd, confirmed_only);
    }

    // 이미 묶은 검출로 호출. 트랙 위치/속도만 반환 (기존 동작).
    std::vector<TrackOutput> processDetections(const FrameDetections& fd, bool confirmed_only = true) {
        const std::vector<Track>& tracks = runTracking(fd);
        std::vector<TrackOutput> out;
        for (const Track& t : tracks) {
            if (confirmed_only && t.state != TrackState::CONFIRMED) continue;
            out.push_back(makeOutput(t));
        }
        return out;
    }

    // 추적 + 상태 판단 + 문 제어 요청. door 를 모르면 UNKNOWN (door_command 는 null).
    FrameResult processFrame(const FrameDetections& fd,
                             elevsafe::DoorState door = elevsafe::DoorState::UNKNOWN) {
        const std::vector<Track>& tracks = runTracking(fd);

        elevsafe::FrameInput in;
        in.t = fd.timestamp_us * 1e-6;
        in.door = door;
        in.persons = elevsafe::toPersonObs(tracks);
        const elevsafe::Output st = sm_.update(in);

        FrameResult r;
        r.frame = fd.frame;
        r.timestamp_us = fd.timestamp_us;
        r.door_command = st.door_command;
        r.safety_state = st.safety_state;
        r.hold_exceeded = st.hold_exceeded;
        r.door_open_limit_warning = st.door_open_limit_warning;
        r.reason = st.reason;
        std::vector<int> keep_ids;   // 다음 프레임에 만료하지 않을 ID (문 닫힘 + 캐빈·문턱 + 위험)
        std::vector<int> remembered; // 상태 머신이 내려놓아 기억값으로 위험 표시 중인 ID
        for (const Track& t : tracks) {
            if (t.state == TrackState::TENTATIVE || t.id < 0) continue;   // 공개 ID 없는 트랙 제외
            TrackOutput o = makeOutput(t);
            bool sm_has = false;   // 상태 머신이 아직 이 ID 를 들고 있음 (lost_grace 안)
            for (const elevsafe::TrackStatus& s : st.tracks)
                if (s.id == t.id) { o.phase = s.phase; o.safety = s.safety; sm_has = true; break; }
            // 표시 유예: CONFIRMED 는 항상 표시, LOST 는 유예 시간 이내일 때만 표시
            const bool closed = door == elevsafe::DoorState::CLOSED;
            // 문이 닫혀 있고 마지막으로 캐빈·문턱 안쪽에서 본 승객은 밖으로 나갈 수 없음
            const bool inside_closed = closed &&
                (o.zone == elevsafe::DetZone::CABIN || o.zone == elevsafe::DetZone::DOOR);
            // 문이 닫혀 있으면 화면의 모든 승객을 캐빈 안(y >= 0, 벽 안쪽)에 그림 (표시 전용, 트랙은 빼지 않음)
            // - LOST 예측 위치가 속도 때문에 문 밖으로 밀려 나가는 것 방지
            // - 닫힌 문에 붙어 선 승객이 문 반사 때문에 문짝 면 너머로 찍히는 것 보정
            //   (닫힌 문 승강장 덩어리는 B ghost_filter.hall_needs_open 이 이미 거름)
            if (closed) {
                o.x = std::clamp(o.x, -kCabinHalfWidth, kCabinHalfWidth);
                o.y = std::clamp(o.y, kInsideYMin, kCabinYMax);
            }
            // 문 닫힌 캐빈에서 쓰러진 승객은 나갈 수 없으므로, 가려져도 문이 열릴 때까지 트랙·표시 유지.
            // 상태 머신은 12초(lost_grace_danger_sec) 끊기면 그 ID 를 내려놓으므로(승계 버퍼로 넘김),
            // 그 뒤에도 LOST 동안은 마지막 위험 상태를 기억해서 표시한다.
            // 상태 머신이 아직 들고 있으면서 NORMAL 이면(다른 트랙이 위험 상태를 물려받음) 기억을 지운다.
            bool keep_danger = false;
            if (keep_closed_danger_ && inside_closed) {
                auto kit = kept_danger_.find(o.id);
                if (o.safety != elevsafe::Safety::NORMAL) kept_danger_[o.id] = o.safety;
                else if (o.lost && !sm_has && kit != kept_danger_.end()) { o.safety = kit->second; remembered.push_back(o.id); }
                else if (kit != kept_danger_.end()) kept_danger_.erase(kit);   // 다시 잡혔는데 NORMAL: 해제
                keep_danger = o.safety != elevsafe::Safety::NORMAL;
            } else {
                kept_danger_.erase(o.id);
            }
            if (keep_danger) keep_ids.push_back(o.id);
            if (o.lost) {
                // 닫힌 캐빈 안 승객은 더 오래 표시 (다인원 가려짐 깜빡임 완화)
                double grace = inside_closed ? cabin_closed_grace_s_ : display_grace_s_;
                if (o.safety != elevsafe::Safety::NORMAL && danger_display_grace_s_ > grace) grace = danger_display_grace_s_;
                if (keep_danger) {
                    o.visible = true;
                    o.display_alpha = 0.3f;   // 점선(LOST) 최저 농도로 계속 표시
                } else {
                    o.visible = (o.time_since_update_s <= grace);
                    const double ratio = (grace > 0) ? (o.time_since_update_s / grace) : 1.0;
                    o.display_alpha = o.visible ? static_cast<float>(1.0 - 0.7 * ratio) : 0.0f;
                }
            }
            r.tracks.push_back(o);
        }
        // 넘겨주기: 상태 머신이 내려놓은(기억값으로 표시 중인) LOST 트랙 가까이(승계 반경)에
        // 다른 위험 트랙이 잡히면, 그쪽이 같은 사람(승계 버퍼로 물려받음).
        // 유지를 풀고 기존 규칙(표시 유예·max_age)으로 돌려 한 사람이 점 두 개로 보이지 않게 한다.
        {
            const double r2 = sm_.config().inherit_radius_m * sm_.config().inherit_radius_m;
            for (TrackOutput& o : r.tracks) {
                // 상태 머신이 아직 들고 있는 ID 는 상태 머신 판단을 따름 (근처에 넘어진 사람이 둘이어도 건드리지 않음)
                if (!o.lost || std::find(remembered.begin(), remembered.end(), o.id) == remembered.end()) continue;
                bool handed = false;
                for (const TrackOutput& n : r.tracks) {
                    if (n.id == o.id || n.lost || n.safety == elevsafe::Safety::NORMAL) continue;
                    const double dx = n.x - o.x, dy = n.y - o.y;
                    if (dx * dx + dy * dy <= r2) { handed = true; break; }
                }
                if (!handed) continue;
                keep_ids.erase(std::remove(keep_ids.begin(), keep_ids.end(), o.id), keep_ids.end());
                o.safety = elevsafe::Safety::NORMAL;   // 위험 상태는 새 트랙이 가짐
                o.visible = o.time_since_update_s <= cabin_closed_grace_s_;
                o.display_alpha = o.visible
                    ? static_cast<float>(1.0 - 0.7 * o.time_since_update_s / cabin_closed_grace_s_) : 0.0f;
            }
        }
        for (auto it = kept_danger_.begin(); it != kept_danger_.end();)   // 지워진·넘겨준 트랙 정리
            it = std::count(keep_ids.begin(), keep_ids.end(), it->first) ? std::next(it) : kept_danger_.erase(it);
        tm_.setKeepAliveIds(std::move(keep_ids));
        return r;
    }

    // 화면 표시 유예 [s]: LOST 트랙을 이 시간까지 예측 위치로 계속 표시한다 (0 이면 끔).
    // 입력 클러스터가 몇 프레임 빠질 때 점이 깜빡이는 것을 가리기 위한 표시 전용 설정이다.
    // 추적·상태 판단(낙상/HOLD/문 제어)에는 영향이 없다.
    void setDisplayGrace(double s) { display_grace_s_ = (s < 0 ? 0 : s); }
    double displayGrace() const { return display_grace_s_; }

    // 문 닫힌 캐빈·문턱의 FALL·IMMOBILE 승객 트랙을 문이 열릴 때까지 지우지 않음 (기본 켬)
    void setKeepClosedDanger(bool v) { keep_closed_danger_ = v; }

    // 세션 초기화·재연결: 트랙, ID 번호, 상태 머신(낙상/부동/HOLD/CLOSE 상태)을 모두 지운다.
    void reset() { tm_.reset(); sm_.reset(); kept_danger_.clear(); }

    // HALL 처리 켜기/끄기 (A의 SafetyConfig.hall_enabled 와 맞출 것)
    void setHallEnabled(bool v) { sm_.setHallEnabled(v); }
    bool hallEnabled() const { return sm_.config().hall_enabled; }

    const TrackManager& manager() const { return tm_; }

private:
    // 문짝·문틀 유령: 머리가 문 위(2.05 m)까지 닿고, 중심도 높고(사람 몸통보다 위), 문 면(y -0.15) 바깥쪽.
    // 머리 높이만 보면 문을 지나는 사람의 튄 점 하나로 통째로 지워짐 (6차 S4-11_t05 2.1~3.0초: cz 0.95~1.51).
    // 5차 S4-3_t02 문짝은 cz 1.78~2.00. B(#83 ghost_filter.door_leaf) 를 켠 3~6차 cfg 에서는 거의 겹침.
    static constexpr double kLeafZTop = 2.05, kLeafCzMin = 1.75, kLeafYMax = -0.15;
    static bool isDoorLeaf(const Detection& d) {
        return d.z_top > kLeafZTop && d.cz >= kLeafCzMin && d.cy <= kLeafYMax;
    }

    // hall_enabled 가 꺼져 있으면 zone == HALL 검출을 버리고, min_points_ 미만 검출도 동일하게 필터링한다.
    const std::vector<Track>& runTracking(const FrameDetections& fd) {
        const bool filter_hall = !sm_.config().hall_enabled;
        bool need_filter = false;
        for (const Detection& d : fd.detections) {
            if ((filter_hall && d.zone == elevsafe::DetZone::HALL) || d.n_points < min_points_ || isDoorLeaf(d)) {
                need_filter = true;
                break;
            }
        }
        if (need_filter) {
            FrameDetections f;
            f.frame = fd.frame;
            f.timestamp_us = fd.timestamp_us;
            for (const Detection& d : fd.detections) {
                if (filter_hall && d.zone == elevsafe::DetZone::HALL) continue;
                if (d.n_points < min_points_ || isDoorLeaf(d)) continue;
                f.detections.push_back(d);
            }
            return tm_.update(f);
        }
        return tm_.update(fd);
    }

    static TrackOutput makeOutput(const Track& t) {
        TrackOutput o;
        o.id = t.id;
        o.state = t.state;
        o.x = t.x(); o.y = t.y(); o.z = t.z();
        o.vx = t.vx(); o.vy = t.vy(); o.vz = t.vz();
        o.n_points = t.n_points;
        o.time_since_update_s = t.time_since_update_s;
        o.zone = t.det_zone;
        o.z_top = t.det_z_top;
        o.lost = (t.state == TrackState::LOST);
        return o;
    }

    TrackManager tm_;
    ClusterParams cluster_;
    int min_points_;
    elevsafe::StateMachine sm_;
    double display_grace_s_ = 0.5;
    bool keep_closed_danger_ = true;
    std::map<int, elevsafe::Safety> kept_danger_;   // 문 닫힘 동안 유지 중인 위험 승객 ID -> 마지막 위험 상태
    double danger_display_grace_s_ = 10.0;  // 위험(FALL·IMMOBILE) 승객 LOST 표시 유예 [s] = 트랙 유지 max_age_s. 가려진 누운 사람이 화면에서 사라지지 않게 (EV_S4-6_t03 공백 13.6→4.3초)
    // 문 닫힘 표시 정리용 캐빈 경계 [m] (3~6차 cfg cabin ROI: x ±0.75, y ~1.47)
    static constexpr double kCabinHalfWidth = 0.75, kCabinYMax = 1.47, kInsideYMin = 0.0;
    double cabin_closed_grace_s_ = 5.0;   // 문 닫힘 + 캐빈·문턱 승객의 LOST 표시 유예 [s] (TrackerConfig::max_age_s 5초와 같게)
};