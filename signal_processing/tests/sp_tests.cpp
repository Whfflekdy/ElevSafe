// sp_tests.cpp
// 신호처리 단위 테스트. 데이터 파일 없이 코드 안에서 점을 만들어 확인한다.
#include <cstdint>
#include <cstdio>
#include <string>

#include "clustering/peak_splitter.h"
#include "preprocessing/door_state_estimator.h"
#include "preprocessing/roi_filter.h"
#include "pipeline/signal_pipeline.h"

using namespace elevsafe::sp;

namespace {

int g_failed = 0;

#define EXPECT(cond)                                                     \
    do {                                                                 \
        if (!(cond)) {                                                   \
            std::printf("  실패 %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failed;                                                  \
        }                                                                \
    } while (0)

// 사람 하나를 대신하는 점 기둥. 머리 위치에 z_top 점이 찍힌다
void addPerson(Frame& f, float x, float y, float z_top, int n = 30) {
    for (int i = 0; i < n; ++i) {
        RadarPoint p;
        p.x = x + 0.02f * (i % 3);
        p.y = y;
        p.z = 0.2f + (z_top - 0.2f) * i / (n - 1);
        f.push_back(p);
    }
}

// 두 사람 사이의 낮은 점. 빈 칸은 골짜기로 보지 않으므로 꼭 필요하다
void addValley(Frame& f) {
    for (int i = 0; i < 5; ++i) {
        RadarPoint p;
        p.x = 0.0f;  p.y = 1.0f;  p.z = 1.2f;
        f.push_back(p);
    }
}

ClusteringResult oneCluster(const Frame& f) {
    ClusteringResult cr;
    cr.labels.assign(f.size(), 0);
    cr.num_clusters = 1;
    return cr;
}

PeakSplitConfig splitOn() {
    PeakSplitConfig c;
    c.enabled = true;
    return c;
}

void testSplitOffKeepsLabels() {
    Frame f;
    addPerson(f, -0.25f, 1.0f, 1.75f);
    addPerson(f, 0.25f, 1.0f, 1.70f);
    const SplitResult r = PeakSplitter(PeakSplitConfig{}).split(f, oneCluster(f));
    EXPECT(r.num_clusters == 1);
    EXPECT(r.split_count == 0);
    EXPECT(r.labels == oneCluster(f).labels);
}

void testSplitTwoPeople() {
    Frame f;
    addPerson(f, -0.25f, 1.0f, 1.75f);
    addPerson(f, 0.25f, 1.0f, 1.70f);
    addValley(f);
    const SplitResult r = PeakSplitter(splitOn()).split(f, oneCluster(f));
    EXPECT(r.num_clusters == 2);
    EXPECT(r.split_count == 1);
    EXPECT(r.labels.front() != r.labels[30]);   // 첫 사람과 둘째 사람의 번호가 다름
    EXPECT(r.maybe_merged[0] == 1 && r.maybe_merged[1] == 1);
}

void testSplitOnePersonStays() {
    Frame f;
    addPerson(f, 0.0f, 1.0f, 1.70f);
    const SplitResult r = PeakSplitter(splitOn()).split(f, oneCluster(f));
    EXPECT(r.num_clusters == 1);
    EXPECT(r.maybe_merged[0] == 0);
}

void testSplitNoValleyStays() {
    // 사이가 머리 높이와 비슷하면 골짜기가 없으니 나누지 않는다
    Frame f;
    addPerson(f, -0.25f, 1.0f, 1.75f);
    addPerson(f, 0.25f, 1.0f, 1.70f);
    addPerson(f, 0.0f, 1.0f, 1.68f);
    const SplitResult r = PeakSplitter(splitOn()).split(f, oneCluster(f));
    EXPECT(r.num_clusters == 1);
}

void testSplitSmallPieceFlagged() {
    // 둘째 봉우리 쪽 점이 너무 적으면 나누지 않고 표시만 한다
    Frame f;
    addPerson(f, -0.25f, 1.0f, 1.75f, 40);
    addPerson(f, 0.25f, 1.0f, 1.70f, 5);
    addValley(f);
    const SplitResult r = PeakSplitter(splitOn()).split(f, oneCluster(f));
    EXPECT(r.num_clusters == 1);
    EXPECT(r.maybe_merged[0] == 1);
}

void testSplitKeepsNoise() {
    Frame f;
    addPerson(f, 0.0f, 1.0f, 1.70f);
    ClusteringResult cr = oneCluster(f);
    cr.labels[0] = -1;
    const SplitResult r = PeakSplitter(splitOn()).split(f, cr);
    EXPECT(r.labels[0] == -1);
}

DoorStateConfig doorConfig() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -3.0f, -0.3f, 0.1f, 2.1f};
    c.window = 3;
    c.open_threshold = 10.0f;
    c.close_threshold = 0.5f;
    return c;
}

Frame hallPoints(int n) {
    Frame f;
    for (int i = 0; i < n; ++i) {
        RadarPoint p;
        p.x = 0.0f;  p.y = -1.0f;  p.z = 1.0f;
        f.push_back(p);
    }
    return f;
}

void testDoorUnknownUntilWindowFull() {
    DoorStateEstimator d(doorConfig());
    EXPECT(d.update(hallPoints(20)) == DoorState::UNKNOWN);
    EXPECT(d.update(hallPoints(20)) == DoorState::UNKNOWN);
    EXPECT(d.update(hallPoints(20)) == DoorState::OPEN);
}

void testDoorHysteresis() {
    DoorStateEstimator d(doorConfig());
    for (int i = 0; i < 3; ++i) d.update(hallPoints(20));
    // 평균이 두 기준 사이면 이전 상태 유지
    for (int i = 0; i < 3; ++i) d.update(hallPoints(3));
    EXPECT(d.state() == DoorState::OPEN);
    // 평균이 닫힘 기준 아래로 내려가면 닫힘
    for (int i = 0; i < 3; ++i) d.update(hallPoints(0));
    EXPECT(d.state() == DoorState::CLOSED);
}

void testRoiDoorWins() {
    ROIConfig c;
    c.door_zone = {-0.44f, 0.44f, -0.5f, 0.3f, 0.1f, 2.1f};
    c.cabin_zone = {-0.75f, 0.75f, 0.3f, 1.35f, 0.1f, 2.2f};
    ROIFilter roi(c);
    RadarPoint door, cabin, edge, out;
    door.y = 0.0f;   door.z = 1.0f;
    cabin.y = 1.0f;  cabin.z = 1.0f;
    edge.y = 0.3f;   edge.z = 1.0f;    // 경계는 DOOR 우선
    out.y = -1.0f;   out.z = 1.0f;
    EXPECT(roi.classify(door) == Zone::DOOR);
    EXPECT(roi.classify(cabin) == Zone::CABIN);
    EXPECT(roi.classify(edge) == Zone::DOOR);
    EXPECT(roi.classify(out) == Zone::NONE);
}

void testRoiHall() {
    ROIConfig c;
    c.door_zone = {-0.44f, 0.44f, -0.5f, 0.3f, 0.1f, 2.1f};
    c.cabin_zone = {-0.75f, 0.75f, 0.3f, 1.35f, 0.1f, 2.2f};
    c.hall_zone = {-0.35f, 1.20f, -2.5f, -0.5f, 0.1f, 2.1f};
    RadarPoint hall, near_door, edge;
    hall.y = -1.0f;       hall.z = 1.0f;       // 승강장 한가운데
    near_door.y = -0.3f;  near_door.z = 1.0f;  // 문 바로 앞 (DOOR 안)
    edge.y = -0.5f;       edge.z = 1.0f;       // DOOR와 HALL 경계는 DOOR 우선

    ROIFilter off(c);                          // 기본은 꺼짐
    EXPECT(off.classify(hall) == Zone::NONE);  // 꺼져 있으면 예전처럼 버림

    c.hall_enabled = true;
    ROIFilter on(c);
    EXPECT(on.classify(hall) == Zone::HALL);
    EXPECT(on.classify(near_door) == Zone::DOOR);
    EXPECT(on.classify(edge) == Zone::DOOR);
}

// 문짝 상자 안에 도플러 d인 점 n개
Frame doorLeafPoints(int n, float d) {
    Frame f;
    for (int i = 0; i < n; ++i) {
        RadarPoint p;
        p.x = 0.3f; p.y = 0.0f; p.z = 2.0f; p.doppler = d;
        f.push_back(p);
    }
    return f;
}

void testDoorMotion() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -2.88f, -0.18f, 0.1f, 2.1f};
    c.motion_enabled = true;
    c.motion_zone = {-0.6f, 0.6f, -0.18f, 0.27f, 1.8f, 2.4f};
    DoorStateEstimator d(c);

