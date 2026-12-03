#pragma once

#include "tracking_api.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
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
        // Keep the display still while measured observations establish a new position.
        static constexpr double deadbandM = 0.20;
        static constexpr double maximumStepM = 0.18;
        static constexpr double maximumCrossTrackM = 0.14;
        static constexpr double maximumRetreatM = 0.10;
        static constexpr std::int64_t movementDurationUs = 1'000'000;
        static constexpr std::int64_t maximumSampleGapUs = 150'000;
        static constexpr std::size_t representativeSampleCount = 5;
        static constexpr std::size_t minimumSampleCount = 3;

        struct Position { double x, y; };
        struct Movement
        {
            Position direction;
            Position previous;
            double furthestProgress;
            std::int64_t since;
            std::array<Position, representativeSampleCount> samples{};
            std::size_t sampleCount = 0;
            std::size_t nextSample = 0;

            void append(Position raw)
            {
                previous = raw;
                samples[nextSample] = raw;
                nextSample = (nextSample + 1) % samples.size();
                sampleCount = std::min(sampleCount + 1, samples.size());
            }

            Position representative() const
            {
                std::array<double, representativeSampleCount> x{}, y{};
                for (std::size_t i = 0; i < sampleCount; ++i)
                {
                    x[i] = samples[i].x;
                    y[i] = samples[i].y;
                }
                std::sort(x.begin(), x.begin() + sampleCount);
                std::sort(y.begin(), y.begin() + sampleCount);
                const auto lower = (sampleCount - 1) / 2;
                const auto upper = sampleCount / 2;
                return {std::midpoint(x[lower], x[upper]), std::midpoint(y[lower], y[upper])};
            }
        };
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

            if (state.movement)
            {
                auto& movement = *state.movement;
                const auto& direction = movement.direction;
                const auto progress = displacement.x * direction.x + displacement.y * direction.y;
                const auto crossTrack = displacement.y * direction.x - displacement.x * direction.y;
                if (std::hypot(raw.x - movement.previous.x, raw.y - movement.previous.y) > maximumStepM ||
                    std::abs(crossTrack) > maximumCrossTrackM || progress <= deadbandM ||
                    movement.furthestProgress - progress > maximumRetreatM)
                    state.movement.reset();
                else
                    movement.furthestProgress = std::max(movement.furthestProgress, progress);
            }
            if (!state.movement)
                state.movement = Movement{{displacement.x / distance, displacement.y / distance}, raw,
                    distance, timestampUs};

            auto& movement = *state.movement;
            movement.append(raw);
            if (timestampUs - movement.since >= movementDurationUs && movement.sampleCount >= minimumSampleCount)
            {
                state.anchor = movement.representative();
                state.movement.reset();
            }
        }

        std::optional<std::int64_t> lastTimestamp_;
        std::unordered_map<int, Entry> entries_;
    };
}
