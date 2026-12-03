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
        expect(feed(350'000, 0.3) == 0 && feed(350'000, -9) == 0 && feed(449'999, 0.4) == 0 &&
            feed(549'999, 0.5) == 0 && feed(599'999, 0.6) == 0 && feed(600'000, 0.6) > 0,
            "follow coherent measured movement exactly at the microsecond threshold");
        const auto moving = feed(650'000, 0.62);
        expect(moving > 0.03 && moving < 0.05, "confirmed motion follows a bounded step");
        expect(feed(850'000, 1.4) == moving && feed(1'100'000, 1.4) == moving,
            "widely spaced observations must not count as continuous movement");
        expect(feed(1'150'000, std::numeric_limits<double>::infinity()) == moving,
            "invalid measurement must not poison the last finite anchor");
        expect(feed(1'200'000, 0.9) == moving && feed(1'300'000, 0.9) == moving &&
            feed(1'400'000, 0.9) == moving && feed(1'450'000, 4.0) == moving,
            "an outlier at the end of a movement window must not become the anchor");
        expect(feed(0, 5) == 5, "time reversal clears all old state");
        TrackingDemo reconnected;
        reconnected.enableDangerDisplayStabilization();
        expect(reconnected.displayTracks(0, {track(7, 8, 0, Safety::IMMOBILE)})[0].x == 8,
            "new Radar session owns fresh display state");
        expect(reconnected.displayTracks(10, {track(8, std::numeric_limits<double>::quiet_NaN(),
            0, Safety::FALL)}).empty(), "invalid dangerous coordinate has no initial anchor");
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
    optionalLostContract();
}