    for (int i = 0; i < 20; ++i) d.update(doorLeafPoints(5, 0.14f));   // 잡음 (0.5초 50점)
    EXPECT(d.state() == DoorState::UNKNOWN);                            // 근거 없음

    for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, 0.15f));  // 열리는 중 (0.5초 300점)
    EXPECT(d.state() == DoorState::OPENING);                            // (OPEN → OPENING)
    for (int i = 0; i < 20; ++i) d.update(Frame{});                    // 열린 채 멈춤, 승강장 비어 있음
    EXPECT(d.state() == DoorState::OPEN);                               // 그대로

    for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f)); // 닫히는 중
    EXPECT(d.state() == DoorState::CLOSING);                            // (OPEN → CLOSING)
    for (int i = 0; i < 20; ++i) d.update(Frame{});                    // 다 닫힘
    EXPECT(d.state() == DoorState::CLOSED);                             // 그대로
}

// 막대·팔 거르기 (12/4): 방향이 자주 바뀌는 움직임은 문이 아님 → 움직임 전 상태로 되돌림
void testDoorMotionStick() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -2.88f, -0.18f, 0.1f, 2.1f};
    c.motion_enabled = true;
    c.motion_zone = {-0.6f, 0.6f, -0.18f, 0.27f, 1.8f, 2.4f};
    c.motion_initial = DoorState::CLOSED;
    EXPECT(DoorStateEstimator::flipRatio({1, 1, 1, 1}) == 0.0f);
    EXPECT(DoorStateEstimator::flipRatio({1, -1, 0, 1, -1}) == 1.0f);   // 0 은 건너뜀

    // 막대: 2프레임마다 방향이 바뀜 (flip 약 0.5)
    auto wave = [](DoorStateEstimator& d) {
        for (int i = 0; i < 16; ++i) d.update(doorLeafPoints(30, (i / 2) % 2 ? -0.15f : 0.15f));
        for (int i = 0; i < 20; ++i) d.update(Frame{});
    };
    {
        DoorStateEstimator d(c);                 // 끔: 예전처럼 움직임으로 봄 → 닫힌 문이 바뀜
        wave(d);
        EXPECT(d.state() != DoorState::CLOSED);
    }
    c.motion_max_flip = 0.3f;
    {
        DoorStateEstimator d(c);                 // 켬: 막대로 보고 CLOSED 로 되돌림
        wave(d);
        EXPECT(d.state() == DoorState::CLOSED);
    }
    {
        DoorStateEstimator d(c);                 // 켬이어도 진짜 문(한 방향)은 그대로
        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, 0.15f));
        EXPECT(d.state() == DoorState::OPENING);
        for (int i = 0; i < 20; ++i) d.update(Frame{});
        EXPECT(d.state() == DoorState::OPEN);
        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f));
        for (int i = 0; i < 20; ++i) d.update(Frame{});
        EXPECT(d.state() == DoorState::CLOSED);
    }
}

