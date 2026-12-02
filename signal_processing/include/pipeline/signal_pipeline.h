// signal_pipeline.h
// B 신호처리의 공개 진입점. 백엔드(A)는 이 헤더만 include 해서 쓴다.
//
//   SignalPipeline signal(cfg);                        // 시작할 때 한 번
//   PipelineResult r = signal.process(frame, ctx);     // 프레임마다
//
// frame: RadarFrame 을 A 의 Adapter 가 바꾼 FrameData (센서 원본 좌표 그대로)
// 처리 순서: 격자 번호 → 좌표 변환 → 문 상태 추정 → ROI → 정적 배경 제거 → DBSCAN → 덩어리 요약 → 유령 거르기
#pragma once

#include <cstdint>
#include <vector>

#include "common/config.h"
#include "common/door_state.h"
#include "common/radar_point.h"
#include "preprocessing/coordinate_transform.h"
#include "preprocessing/polar_grid.h"
#include "preprocessing/roi_filter.h"
#include "preprocessing/background_subtractor.h"
#include "preprocessing/door_state_estimator.h"
#include "clustering/dbscan.h"
#include "clustering/peak_splitter.h"    
#include "preprocessing/outlier_filter.h"   

namespace elevsafe::sp {

// A → B: 센서 데이터가 아닌 상황 정보 (필요해지면 칸만 추가)
struct FrameContext {
    DoorState door_state = DoorState::UNKNOWN;  // 백엔드가 정한 문 상태 (지금은 B 가 참고만)
};

// B → C: 덩어리 하나의 요약 (C 와 합의한 형식, 덩어리 요약 CSV 의 한 줄과 같은 내용)
struct Cluster {
    int cluster_id = -1;          // 프레임 안의 덩어리 번호 (프레임마다 새로 매김)
    // 중심: 덩어리 점들의 평균 위치 (공통 좌표, m)
    float cx = 0.0f, cy = 0.0f, cz = 0.0f;
    // 범위: 덩어리를 감싸는 축 정렬 상자 (Bounding Box)
    float x_min = 0.0f, x_max = 0.0f;
    float y_min = 0.0f, y_max = 0.0f;
    float z_min = 0.0f, z_max = 0.0f;

    // z_top (float, 덩어리 점 높이의 상위 95%. 머리 높이 추정)
    float z_top = 0.0f;
    
