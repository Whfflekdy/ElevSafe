#pragma once

#include "tracking_api.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace elevsafe
{
    // A presentation-only filter. One instance belongs to one Radar/Tracking session.
    class DangerDisplayStabilizer
    {
    public:
        std::vector<TrackOutput> displayTracks(std::int64_t timestampUs,
            const std::vector<TrackOutput>& tracks)
        {
            if (lastTimestamp_ && timestampUs < *lastTimestamp_) entries_.clear();
            const bool newObservation = lastTimestamp_ != timestampUs;
            lastTimestamp_ = timestampUs;

            std::vector<TrackOutput> result;
            result.reserve(tracks.size());
            for (const auto& track : tracks)
            {
                if (track.safety != Safety::FALL && track.safety != Safety::IMMOBILE)
                {
                    if (newObservation) entries_.erase(track.id);
                    result.push_back(track);
                    continue;
                }

                const Position raw{track.x, track.y};
                const bool finite = std::isfinite(raw.x) && std::isfinite(raw.y);
                const bool measured = finite && track.state == TrackState::CONFIRMED &&
                    track.time_since_update_s == 0.0;
                auto entry = entries_.find(track.id);
                if (newObservation && measured && entry == entries_.end())
                    entry = entries_.emplace(track.id, Entry{raw, timestampUs, std::nullopt}).first;
                if (entry == entries_.end())
                {
                    if (finite) result.push_back(track); // No measured anchor yet.
                    continue;
                }

                if (newObservation)
                {
                    auto& state = entry->second;
                    if (!measured || timestampUs - state.lastSeen > maximumSampleGapUs)
                        state.movement.reset();
                    if (measured) updateAnchor(state, raw, timestampUs);
                    state.lastSeen = timestampUs;
                }
                auto& display = result.emplace_back(track);
                display.x = entry->second.anchor.x;
                display.y = entry->second.anchor.y;
            }
            if (newObservation)
                std::erase_if(entries_, [timestampUs](const auto& pair)
                {
                    return pair.second.lastSeen != timestampUs;
                });
            return result;
        }

    private:
        // Development S4-4 shows up to about 7 cm between adjacent low-pose C
        // outputs. Require a larger displacement and sustained measured evidence.
        static constexpr double deadbandM = 0.12;
        static constexpr double maximumStepM = 0.18;
        static constexpr double followSpeedMps = 0.8;
        static constexpr std::int64_t movementDurationUs = 250'000;
        static constexpr std::int64_t maximumSampleGapUs = 150'000;

        struct Position { double x, y; };
        struct Movement { Position direction; Position previous; std::int64_t since; };
        struct Entry
        {
            Position anchor;
            std::int64_t lastSeen;
            std::optional<Movement> movement;
        };

        static void updateAnchor(Entry& state, Position raw, std::int64_t timestampUs)
        {
            const Position displacement{raw.x - state.anchor.x, raw.y - state.anchor.y};
            const auto distance = std::hypot(displacement.x, displacement.y);
            if (distance <= deadbandM)
            {
                state.movement.reset();
                return;
            }
            if (!state.movement || std::hypot(raw.x - state.movement->previous.x,
                raw.y - state.movement->previous.y) > maximumStepM ||
                displacement.x * state.movement->direction.x +
                displacement.y * state.movement->direction.y <= 0)
            {
                state.movement = Movement{displacement, raw, timestampUs};
                return;
            }
            state.movement->previous = raw;
            if (timestampUs - state.movement->since >= movementDurationUs)
            {
                const auto elapsedSeconds = (timestampUs - state.lastSeen) / 1'000'000.0;
                const auto fraction = std::min(1.0, followSpeedMps * elapsedSeconds / distance);
                state.anchor.x += displacement.x * fraction;
                state.anchor.y += displacement.y * fraction;
            }
        }

        std::optional<std::int64_t> lastTimestamp_;
        std::unordered_map<int, Entry> entries_;
    };
}