void testDoorMotionReopen() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -2.88f, -0.18f, 0.1f, 2.1f};
    c.motion_enabled = true;
    c.motion_zone = {-0.6f, 0.6f, -0.18f, 0.27f, 1.8f, 2.4f};

    // 막대 거르기 끔(0)과 3~6차 cfg 값(0.3) 모두에서 같아야 함 (#91 리뷰):
    // 다시 열림은 방향이 한 번만 바뀌므로 막대로 보면 안 됨
    for (float max_flip : {0.0f, 0.3f}) {
        c.motion_max_flip = max_flip;
        DoorStateEstimator d(c);

        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, 0.15f));   // 열림
        for (int i = 0; i < 20; ++i) d.update(Frame{});                     // 열린 채 멈춤
        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f));  // 닫히는 중
        EXPECT(d.state() == DoorState::CLOSING);
        for (int i = 0; i < 6; ++i)  d.update(doorLeafPoints(30, 0.15f));   // 멈추지 않고 바로 다시 열림
        for (int i = 0; i < 4; ++i)  d.update(Frame{});                     // 창 평균이 반대 방향으로 넘어감
        EXPECT(d.state() == DoorState::OPENING);                             // 다시 열리는 중으로 바뀜 (A 리뷰, PR #58)
        for (int i = 0; i < 16; ++i) d.update(Frame{});                     // 열린 채 멈춤
        EXPECT(d.state() == DoorState::OPEN);   // 누적 합이었다면 −45+27 = −18 → CLOSED로 틀림

        // 다 열린 뒤 다시 닫힘까지 (되돌림이 다음 움직임에 영향을 주지 않는지)
        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f));
        for (int i = 0; i < 20; ++i) d.update(Frame{});
        EXPECT(d.state() == DoorState::CLOSED);
    }
}

