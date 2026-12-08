#pragma once

#include "feedback_door.h"
#include "common/door_state.h"

namespace elevsafe::model
{
    // One instance per explicitly armed replay. Observations are submitted
    // only after B and C have processed a fresh frame.
    class ExhibitInitialSync
    {
    public:
        using Door = DoorSimulation;
        using RadarState = sp::DoorState;
        enum class Phase { Disabled, Waiting, Moving, Complete, Cancelled };
        struct Request
        {
            Door::Command command;
            bool fast;
        };

        explicit ExhibitInitialSync(bool enabled, bool viewEstimator = false, bool endpointOnly = false)
            : phase_(enabled ? Phase::Waiting : Phase::Disabled), viewEstimator_(viewEstimator), endpointOnly_(endpointOnly) {}

        bool pending() const { return phase_ == Phase::Waiting || phase_ == Phase::Moving; }
        bool moving() const { return phase_ == Phase::Moving; }
        Phase phase() const { return phase_; }
        void cancel() { if (pending()) phase_ = Phase::Cancelled; }

        void observe(RadarState state)
        {
            if (!pending()) return;
            // A static first OPEN/CLOSED may come from motion.initial. A
            // direction or a later transition is evidence from B processing.
            if ((viewEstimator_ && state != RadarState::UNKNOWN) || state == RadarState::OPENING || state == RadarState::CLOSING ||
                (observed_ && state != *observed_))
                confirmed_ = true;
            observed_ = state;
        }

        std::optional<Request> next(Door::State device, bool fresh, bool mayClose,
            bool fastEnabled, bool applied, bool finished)
        {
            if (!pending() || !fresh || !confirmed_ || !observed_ ||
                *observed_ == RadarState::UNKNOWN || device == Door::State::Unknown)
                return {};
            const auto state = *observed_;
            const bool opening = state == RadarState::OPEN || state == RadarState::OPENING;
            const auto command = opening ? Door::Command::Open : Door::Command::Close;
            const bool endpoint = state == RadarState::OPEN || state == RadarState::CLOSED;
            // Managed replays may observe a provisional direction before B rejects a flip.
            if (endpointOnly_ && !endpoint) return {};
            const bool atTarget = device == (opening ? Door::State::Open : Door::State::Closed);

            if (atTarget && (!last_ || finished))
            {
                if (endpoint) phase_ = Phase::Complete;
                return {};
            }
            if ((!opening && !mayClose) || (last_ && !applied && !finished))
                return {};
            const Request target{command, endpoint && fastEnabled};
            if (last_ && last_->command == command && (last_->fast || !target.fast))
                return {};
            return target;
        }

        void alignedBeforePlayback() { phase_ = Phase::Complete; }

        void submitted(Request target, HardwareBridge::Ticket ticket)
        {
            last_ = target;
            ticket_ = ticket;
            phase_ = Phase::Moving;
        }

        HardwareBridge::Ticket ticket() const { return ticket_; }

    private:
        Phase phase_;
        std::optional<RadarState> observed_;
        bool viewEstimator_{}, endpointOnly_{}, confirmed_{};
        std::optional<Request> last_;
        HardwareBridge::Ticket ticket_{};
    };
} // namespace elevsafe::model
