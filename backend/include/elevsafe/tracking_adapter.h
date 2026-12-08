#pragma once

#include "elevsafe/danger_display_stabilizer.h"
#include "pipeline/signal_pipeline.h"
#include "tracking_api.hpp"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace elevsafe
{
    // Maps B clusters to the detections consumed by C without reclustering.
    DoorState toTrackingDoorState(sp::DoorState state);
    FrameDetections toTrackingDetections(const sp::PipelineResult& result);
    std::string trackingSnapshot(const sp::PipelineResult& result,
        const std::vector<TrackOutput>& tracks, std::chrono::system_clock::time_point publishedAt,
        bool includeLost = false);

    std::string trackingSnapshot(std::int64_t timestampUs, const std::vector<TrackOutput>& tracks,
        std::chrono::system_clock::time_point publishedAt, std::string_view doorState,
        std::optional<std::string_view> doorCommand, bool includeLost = false,
        std::optional<sp::DoorState> measuredDoorState = std::nullopt);

    // One instance per Radar TCP session. Feed EVERY B result, including empty frames.
    class TrackingDemo
    {
    public:
        void enableDangerDisplayStabilization() { displayStabilizer_.emplace(); }
        std::vector<TrackOutput> displayTracks(std::int64_t timestampUs, std::vector<TrackOutput>&& tracks);

        using Clock = std::chrono::steady_clock;
        static constexpr auto publishPeriod = std::chrono::milliseconds(100);
        explicit TrackingDemo(bool includeLost = false) : includeLost_(includeLost) {}
        std::optional<std::string> process(const sp::PipelineResult& result,
            Clock::time_point now, std::chrono::system_clock::time_point publishedAt);
        FrameResult observe(const sp::PipelineResult& result);
        FrameResult observe(const sp::PipelineResult& result, DoorState doorState);
        std::size_t processedFrames() const { return processedFrames_; }
    private:
        bool includeLost_;
        TrackingEngine engine_;
        std::optional<DangerDisplayStabilizer> displayStabilizer_;
        std::optional<Clock::time_point> lastPublish_;
        std::size_t processedFrames_ = 0;
    };
}