// 시작 상태와 재연결 이어받기 (11/26)
void testDoorMotionInitialAndSeed() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -2.88f, -0.18f, 0.1f, 2.1f};
    c.motion_enabled = true;
    c.motion_zone = {-0.6f, 0.6f, -0.18f, 0.27f, 1.8f, 2.4f};

    DoorStateEstimator d0(c);                        // 기본: UNKNOWN 으로 시작 (기존과 같음)
    for (int i = 0; i < 20; ++i) d0.update(Frame{});
    EXPECT(d0.state() == DoorState::UNKNOWN);

    c.motion_initial = DoorState::CLOSED;            // 시작 상태 CLOSED
    DoorStateEstimator d(c);
    EXPECT(d.state() == DoorState::CLOSED);
    for (int i = 0; i < 20; ++i) d.update(Frame{});
    EXPECT(d.state() == DoorState::CLOSED);

    d.seed(DoorState::OPENING);                      // 움직이던 중 끊김: 끝 상태 모름 → 무시
    EXPECT(d.state() == DoorState::CLOSED);
    d.seed(DoorState::OPEN);                         // 이전 세션이 OPEN 으로 끝남 → 이어받음
    d.update(Frame{});
    EXPECT(d.state() == DoorState::OPEN);

    for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f));   // 첫 움직임: 닫힘
    for (int i = 0; i < 20; ++i) d.update(Frame{});
    EXPECT(d.state() == DoorState::CLOSED);
    d.seed(DoorState::OPEN);                         // 움직임을 본 뒤에는 무시
    EXPECT(d.state() == DoorState::CLOSED);

    DoorStateConfig b = c;                           // 오타는 설정 오류
    b.motion_initial_ok = false;
    EXPECT(!b.isValid());
}

// 유령 거르기: 크기 규칙과 위치 규칙 (센서 (-0.65, 1.31), 뒷벽 띠 y ≥ 1.30)
void testGhostFilter() {
    GhostFilterConfig g;
    g.enabled = true;
    g.sensor_x = -0.65f;
    g.sensor_y = 1.31f;
    auto cl = [](float cx, float cy, int n) { Cluster c; c.cx = cx; c.cy = cy; c.num_points = n; return c; };

    EXPECT(g.isGhost(cl(0.0f, 0.8f, 19)));      // 캐빈 가운데라도 20점 미만이면 유령
    EXPECT(!g.isGhost(cl(0.0f, 0.8f, 20)));     // 캐빈 가운데 20점은 사람
    EXPECT(g.isGhost(cl(0.3f, 1.40f, 59)));     // 뒷벽 띠 59점은 유령
    EXPECT(!g.isGhost(cl(0.3f, 1.40f, 60)));    // 뒷벽에 기댄 사람 (60점 이상)은 남김
    EXPECT(g.isGhost(cl(-0.55f, 1.0f, 40)));    // 센서 아래(수평 0.33 m) 40점은 유령
    EXPECT(!g.isGhost(cl(-0.10f, 1.0f, 40)));   // 센서에서 0.63 m 떨어진 40점은 사람

    // HALL 문 규칙: 문이 열려 있지 않으면(CLOSED·UNKNOWN) HALL 덩어리는 유령
    Cluster hall = cl(0.3f, -1.0f, 100);
    hall.zone = Zone::HALL;
    EXPECT(!g.isGhost(hall, DoorState::CLOSED));        // 규칙 꺼짐이면 그대로
    g.hall_needs_open = true;
    EXPECT(g.isGhost(hall, DoorState::CLOSED));
    EXPECT(g.isGhost(hall, DoorState::UNKNOWN));
    EXPECT(!g.isGhost(hall, DoorState::OPEN));
    EXPECT(!g.isGhost(hall, DoorState::OPENING));
    EXPECT(!g.isGhost(hall, DoorState::CLOSING));
    Cluster cabin = cl(0.3f, 0.8f, 100);
    cabin.zone = Zone::CABIN;
    EXPECT(!g.isGhost(cabin, DoorState::CLOSED));       // CABIN 은 문 규칙과 무관

    // 문턱 띠 규칙: 문짝 덩어리(작음)는 빼고, 문턱을 지나는 사람(큼)은 남김
    EXPECT(!g.isGhost(cl(0.37f, 0.0f, 33)));      // 규칙 꺼짐이면 그대로
    g.door_band = true;
    EXPECT(g.isGhost(cl(0.37f, 0.0f, 33)));       // 3차 S3-7 문짝 덩어리 (가짜 FALL 원인)
    EXPECT(g.isGhost(cl(0.0f, -0.30f, 32)));      // 승강장 쪽 문 위 덩어리
    EXPECT(!g.isGhost(cl(-0.1f, 0.0f, 260)));     // 문턱을 지나는 승객
    EXPECT(!g.isGhost(cl(0.37f, 0.30f, 33)));     // 문턱 띠 밖(캐빈 쪽)은 크기 규칙만
}

