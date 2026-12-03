#include "elevsafe/retina_protocol.h"
#include "elevsafe/signal_adapter.h"
#include "elevsafe/tracking_adapter.h"

#include <bit>
#include <chrono>
#include <iostream>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

namespace
{
    using nlohmann::json;
    static_assert(std::endian::native == std::endian::little);
    static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);

    template<class T>
    T read()
    {
        T value{};
        if (!std::cin.read(reinterpret_cast<char*>(&value), sizeof(value)))
            throw std::runtime_error("truncated frame input");
        return value;
    }

    json frameResult(elevsafe::sp::SignalPipeline& pipeline, elevsafe::TrackingDemo& tracking,
        const elevsafe::RadarFrame& frame, std::size_t index, std::uint64_t deltaUs)
    {
        const auto start = std::chrono::steady_clock::now();
        const auto result = pipeline.process(elevsafe::toSignalFrame(frame), {});
        const auto observation = tracking.observe(result);
        const auto processingUs = std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count();

        json tracks = json::array();
        for (const auto& track : observation.tracks)
        {
            const auto phase = elevsafe::toString(track.phase);
            const auto safety = elevsafe::toString(track.safety);
            tracks.push_back({
                {"id", track.id}, {"state", track.state == TrackState::LOST ? "LOST" :
                    track.state == TrackState::CONFIRMED ? "CONFIRMED" : "TENTATIVE"},
                {"lost", track.lost}, {"x", track.x}, {"y", track.y}, {"z", track.z},
                {"zone", elevsafe::toString(track.zone)}, {"z_top", track.z_top},
                {"n_points", track.n_points}, {"time_since_update_s", track.time_since_update_s},
                {"phase", phase}, {"safety", safety}
            });
        }

        json clusters = json::array();
        for (const auto& cluster : result.clusters)
            clusters.push_back({{"id", cluster.cluster_id}, {"num_points", cluster.num_points}});

        json command = nullptr;
        switch (observation.door_command)
        {
        case elevsafe::DoorCommand::OPEN: command = "OPEN"; break;
        case elevsafe::DoorCommand::HOLD: command = "HOLD"; break;
        case elevsafe::DoorCommand::CLOSE: command = "CLOSE"; break;
        case elevsafe::DoorCommand::NONE: break;
        }

        return {
            {"kind", "frame"}, {"frame_index", index}, {"frame_count", frame.frameCount},
            {"timestamp_us", frame.timestampUs}, {"delta_us", deltaUs},
            {"point_count", frame.points.size()}, {"b_cluster_count", clusters.size()},
            {"b_clusters", std::move(clusters)}, {"b_hall_enabled", result.hall_enabled},
            {"b_door_state", elevsafe::sp::doorStateToString(result.estimated_door_state)},
            {"c_processed_frames", tracking.processedFrames()}, {"c_tracks", std::move(tracks)},
            {"c_safety", elevsafe::toString(observation.safety_state)},
            {"c_door_request", std::move(command)}, {"c_hold_exceeded", observation.hold_exceeded},
            {"c_door_open_limit_warning", observation.door_open_limit_warning},
            {"c_reason", observation.reason}, {"processing_us", processingUs}, {"error", nullptr}
        };
    }
}

int main(int argc, char** argv)
{
    std::size_t index = 0;
    try
    {
        if (argc != 2)
            throw std::runtime_error("usage: pcr_evaluation_runner SIGNAL_CONFIG < session.frames");
#ifdef _WIN32
        if (_setmode(_fileno(stdin), _O_BINARY) == -1)
            throw std::runtime_error("could not set binary input mode");
#endif
        elevsafe::sp::Config config;
        if (!config.load(argv[1]))
            throw std::runtime_error("could not load signal config");
        elevsafe::sp::SignalPipeline pipeline(config);
        if (!pipeline.ok())
            throw std::runtime_error("invalid signal config");
        const auto background = config.getPath("background.map_path", "");
        if (!background.empty() && !pipeline.usesBackground())
            throw std::runtime_error("configured background map could not be loaded");

        elevsafe::TrackingDemo tracking;
        const json header = {{"kind", "run"}, {"wire_version", 1},
            {"product_git_sha", ELEVSAFE_EVALUATION_SHA}, {"configuration", ELEVSAFE_EVALUATION_CONFIGURATION},
            {"background_path", background}, {"background_enabled", pipeline.usesBackground()}};
        std::cout << header.dump() << '\n';
        std::uint64_t elapsed = 0;
        while (std::cin.peek() != std::char_traits<char>::eof())
        {
            elevsafe::RadarFrame frame;
            frame.frameCount = read<std::uint32_t>();
            const auto deltaUs = read<std::uint64_t>();
            static constexpr auto maxTime = static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());
            const auto count = read<std::uint32_t>();
            if (count > elevsafe::kMaxPointCount)
                throw std::runtime_error("point count exceeds Retina limit");
            static_assert(sizeof(elevsafe::RadarPoint) == 24);
            frame.points.reserve(count);
            for (std::uint32_t i = 0; i < count; ++i)
            {
                frame.points.push_back({read<float>(), read<float>(), read<float>(),
                    read<float>(), read<float>(), read<std::int32_t>()});
            }
            // Recorder delta on the first retained frame can refer to a preceding cut frame.
            if (index != 0)
            {
                if (deltaUs > maxTime - elapsed)
                    throw std::runtime_error("observation clock overflow");
                elapsed += deltaUs;
            }
            frame.timestampUs = elapsed;
            std::cout << frameResult(pipeline, tracking, frame, index, deltaUs).dump() << '\n';
            if (!std::cout)
                throw std::runtime_error("could not write frame result");
            ++index;
        }
        if (std::cin.bad())
            throw std::runtime_error("could not read frame input");
        std::cout.flush();
        if (!std::cout)
            throw std::runtime_error("could not flush frame output");
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << "frame " << index << ": " << error.what() << '\n';
        return 1;
    }
}
