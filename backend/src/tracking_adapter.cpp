#include "elevsafe/tracking_adapter.h"
#include "elevsafe/websocket_message.h"

#include <nlohmann/json.hpp>
#include <cmath>
#include <ctime>
#include <stdexcept>
#include <utility>

namespace elevsafe
{
    namespace
    {
        DetZone toDetectionZone(sp::Zone zone)
        {
            switch (zone)
            {
            case sp::Zone::DOOR: return DetZone::DOOR;
            case sp::Zone::CABIN: return DetZone::CABIN;
            case sp::Zone::HALL: return DetZone::HALL;
            case sp::Zone::NONE: return DetZone::UNKNOWN;
            }
            return DetZone::UNKNOWN;
        }

    }

    DoorState toTrackingDoorState(sp::DoorState state)
    {
        switch (state)
        {
        case sp::DoorState::OPEN:
        case sp::DoorState::OPENING:
        case sp::DoorState::CLOSING:
            return DoorState::OPEN;
        case sp::DoorState::CLOSED: return DoorState::CLOSED;
        case sp::DoorState::UNKNOWN: return DoorState::UNKNOWN;
        }
        return DoorState::UNKNOWN;
    }

    FrameDetections toTrackingDetections(const sp::PipelineResult& result)
    {
        if (result.timestamp_us < 0) throw std::invalid_argument("negative B timestamp_us");
        FrameDetections frame;
        frame.frame = result.frame_id;
        frame.timestamp_us = result.timestamp_us;
        frame.detections.reserve(result.clusters.size());
        for (const auto& cluster : result.clusters)
        {
            if (cluster.num_points <= 0) continue; // B clusters must contain at least one point.
            Detection detection;
            detection.cluster = cluster.cluster_id;
            detection.cx = cluster.cx; detection.cy = cluster.cy; detection.cz = cluster.cz;
            detection.sx = cluster.x_max - cluster.x_min;
            detection.sy = cluster.y_max - cluster.y_min;
            detection.sz = cluster.z_max - cluster.z_min;
            detection.zmin = cluster.z_min; detection.zmax = cluster.z_max;
            detection.n_points = cluster.num_points;
            detection.mean_doppler = cluster.mean_doppler;
            detection.z_top = cluster.z_top;
            detection.maybe_merged = cluster.maybe_merged ? 1 : 0;
            detection.zone = toDetectionZone(cluster.zone);
            // Preserve the detection when its power measurement is unavailable.
            detection.mean_power = std::isfinite(cluster.power_sum)
                ? static_cast<double>(cluster.power_sum) / cluster.num_points
                : 0.0;
            frame.detections.push_back(detection);
        }
        return frame;
    }

    std::string trackingSnapshot(const sp::PipelineResult& result,
        const std::vector<TrackOutput>& tracks, std::chrono::system_clock::time_point publishedAt,
        bool includeLost)
    {
        return trackingSnapshot(result.timestamp_us, tracks, publishedAt,
            sp::doorStateToString(result.estimated_door_state), std::nullopt, includeLost);
    }

    std::string trackingSnapshot(std::int64_t timestampUs, const std::vector<TrackOutput>& tracks,
        std::chrono::system_clock::time_point publishedAt, std::string_view doorState,
        std::optional<std::string_view> doorCommand, bool includeLost,
        std::optional<sp::DoorState> measuredDoorState)
    {
        const auto seconds = std::chrono::system_clock::to_time_t(publishedAt);
        std::tm utc{};
#ifdef _WIN32
        if (gmtime_s(&utc, &seconds) != 0) throw std::runtime_error("UTC conversion failed");
#else
        if (!gmtime_r(&seconds, &utc)) throw std::runtime_error("UTC conversion failed");
#endif
        char timestamp[32]{};
        if (!std::strftime(timestamp, sizeof(timestamp), "%Y-%m-%dT%H:%M:%SZ", &utc))
            throw std::runtime_error("UTC formatting failed");
        auto passengers = nlohmann::json::array();
        for (const auto& track : tracks)
        {
            const bool lost = includeLost && track.state == TrackState::LOST && track.lost && track.visible;
            if (track.state != TrackState::CONFIRMED && !lost) continue;
            if (lost && (track.id < 0 || !std::isfinite(track.x) || !std::isfinite(track.y)
                || !isDisplayAlpha(track.display_alpha) || std::string_view(toString(track.phase)) == "?"
                || std::string_view(toString(track.safety)) == "?"))
                continue;
            nlohmann::json passenger = {{"id", track.id}, {"x", track.x}, {"y", track.y},
                {"state", toString(track.phase)},
                {"safety_state", track.safety == Safety::NORMAL ? nlohmann::json(nullptr)
                    : nlohmann::json(toString(track.safety))}};
            if (lost)
            {
                passenger["lost"] = true;
                passenger["display_alpha"] = track.display_alpha;
            }
            passengers.push_back(std::move(passenger));
        }
        auto snapshot = nlohmann::json({{"timestamp", timestamp},
            {"timestamp_us", timestampUs}, {"door_state", doorState},
            {"door_command", doorCommand ? nlohmann::json(*doorCommand) : nlohmann::json(nullptr)}, {"passengers", passengers}});
        if (measuredDoorState) snapshot["measured_door_state"] = sp::doorStateToString(*measuredDoorState);
        const auto text = snapshot.dump();
        if (!isSnapshot(text)) throw std::runtime_error("invalid tracking snapshot");
        return text;
    }

    std::vector<TrackOutput> TrackingDemo::displayTracks(std::int64_t timestampUs,
        std::vector<TrackOutput>&& tracks)
    {
        if (displayStabilizer_) return displayStabilizer_->displayTracks(timestampUs, tracks);
        return std::move(tracks);
    }

    std::optional<std::string> TrackingDemo::process(const sp::PipelineResult& result,
        Clock::time_point now, std::chrono::system_clock::time_point publishedAt)
    {
        auto observation = observe(result);
        const auto tracks = displayTracks(result.timestamp_us, std::move(observation.tracks));
        if (lastPublish_ && now - *lastPublish_ < publishPeriod) return std::nullopt;
        const auto snapshot = trackingSnapshot(result, tracks, publishedAt, includeLost_);
        lastPublish_ = now;
        return snapshot; // No timer emits old data when Radar input stops.
    }

    FrameResult TrackingDemo::observe(const sp::PipelineResult& result)
    {
        return observe(result, toTrackingDoorState(result.estimated_door_state));
    }

    FrameResult TrackingDemo::observe(const sp::PipelineResult& result, DoorState doorState)
    {
        engine_.setHallEnabled(result.hall_enabled);
        auto observation = engine_.processFrame(toTrackingDetections(result), doorState);
        ++processedFrames_;
        return observation;
    }
}