// 사람 통과로 열림 바로잡기 (12/2, 6차 S3-5_t03: 녹화 시작 때 이미 열린 문)
Cluster personAt(float x, float y, int n = 80) {
    Cluster k;
    k.cx = x; k.cy = y; k.cz = 0.9f; k.z_top = 1.6f; k.num_points = n;
    return k;
}

void testDoorPassage() {
    DoorStateConfig c;
    c.view_zone = {-0.44f, 0.44f, -2.88f, -0.18f, 0.1f, 2.1f};
    c.motion_enabled = true;
    c.motion_zone = {-0.6f, 0.6f, -0.18f, 0.27f, 1.8f, 2.4f};
    c.motion_initial = DoorState::CLOSED;
    const std::int64_t dt = 50000;   // 20 Hz

    // 1) 캐빈 → 승강장으로 걸어 나감 (0.6 → −2.0, 1 m/s) → 통과
    c.passage_enabled = true;
    {
        PassageTracker pt;
        bool passed = false;
        std::int64_t t = 0;
        for (float y = 0.6f; y >= -2.0f; y -= 0.05f, t += dt)
            passed = pt.update({personAt(0.0f, y)}, t, c) || passed;
        EXPECT(passed);
    }
    // 1-1) 승강장 → 캐빈 탑승 (−2.0 → 0.6) → 통과
    {
        PassageTracker pt;
        bool passed = false;
        std::int64_t t = 0;
        for (float y = -2.0f; y <= 0.6f; y += 0.05f, t += dt)
            passed = pt.update({personAt(0.0f, y)}, t, c) || passed;
        EXPECT(passed);
    }
    // 2) 닫힌 문: 사람이 문에 다가갔다 돌아감 + 거울상(문짝 면 −0.15 대칭) → 통과 아님
    {
        PassageTracker pt;
        bool passed = false;
        std::int64_t t = 0;
        auto step = [&](float y) {
            const float ghost = 2.0f * c.passage_mirror_y - y;
            passed = pt.update({personAt(0.0f, y), personAt(0.0f, ghost, 40)}, t, c) || passed;
            t += dt;
        };
        for (float y = 0.8f; y >= 0.05f; y -= 0.05f) step(y);
        for (float y = 0.05f; y <= 0.8f; y += 0.05f) step(y);
        EXPECT(!passed);
    }
    // 2-1) 닫힌 문 앞에 선 사람(y +0.2)과 거울상(y −0.5)이 붙었다 떨어짐, 사람이 4프레임마다 한 번 빠짐 → 통과 아님
    {
        PassageTracker pt;
        bool passed = false;
        std::int64_t t = 0;
        for (int i = 0; i < 120; ++i, t += dt) {
            const float y = (i % 20 < 10) ? 0.2f : 0.05f;            // 문 쪽으로 다가갔다 물러남
            const float ghost = 2.0f * c.passage_mirror_y - y;
            std::vector<Cluster> f;
            if (i % 4 != 0) f.push_back(personAt(0.0f, y));        // 가끔 빠짐
            f.push_back(personAt(0.0f, ghost, 40));
            if (i % 20 == 9) f.push_back(personAt(0.0f, -0.10f)); // 둘이 붙은 다리
            passed = pt.update(f, t, c) || passed;
        }
        EXPECT(!passed);
    }
    // 3) 승강장 쪽에만 서 있는 사람(문 열린 채 대기) → 캐빈 쪽을 안 지났으니 통과 아님
    {
        PassageTracker pt;
        bool passed = false;
        for (int i = 0; i < 40; ++i) passed = pt.update({personAt(0.1f, -0.9f)}, i * dt, c) || passed;
        EXPECT(!passed);
    }
    // 4) 추정기: 꺼져 있으면 그대로, 켜면 CLOSED → OPEN, 움직이는 중에는 안 바꿈
    {
        DoorStateConfig off = c;  off.passage_enabled = false;
        DoorStateEstimator d0(off);
        EXPECT(d0.markPassage() == DoorState::CLOSED);

        DoorStateEstimator d(c);
        EXPECT(d.markPassage() == DoorState::OPEN);
        for (int i = 0; i < 10; ++i) d.update(doorLeafPoints(30, -0.15f));   // 닫히는 중
        EXPECT(d.state() == DoorState::CLOSING);
        EXPECT(d.markPassage() == DoorState::CLOSING);
        for (int i = 0; i < 20; ++i) d.update(Frame{});
        EXPECT(d.state() == DoorState::CLOSED);
    }
}

