// door_state_estimator.h
// 문 상태 추정. 두 가지 방식:
//   (1) 문 너머 보기 (기본): 승강장 쪽 상자에 점이 보이면 열림, 안 보이면 닫힘.
//       승강장에 반사물이 없으면 열린 문을 닫힘으로 잘못 봄 (2차, 4차).
//   (2) 문짝 움직임 (door_state.motion_enable = 1): 문 위쪽 상자에서 움직이는 점이
//       많이 찍히면 문이 움직이는 중. 도플러 부호로 열림(+) / 닫힘(−)을 구분.
//       첫 움직임 전까지는 시작 상태(door_state.motion.initial, 기본 UNKNOWN)를 내고,
//       그 뒤로는 움직임만 따른다. 재연결 때는 A 가 seed() 로 이전 상태를 넣을 수 있다.
//   (2-1) 사람 통과 (door_state.passage_enable = 1, (2)와 함께): 사람 덩어리가 문을 가로질러
//       캐빈 쪽과 승강장 쪽에 모두 보이면 문이 열려 있는 것으로 고침 (닫힌 문은 지나갈 수 없음).
//       덩어리 추적·거울 확인은 SignalPipeline 의 PassageTracker 가 하고, 여기서는 markPassage() 만 받음.
//       시작 때 이미 열린 문, 문 앞 사람에 가려 놓친 열림을 바로잡음 (6차 S3-5_t03, 5차 S5-1_t02).
// 좌표 변환 직후, ROI 전에 호출해야 한다 (ROI가 문 너머·문 위쪽 점을 지우기 전).
#pragma once

#include <deque>
#include <vector>
#include <cstddef>
#include <utility>

#include "common/radar_point.h"
#include "common/box3d.h"
#include "common/config.h"
#include "common/door_state.h"

namespace elevsafe::sp {

struct DoorStateConfig {
    // --- (1) 문 너머 보기 ---
    Box3D view_zone;              // 문 너머를 보는 상자 (공통 좌표)
    std::size_t window = 10;      // 최근 몇 프레임을 볼지 (두 방식 공통, 약 0.5초)
    float open_threshold = 10.0f; // 평균이 이 이상이면 OPEN
    float close_threshold = 1.0f; // 평균이 이 이하면 CLOSED

    // --- (2) 대각선 쪽 문짝 움직임 ---
    bool motion_enabled = false;      // door_state.motion_enable. 꺼져 있으면 (1)만 씀 (기존 결과 그대로)
    Box3D motion_zone;                // 문짝이 지나가는 상자 (문 위쪽, 사람 머리 위)
    float motion_min_doppler = 0.05f; // 이보다 느린 점은 안 셈 [m/s]
    float motion_on = 100.0f;         // window 합이 이 이상이면 문 움직임 시작 (4차: 문 250~480, 사람 75 이하)
    float motion_off = 30.0f;         // window 합이 이 이하로 떨어지면 움직임 끝
    DoorState motion_initial = DoorState::UNKNOWN; // door_state.motion.initial: 첫 움직임 전 상태 (UNKNOWN / OPEN / CLOSED)
    bool motion_initial_ok = true;    // initial 값이 위 세 가지 중 하나인지
    float motion_reverse_speed = 0.10f; // 움직이는 도중 평균 속도가 이 이상으로 반대 방향이면 방향이 바뀐 것으로 봄 [m/s]
                                        // 닫힘 끝의 약한 튕김(평균 0.07 이하)은 무시 (1차 S0-3)
    float motion_max_flip = 0.0f;     // door_state.motion.max_flip (0 이면 끔). 움직임이 끝났을 때 프레임마다 다수 방향
                                      // (도플러 부호)이 바뀐 비율이 이 이상이면 문이 아니라 막대·팔로 보고 움직임 전 상태로 되돌림.
                                      // 문짝은 한 방향으로 움직임: 3~6차 진짜 문 143구간 최대 0.19, 5차 막대·팔 10구간 중 4개 0.38 이상 (12/4)

