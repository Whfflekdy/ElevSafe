#pragma once
#include "feedback_door.h"
#include "common/door_state.h"
#include <algorithm>
#include <filesystem>
#include <fstream>

namespace elevsafe::model
{
    // The launcher mirrors a successful Emulator lease with a shorter expiry.
    // Each Radar connection can claim one epoch, and each epoch only once.
    class ExhibitMeasuredFollow
    {
    public:
        ~ExhibitMeasuredFollow() { revoke(); }
        using Door = DoorSimulation;
        using RadarState = sp::DoorState;
        using Clock = Door::Clock;

        void observe(RadarState state)
        {
            if (state != RadarState::OPEN && state != RadarState::CLOSED) { pause(); return; }
            if (endpoint_ != state) { endpoint_ = state; count_ = 0; }
            if (count_ < 3) ++count_;
        }

        void pause() { endpoint_.reset(); count_ = 0; }

        void systemClosed()
        {
            pause();
            waitForClosed_ = true;
            std::osyncstream(std::cerr) << "[measured-follow] automatic CLOSE estimated; waiting for measured CLOSED\n";
        }

        void revoke()
        {
            if (permit_) permit_->store(false);
            permit_.reset();
            pause();
        }

        std::optional<HardwareBridge::Authorization> authorization(
            const std::filesystem::path& file, bool approvedReplay, std::uint64_t& lastEpoch,
            Clock::time_point now, Clock::time_point observation)
        {
            using namespace std::chrono;
            std::ifstream input(file);
            std::uint64_t epoch{};
            std::int64_t issued{}, expires{};
            char trailing{};
            const auto wall = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
            if (!approvedReplay || !(input >> epoch >> issued >> expires) || (input >> trailing) ||
                !epoch || issued < wall - 1500 || issued > wall || expires <= wall ||
                expires > issued + 1500 || (epoch_ ? epoch != epoch_ : epoch <= lastEpoch))
            {
                revoke();
                return {};
            }
            if (!epoch_)
            {
                epoch_ = lastEpoch = epoch;
                pause();
                std::osyncstream(std::cerr) << "[measured-follow] replay epoch=" << epoch << '\n';
            }
            if (!permit_) permit_ = std::make_shared<std::atomic_bool>(true);
            return HardwareBridge::Authorization{permit_, std::min(now + milliseconds(expires - wall),
                observation + seconds(1))};
        }

        std::optional<Door::Command> target(Door::State state)
        {
            if (!endpoint_ || count_ < 3) return {};
            if (waitForClosed_ && *endpoint_ == RadarState::CLOSED)
            {
                waitForClosed_ = false;
                std::osyncstream(std::cerr) << "[measured-follow] measured CLOSED confirmed; next OPEN eligible\n";
            }
            if (!waitForClosed_ && *endpoint_ == RadarState::OPEN && state == Door::State::Closed) return Door::Command::Open;
            if (*endpoint_ == RadarState::CLOSED && state == Door::State::Open) return Door::Command::Close;
            return {};
        }

    private:
        std::optional<RadarState> endpoint_;
        bool waitForClosed_{};
        unsigned count_{};
        std::uint64_t epoch_{};
        std::shared_ptr<std::atomic_bool> permit_;
    };
}