// 문짝 규칙 (12/2): 문 앞 머리 2.05 이상 + 높이 중앙값 1.9 이상만 문짝
void testGhostDoorLeaf() {
    GhostFilterConfig g;
    g.enabled = true;
    Cluster leaf;  leaf.cx = 0.2f; leaf.cy = -0.38f; leaf.z_top = 2.09f; leaf.z_p50 = 2.0f; leaf.z_p10 = 1.8f;
    leaf.num_points = 250;
    Cluster merged = leaf;  merged.z_p50 = 1.42f;                  // 사람과 문짝이 붙음 → 남김
    Cluster merged2 = leaf; merged2.z_p10 = 1.05f;                 // 문짝 점이 더 많아도 다리 점이 있으면 남김
    Cluster tall = leaf;    tall.z_top = 1.95f; tall.z_p50 = 1.6f;  // 키 큰 사람 → 남김
    Cluster far = leaf;     far.cy = 1.0f;                          // 문 앞이 아님 → 남김
    EXPECT(!g.isGhost(leaf));             // 꺼져 있으면 그대로
    g.door_leaf = true;
    EXPECT(g.isGhost(leaf));
    EXPECT(!g.isGhost(merged));
    EXPECT(!g.isGhost(merged2));
    EXPECT(!g.isGhost(tall));
    EXPECT(!g.isGhost(far));
}

void run(const char* name, void (*fn)()) {
    const int before = g_failed;
    fn();
    std::printf("%s %s\n", g_failed == before ? "통과" : "실패", name);
}

}  // namespace

int main() {
    run("분할 꺼짐: 번호 유지", testSplitOffKeepsLabels);
    run("분할: 2명 나누기", testSplitTwoPeople);
    run("분할: 1명 유지", testSplitOnePersonStays);
    run("분할: 골짜기 없으면 유지", testSplitNoValleyStays);
    run("분할: 작은 조각은 표시만", testSplitSmallPieceFlagged);
    run("분할: 노이즈 유지", testSplitKeepsNoise);
    run("문 상태: 창이 찰 때까지 UNKNOWN", testDoorUnknownUntilWindowFull);
    run("문 상태: 히스테리시스", testDoorHysteresis);
    run("ROI: DOOR 우선", testRoiDoorWins);
    run("ROI: HALL 켜짐/꺼짐", testRoiHall);
    run("문 상태: 문짝 움직임", testDoorMotion);
    run("문 상태: 닫히다가 다시 열림", testDoorMotionReopen);
    run("문 상태: 막대·팔 (방향이 자주 바뀌면 되돌림)", testDoorMotionStick);
    run("문 상태: 시작 상태·재연결 이어받기", testDoorMotionInitialAndSeed);
    run("유령 거르기: 크기·위치·HALL 문·문턱 띠", testGhostFilter);
    run("문 상태: 사람 통과로 열림 바로잡기", testDoorPassage);
    run("유령 거르기: 문짝 (머리·높이 중앙값)", testGhostDoorLeaf);
    return g_failed == 0 ? 0 : 1;
}