    // --- (2-1) 사람 통과로 열림 바로잡기 (12/2) ---
    //   닫힌 문에서는 캐빈 사람의 거울상(유령)이 문 너머에 보임: 문짝 면(mirror_y) 기준 대칭 위치.
    //   그래서 승강장 쪽 덩어리는 "대칭 위치(캐빈)에 덩어리가 없을 때"만 진짜로 셈.
    bool passage_enabled = false;     // door_state.passage_enable. (2)가 켜져 있을 때만 씀
    float passage_x = 0.50f;          // 문 폭 근처 |cx| [m]
    float passage_cabin_y = 0.30f;    // 이 이상이면 캐빈 쪽 [m]
    float passage_hall_y = -0.45f;    // 이 이하면 승강장 쪽 (HALL 경계 −0.38 바깥) [m]
    int passage_min_points = 30;      // 사람 크기 (멀리 승강장 쪽은 점이 적어 낮게)
    float passage_min_ztop = 1.0f;    // 서 있는 사람 (누운 사람·작은 물체 제외) [m]
    float passage_gate = 0.35f;       // 프레임 사이 같은 덩어리로 이을 거리 (수평) [m]
    float passage_max_gap_s = 0.4f;   // 이만큼 안 보이면 추적 끝 [s]
    float passage_cross_s = 2.0f;     // 캐빈 쪽과 승강장 쪽 관측 사이 최대 시간 [s]
    int passage_hall_frames = 3;      // 거울상이 아닌 승강장 쪽 관측이 최소 이만큼 있어야 함
    float passage_hall_min_s = 1.0f;  // 승강장 쪽 구간이 이만큼 이어져야 판단 [s]
    float passage_real_ratio = 0.8f;  // 그 구간 관측 중 이 비율 이상이 거울상 아님이어야 함
    float passage_mirror_y = -0.15f;  // 닫힌 문짝 면 y (문짝 움직임 신호 위치, 5차 −0.15~−0.16) [m]
    float passage_mirror_r = 0.35f;   // 대칭 위치에서 이 거리 안에 덩어리가 있으면 거울상으로 봄 [m]
    int passage_mirror_min_points = 20; // 대칭 위치 확인에 쓸 덩어리 최소 점 수

    static DoorStateConfig fromConfig(const Config& cfg);
    bool isValid() const {
        return view_zone.isValid() && window > 0 && close_threshold < open_threshold &&
               (!motion_enabled || (motion_zone.isValid() && motion_off < motion_on && motion_initial_ok));
    }
};

class DoorStateEstimator {
public:
    explicit DoorStateEstimator(const DoorStateConfig& config);

    // 한 프레임(좌표 변환 후 전체 점)을 넣으면 현재 문 상태를 돌려준다
    DoorState update(const Frame& points);

    DoorState state() const { return state_; }
    // 첫 움직임 전 상태를 바깥에서 정함 (재연결 때 이전 세션의 마지막 상태).
    // 문짝 움직임 방식에서 아직 움직임을 못 봤을 때만, OPEN·CLOSED 만 받는다.
    // OPENING·CLOSING(움직이던 중 끊김)·UNKNOWN 은 끝 상태를 모르니 무시한다.
    void seed(DoorState s);
    // (2-1) 사람이 문을 통과했다고 알려 주면, 문이 움직이는 중이 아니고 CLOSED·UNKNOWN 일 때 OPEN 으로 고친다.
    // 통과 판정은 SignalPipeline 의 PassageTracker 가 함. 바뀐 현재 상태를 돌려준다.
    DoorState markPassage();
    const DoorStateConfig& config() const { return config_; }
    std::size_t lastCount() const { return last_count_; }     // 이번 프레임의 문 너머 점 수
    float average() const { return average_; }                // 최근 window 프레임 평균 (문 너머)
    std::size_t motionCount() const { return motion_sum_; }   // 최근 window 프레임의 문짝 움직임 점 합
    bool moving() const { return moving_; }                   // 문이 움직이는 중인지
    // 0 이 아닌 방향들 사이에서 방향이 바뀐 비율 (막대·팔 거르기, 테스트에서도 씀)
    static float flipRatio(const std::vector<int>& signs);

private:
    DoorState updateView(std::size_t n);   // (1) 문 너머 보기로 view_state_ 갱신
    void updateMotion(const Frame& points); // (2) 문짝 움직임으로 state_ 갱신

    DoorStateConfig config_;
    DoorState state_ = DoorState::UNKNOWN;       // 최종 결과

    // (1) 문 너머 보기
    std::deque<std::size_t> counts_;
    DoorState view_state_ = DoorState::UNKNOWN;
    std::size_t last_count_ = 0;
    float average_ = 0.0f;

    // (2) 문짝 움직임
    struct MotionFrame { std::size_t count; float dsum; int sign; };   // sign: 점 3개 이상일 때 다수 방향 (+1/−1), 아니면 0
    std::deque<MotionFrame> motion_;  // 최근 window 프레임
    std::size_t motion_sum_ = 0;
    bool moving_ = false;        // 지금 문이 움직이는 중
    bool motion_seen_ = false;   // 한 번이라도 움직임을 봤는지 (본 뒤로는 (1)을 안 씀)
    double event_dsum_ = 0.0;    // 이번 움직임 동안 쌓인 도플러 합 (부호로 열림/닫힘).
                                 // 도중에 반대 방향 강한 움직임이 오면 그때부터 새로 쌓음 (닫히다가 다시 열림) // A 리뷰 반영
    DoorState event_prev_ = DoorState::UNKNOWN;  // 이번 움직임 시작 전 상태 (막대·팔이면 여기로 되돌림)
    std::vector<int> event_signs_;               // 이번 움직임 (시작 window 포함) 프레임별 다수 방향
};

}  // namespace elevsafe::sp