    float mean_doppler = 0.0f; // 평균 속도(m/s, 센서 시선 방향: 다가오면 -, 멀어지면 +)
    int num_points = 0;        // 덩어리에 속한 점 수
    Zone zone = Zone::NONE;    // 덩어리 점 중 가장 많은 zone(DOOR/CABIN/HALL, 같으면 DOOR > CABIN > HALL)
    bool maybe_merged = false; // 여러 사람이 합쳐졌을 수 있음
    // --- 추가 칸 (C 요청, 11/18). 기존 칸 순서는 그대로 두고 뒤에 붙임 ---
    float doppler_std = 0.0f;  // 점 속도의 표준편차 (m/s). 정지 상태(IMMOBILE) 판단용
    float power_sum = 0.0f;    // 점 power의 합 (선형 값). 정지 상태 판단용
    float z_p10 = 0.0f;        // 점 높이 하위 10% (m). 낙상 높이 분포용
    float z_p50 = 0.0f;        // 점 높이 중앙값 (m). 낙상 높이 분포용
};

// 유령 덩어리 거르기 (11/24, A 의 시연용 40점 필터를 B 로 옮김)
//   유령 = 점이 min_points 미만, 또는
//          중심이 뒷벽 띠(cy ≥ back_y)나 센서 바로 아래(수평 sensor_radius 안)이고 점이 zone_points 미만
//   근거: 4차 S1 6장면 비교 (tools/dbscan_compare.py). 뒷벽에 기대 선 큰 덩어리(사람)는 zone_points 이상이라 남음
struct GhostFilterConfig {
    bool enabled = false;         // 기본은 꺼짐 (cfg 로 켬)
    int min_points = 20;          // 어디서든 이보다 작으면 유령
    int zone_points = 60;         // 뒷벽 띠·센서 아래에서는 이보다 작으면 유령
    float back_y = 1.30f;         // 뒷벽 띠 시작 y (뒷벽은 +1.49)
    float sensor_x = 0.0f;        // 센서 수평 위치 (cfg 의 sensor.tx, sensor.ty)
    float sensor_y = 0.0f;
    float sensor_radius = 0.40f;  // 센서 바로 아래로 볼 수평 반경
    // HALL 덩어리는 문이 OPEN/OPENING/CLOSING 일 때만 인정 (닫힌 문 너머는 안 보이므로 유령, 11/24)
    //   근거: 3차 S3-7_t01·S4-4_t01 HALL 켬. 문 CLOSED·UNKNOWN 때 HALL 덩어리 295개 중 진짜 사람 2개
    bool hall_needs_open = false;
    // 문턱 띠 규칙: 중심이 문턱 근처(door_y_min ≤ cy ≤ door_y_max, |cx| ≤ door_x)이고 점이 zone_points 미만이면 유령
    //   문짝·문틀 덩어리(20~50점)가 C 에서 "높이가 떨어진 사람"으로 보여 가짜 FALL 이 나는 것을 막음 (3차 S3-7_t01, 11/24)
    //   문턱을 지나는 실제 승객은 200점 이상이라 남음
    bool door_band = false;
    float door_y_min = -0.35f;
    float door_y_max = 0.15f;
    float door_x = 0.60f;
    // 문짝 규칙 (12/2): 문 앞에서 머리 ≥ leaf_ztop, 점 높이 중앙값 ≥ leaf_zp50, 하위 10% 높이 ≥ leaf_zp10 이면
    //   문짝·문틀 (점 수와 상관없이). 하위 10% 조건: 사람이 섞이면 다리·몸통 점이 아래에 생김 → 남김
    //   (5차 S4-3_t03: 문이 열리는 동안 문 앞에 선 사람+문짝 덩어리 p10 0.83~1.21. 문짝 덩어리는 94%가 1.4 이상)
    //   문이 열리고 닫힐 때 문짝 덩어리(100~400점)가 C 에서 1~2초짜리 유령 승객이 됨 (6차 특수 장면 6개에서 8번)
    //   근거: 5·6차 조정용 문 앞 덩어리. 머리 ≥ 2.05 덩어리는 중앙값 ≥ 1.9 가 84% (2950/3523),
    //         사람(머리 < 2.05)은 중앙값 대부분 1.2~1.6, 사람과 문짝이 붙은 덩어리도 중앙값 ≤ 1.5 라 남음
    bool door_leaf = false;
    float leaf_ztop = 2.05f;
    float leaf_zp50 = 1.90f;
    float leaf_zp10 = 1.40f;
    float leaf_x = 0.60f;
    float leaf_y_min = -0.80f;
    float leaf_y_max = 0.15f;

