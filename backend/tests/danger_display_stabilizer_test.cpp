#include "elevsafe/tracking_adapter.h"
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <iostream>
#include <limits>

namespace
{
    using namespace elevsafe;
    using Json = nlohmann::json;

    void expect(bool condition, const char* message)
    {
        if (!condition) { std::cerr << message << '\n'; std::exit(EXIT_FAILURE); }
    }

    TrackOutput track(int id, double x, double y, Safety safety = Safety::NORMAL)
    {
        TrackOutput t;
        t.id = id;
        t.x = x;
        t.y = y;
        t.safety = safety;
        t.state = TrackState::CONFIRMED;
        return t;
    }

    Json snapshot(std::int64_t timestamp, const std::vector<TrackOutput>& tracks)
    {
        return Json::parse(trackingSnapshot(timestamp, tracks, {}, "OPEN", "HOLD"));
    }

    void matches(const TrackOutput& a, const TrackOutput& b)
    {
        expect(a.x == b.x && a.y == b.y, "coordinates must match exactly");
    }

    void independentPassengers()
    {
        TrackingDemo on;
        on.enableDangerDisplayStabilization();
        TrackingDemo off;
        FrameResult observation;
        observation.safety_state = Safety::FALL;
        observation.tracks = {track(1, 1, 2), track(2, -0.9, 0.5), track(3, 2, -1)};
        const auto normal = on.displayTracks(0, std::vector(observation.tracks));
        expect(snapshot(0, normal) == snapshot(0, observation.tracks), "aggregate FALL must not alter NORMAL tracks");

        observation.tracks[1] = track(2, 0, 0.5, Safety::FALL);
        auto display = on.displayTracks(50'000, std::vector(observation.tracks));
        matches(display[1], observation.tracks[1]); // Seed at FALL, never at the old NORMAL position.
        auto dangerAnchor = display[1];
        for (std::int64_t ts = 100'000; ts <= 400'000; ts += 50'000)
        {
            observation.safety_state = ts > 200'000 ? Safety::IMMOBILE : Safety::FALL;
            observation.tracks[0] = track(1, 1.0 - ts / 180'000.0, 1);
            observation.tracks[1] = track(2, 0.05, 0.54, observation.safety_state);
            observation.tracks[2] = track(3, 2, -1 + ts / 180'000.0);
            const auto raw = off.displayTracks(ts, std::vector(observation.tracks));
            const auto shown = on.displayTracks(ts, std::vector(observation.tracks));
            matches(shown[0], raw[0]);
            matches(shown[1], dangerAnchor);
            matches(shown[2], raw[2]);
            matches(raw[1], observation.tracks[1]);
            auto before = snapshot(ts, raw);
            const auto after = snapshot(ts, shown);
            expect(before["passengers"][0] == after["passengers"][0] &&
                before["passengers"][2] == after["passengers"][2], "NORMAL JSON must be exactly equal for OFF/ON");
            before["passengers"][1]["x"] = after["passengers"][1]["x"];
            before["passengers"][1]["y"] = after["passengers"][1]["y"];
            expect(before == after && after.size() == 5, "only dangerous x/y may change");
        }

        observation.tracks[0] = track(1, 4, -1, Safety::FALL);
        display = on.displayTracks(450'000, std::vector(observation.tracks));
        const auto firstAnchor = display[0];
        observation.tracks[0].x += 0.05;
        observation.tracks[1].x -= 0.10;
        display = on.displayTracks(500'000, std::vector(observation.tracks));
        matches(display[0], firstAnchor);
        matches(display[1], dangerAnchor);
        observation.tracks[0].safety = Safety::NORMAL;
        observation.tracks[1].state = TrackState::LOST;
        observation.tracks[1].lost = true;
        observation.tracks[1].x = 10;
        display = on.displayTracks(550'000, std::vector(observation.tracks));
        matches(display[0], observation.tracks[0]);
        matches(display[1], dangerAnchor);
        expect(display[1].state == TrackState::LOST && display[1].lost, "LOST contract must be preserved");

        observation.tracks[0].safety = Safety::FALL;
        observation.tracks[1].state = TrackState::CONFIRMED;
        observation.tracks[1].lost = false;
        observation.tracks[1].x = 0.04;
        display = on.displayTracks(600'000, std::vector(observation.tracks));
        matches(display[0], observation.tracks[0]);
        matches(display[1], dangerAnchor); // Same ID reappears.
        const auto secondFallAnchor = display[0];
        observation.tracks.erase(observation.tracks.begin() + 1);
        observation.tracks[0].x += 0.05;
        display = on.displayTracks(650'000, std::vector(observation.tracks));
        expect(display.size() == 2, "deleted tracks must not be shown");
        matches(display[0], secondFallAnchor);

        observation.tracks.push_back(track(2, 8, -1, Safety::IMMOBILE));
        display = on.displayTracks(700'000, std::vector(observation.tracks));
        matches(display.back(), observation.tracks.back()); // Reused ID has no old anchor.
        observation.tracks.back().x += 0.08;
        observation.tracks.back().safety = Safety::NORMAL;
        display = on.displayTracks(750'000, std::vector(observation.tracks));
        matches(display.back(), observation.tracks.back());
        matches(display[0], secondFallAnchor);
    }

    void followMovement()
    {
        TrackingDemo on;
        on.enableDangerDisplayStabilization();
        const auto feed = [&](std::int64_t ts, double x, double age = 0)
        {
            auto input = track(7, x, 0, Safety::FALL);
            input.time_since_update_s = age;
            return on.displayTracks(ts, {input}).front().x;
        };
        expect(feed(0, 0) == 0 && feed(50'000, 2) == 0 && feed(100'000, 0.04) == 0,
            "a single outlier must not move the anchor");
        expect(feed(150'000, 0.3) == 0 && feed(200'000, -0.3) == 0 &&
            feed(250'000, 0.3) == 0 && feed(300'000, 0.4, 0.05) == 0,
            "changing direction and predicted CONFIRMED frames must not confirm movement");
        // Predictions, duplicate timestamps and outliers never complete a window.
        expect(feed(350'000, 0.3) == 0 && feed(350'000, -9) == 0, "ignore duplicate observations");
        expect(feed(450'000, 0.31) == 0 && feed(550'000, 0.31) == 0 &&
            feed(650'000, 0.32, 0.05) == 0, "predictions reset movement evidence");
        for (std::int64_t ts = 750'000; ts < 1'650'000; ts += 100'000)
            expect(feed(ts, 0.36) == 0, "repeat detections must wait the full second");
        expect(feed(1'649'999, 0.37) == 0 && feed(1'650'000, 0.35) == 0,
            "predicted observation must not contribute time");
        expect(feed(1'749'999, 0.37) == 0 && feed(1'750'000, 0.9) == 0,
            "jump precisely at the end of a window cannot relocate the anchor");
        for (std::int64_t ts = 1'800'000; ts < 2'800'000; ts += 100'000)
            expect(feed(ts, 0.36) == 0, "a single outlier restarts the measured window");
        const auto moved = feed(2'800'000, 0.38);
        expect(moved == 0.36 && feed(2'850'000, 0.41) == moved,
            "move to a representative position at exactly one second, then relock");
        for (std::int64_t ts = 3'050'000; ts <= 4'350'000; ts += 200'000)
            expect(feed(ts, 1.2) == moved, "widely spaced observations cannot confirm movement");
        expect(feed(4'400'000, std::numeric_limits<double>::infinity()) == moved,
            "invalid measurement must not poison the last finite anchor");
        expect(feed(0, 5) == 5, "time reversal clears all old state");
        TrackingDemo reconnected;
        reconnected.enableDangerDisplayStabilization();
        expect(reconnected.displayTracks(0, {track(7, 8, 0, Safety::IMMOBILE)})[0].x == 8,
            "new Radar session owns fresh display state");
        expect(reconnected.displayTracks(10, {track(8, std::numeric_limits<double>::quiet_NaN(),
            0, Safety::FALL)}).empty(), "invalid dangerous coordinate has no initial anchor");
    }

    void syntheticMotion()
    {
        // Deterministic pseudo-random jitter plus one-way drift within the deadband.
        DangerDisplayStabilizer stationary;
        unsigned jitter = 37;
        for (std::int64_t i = 0; i <= 160; ++i)
        {
            jitter = jitter * 1664525u + 1013904223u;
            const auto noise = (static_cast<double>((jitter >> 16) % 21) - 10.0) / 500.0;
            const auto x = i == 0 ? 0.0 : i * 0.001 + noise;
            const auto y = i == 0 ? 0.0 : -noise;
            const auto shown = stationary.displayTracks(i * 50'000, {track(2, x, y, Safety::FALL)}).front();
            expect(shown.x == 0 && shown.y == 0, "stationary jitter and bounded drift must stay locked");
        }

        DangerDisplayStabilizer oscillating;
        for (std::int64_t i = 0; i <= 160; ++i)
        {
            const auto x = i == 0 ? 0.0 : (i % 2 == 0 ? 0.24 : 0.36);
            const auto shown = oscillating.displayTracks(i * 50'000, {track(2, x, 0, Safety::IMMOBILE)}).front();
            expect(shown.x == 0, "one-sided oscillation beyond the deadband is not sustained progress");
        }

        for (const double metersPerFrame : {0.005, 0.025})
        {
            DangerDisplayStabilizer moving;
            const double end = metersPerFrame < 0.01 ? 0.5 : 1.5;
            std::int64_t firstUpdate = -1;
            double shown = 0;
            double maximumError = 0;
            for (std::int64_t i = 0; i <= 170; ++i)
            {
                const auto x = std::min(i * metersPerFrame, end);
                shown = moving.displayTracks(i * 50'000, {track(2, x, 0, Safety::FALL)}).front().x;
                if (shown != 0 && firstUpdate < 0) firstUpdate = i;
                maximumError = std::max(maximumError, std::abs(x - shown));
            }
            expect(firstUpdate >= 20 && firstUpdate <= (metersPerFrame < 0.01 ? 61 : 30),
                "slow accumulation and crawling must both eventually move the display");
            expect(std::abs(shown - end) <= 0.20 && maximumError < 0.71,
                "stopping leaves a relocked display within the deadband of the measured endpoint");
        }

        DangerDisplayStabilizer reversing;
        double shown = 0;
        for (std::int64_t i = 0; i <= 110; ++i)
        {
            const auto x = i < 40 ? i * 0.025 : std::max(-0.40, 1.0 - (i - 40) * 0.025);
            shown = reversing.displayTracks(i * 50'000, {track(2, x, 0, Safety::FALL)}).front().x;
        }
        expect(std::abs(shown + 0.40) <= 0.20, "a sustained direction reversal can establish a new anchor");
    }

    void optionalLostContract()
    {
        for (const bool stabilize : {false, true})
        {
            TrackingDemo demo;
            if (stabilize) demo.enableDangerDisplayStabilization();
            auto danger = track(1, 1, 2, Safety::FALL);
            auto normal = track(2, 2, 4);
            demo.displayTracks(0, {danger, normal});
            danger.state = normal.state = TrackState::LOST;
            danger.visible = normal.visible = true;
            danger.lost = normal.lost = true;
            danger.display_alpha = normal.display_alpha = 0.4f;
            danger.x = normal.x = 9;
            const auto rows = demo.displayTracks(200'000, {danger, normal});
            const auto included = Json::parse(trackingSnapshot(200'000, rows, {}, "OPEN", {}, true));
            const auto excluded = Json::parse(trackingSnapshot(200'000, rows, {}, "OPEN", {}, false));
            expect(excluded["passengers"].empty(), "LOST disabled omits both tracks");
            const auto& passengers = included["passengers"];
            expect(passengers.size() == 2 && passengers[0]["lost"] == true &&
                passengers[0]["display_alpha"].get<float>() == danger.display_alpha &&
                passengers[0]["x"] == (stabilize ? 1 : 9) && passengers[1]["x"] == 9 &&
                passengers[1]["display_alpha"].get<float>() == normal.display_alpha,
                "LOST enabled preserves visibility and alpha while normal x stays exact");
            danger.visible = normal.visible = false;
            const auto expired = demo.displayTracks(600'000, {danger, normal});
            expect(Json::parse(trackingSnapshot(600'000, expired, {}, "OPEN", {}, true))
                ["passengers"].empty(), "expired LOST must never reappear");
        }
    }

}

int main()
{
    independentPassengers();
    followMovement();
    syntheticMotion();
    optionalLostContract();
}