    static GhostFilterConfig fromConfig(const Config& cfg);
    bool isGhost(const Cluster& c) const;                   // 크기·위치 규칙
    bool isGhost(const Cluster& c, DoorState door) const;   // + HALL 문 규칙
};

// 문 상태 (2-1): 사람이 문을 가로질러 지나갔는지 보는 간단한 추적 (12/2)
//   서 있는 사람 크기 덩어리를 프레임 사이 가까운 것끼리 이어 붙이고,
//   한 줄이 cross_s 안에 캐빈 쪽(cy ≥ cabin_y)과 승강장 쪽(cy ≤ hall_y)에 모두 보이면 통과.
//   승강장 쪽 관측은 문짝 면 대칭 위치(캐빈)에 덩어리가 없을 때만 셈 → 닫힌 문의 거울상 유령 제외.
//   거울상 확인은 승강장 쪽에 있던 구간 전체로 봄 (hall_min_s 이상, 그중 real_ratio 이상이 대칭 위치 비어 있음).
//   한 프레임씩 보면 붐빌 때 진짜 사람이 잠깐 빠지는 틈에 거울상이 진짜로 세어짐 (5차 S1-12_t07, 12/2)
//   C 의 추적과는 별개 (문 판단에만 씀, ID 를 내보내지 않음)
class PassageTracker {
public:
    // 이번 프레임 덩어리(유령 거르기 전)로 갱신. 통과가 확인된 프레임에 true
    bool update(const std::vector<Cluster>& clusters, std::int64_t t_us, const DoorStateConfig& c);
    // 문이 움직이는 동안 부름: 그 전 관측은 버림 (문이 열려 있을 때 쌓인 근거로 닫힌 뒤 OPEN 이 되지 않게)
    void reset() { tracks_.clear(); }

private:
    struct Track {
        float x = 0.0f, y = 0.0f;
        std::int64_t last_us = 0;
        bool cabin_seen = false;  std::int64_t cabin_us = 0;   // 마지막 캐빈 쪽 관측
        // 지금(또는 마지막) 승강장 쪽 구간: 승강장 쪽 관측이 이어지는 동안
        bool in_hall = false;                                  // 직전 관측이 승강장 쪽인지
        int hall_obs = 0, hall_real = 0;                       // 구간 안 관측 수, 그중 거울상 아닌 수
        std::int64_t hall_first_us = 0, hall_last_us = 0;      // 구간 처음·마지막 시각
    };
    std::vector<Track> tracks_;
};

// B → A: 프레임 하나의 처리 결과
struct PipelineResult {
    int frame_id = -1;
    std::int64_t timestamp_us = 0;
    std::vector<Cluster> clusters;                          // C 에게 넘길 덩어리 (없으면 빈 목록)
    DoorState estimated_door_state = DoorState::UNKNOWN;    // 레이더로 추정한 문 상태
    bool hall_enabled = false;   // HALL 구역을 출력하는지 (설정값). false면 C는 승강장 쪽을 UNKNOWN으로 취급
};

// 오프라인 실행기(main.cpp)의 결과 요약용 누적 통계. 백엔드는 안 써도 됨
struct PipelineStats {
    std::size_t frames = 0;
    ROIStats roi;
    BGStats bg;
    OutlierStats outlier;
    std::size_t clusters = 0;   // 모든 프레임의 덩어리 수 합
    std::size_t noise = 0;      // 노이즈 점 수 합
    std::size_t splits = 0;                            // PipelineStats 에 추가
    std::size_t merged = 0;
    std::size_t ghosts = 0;     // 유령 거르기로 뺀 덩어리 수 합
};

class SignalPipeline {
public:
    // 설정으로 부품을 한 번 준비. 설정이 잘못됐으면 ok() 가 false
    explicit SignalPipeline(const Config& cfg);
    bool ok() const { return ok_; }

    // 프레임 하나 처리.
    // processed_points 를 넘기면 ROI·배경 제거·DBSCAN 을 거친 점(zone, cluster_id 포함)을 채워 준다.
    // 오프라인 점 단위 CSV 용이고, 백엔드는 nullptr (기본값) 로 부르면 된다.
    PipelineResult process(const FrameData& frame, const FrameContext& ctx,
                           Frame* processed_points = nullptr);

    bool usesBackground() const { return use_bg_; }

    // 재연결 때 A 가 새 파이프라인을 만든 직후, 이전 세션의 마지막 문 상태를 넣는다.
    // 문짝 움직임 방식에서 첫 움직임 전까지만 쓰이고, OPEN·CLOSED 외에는 무시된다.
    void seedDoorState(DoorState s) { door_est_.seed(s); }
    bool ghostFilterEnabled() const { return ghost_.enabled; }
    const PipelineStats& stats() const { return stats_; }

private:
    // 덩어리 요약 함수 선언
    // 점들(kept)과 DBSCAN 결과(labels, num_clusters)를 받아 덩어리마다 클러스터 하나를 만든다
    // 노이즈(label -1) 점은 건너뛴다. 덩어리가 없으면 빈 목록. 
    static std::vector<Cluster> summarize(const Frame& points, const SplitResult& sr);

    bool ok_ = false;
    bool use_bg_ = false;
    CoordinateTransform transform_;
    PolarGrid polar_;
    ROIFilter roi_;
    BackgroundSubtractor bg_;
    OutlierFilter outlier_;
    DBSCAN dbscan_;
    PeakSplitter splitter_;     
    GhostFilterConfig ghost_;
    DoorStateEstimator door_est_;   // 프레임 사이 상태를 기억 → process 는 const 아님
    PassageTracker passage_;        // 문 상태 (2-1) 사람 통과
    PipelineStats stats_;
};

}  // namespace elevsafe::sp
