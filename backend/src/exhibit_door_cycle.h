#pragma once

#include "device_protocol.h"
#include "elevsafe/door_simulation.h"

namespace elevsafe::model
{
    // Backend-owned dwell for the tabletop model. A button release only changes
    // its own hold; the Relay owner and C decision remain independent.
    class ExhibitDoorCycle
    {
    public:
        using Door = DoorSimulation;

        void reset()
        {
            discardPhysical();
            remoteHold_ = backendHold_ = cycleOpen_ = false;
            cClose_ = false;
            deadline_.reset();
        }

        void discardPhysical()
        {
            if (physicalHold_) deadline_.reset();
            physicalOpen_ = physicalHold_ = false;
        }

        void observeSafety(bool hold, bool clear)
        {
            if (hold)
            {
                safetyHold_ = safetyCycle_ = true;
                cClose_ = false;
                deadline_.reset();
            }
            else
            {
                cClose_ = clear && safetyCycle_;
                if (cClose_) safetyHold_ = false;
            }
        }

        bool safetyHold() const { return safetyHold_; }
        bool blocksMeasuredFollow(Door::Command target) const
        {
            return physicalOpen_ || physicalHold_ || remoteHold_ || backendHold_ ||
                (safetyCycle_ && !(safetyHold_ && target == Door::Command::Open));
        }

        bool finishSafetyCloseAtEndpoint(Door::State state, bool idle)
        {
            if (!cClose_ || state != Door::State::Closed || !idle || blocks(Door::Command::Close))
                return false;
            applied(Door::Command::Close);
            return true;
        }

        bool blocksBackendCommand(Door::Command command) const
        {
            return command == Door::Command::Close &&
                (physicalOpen_ || remoteHold_ || safetyHold_);
        }

        bool blocks(Door::Command command) const
        {
            return blocksBackendCommand(command) || (command == Door::Command::Close && backendHold_);
        }

        std::optional<Door::Command> button(Command input)
        {
            switch (input)
            {
            case Command::Open:
                physicalOpen_ = true;
                return Door::Command::Open;
            case Command::Hold:
                if (physicalOpen_)
                {
                    physicalHold_ = true;
                    deadline_.reset();
                    return Door::Command::Hold;
                }
                return {};
            case Command::None:
                discardPhysical();
                return {};
            case Command::Close:
                // Physical requests reach this method only after the host grants local control.
                if (!physicalOpen_ && !backendHold_ && !safetyHold_) return Door::Command::Close;
                return {};
            }
            return {};
        }

        void remoteApplied(Door::Command command)
        {
            discardPhysical();
            remoteHold_ = command == Door::Command::Hold;
            backendHold_ = false;
            applied(command);
        }

        void backendApplied(Door::Command command)
        {
            backendHold_ = command == Door::Command::Hold;
            applied(command);
        }

        void applied(Door::Command command)
        {
            cycleOpen_ = command != Door::Command::Close;
            if (!cycleOpen_) safetyCycle_ = safetyHold_ = cClose_ = false;
            deadline_.reset();
        }

        void physicalApplied(Door::Command command)
        {
            if (command == Door::Command::Close) remoteHold_ = false;
            applied(command);
        }

        bool closeDue(Door::Time now, bool openAndFresh, bool closeObservationReady = true, bool normalDwell = true)
        {
            if (safetyCycle_)
                return cClose_ && openAndFresh && closeObservationReady && !blocks(Door::Command::Close);
            if (!normalDwell || !cycleOpen_ || !openAndFresh || remoteHold_ || backendHold_ || physicalHold_)
            {
                deadline_.reset();
                return false;
            }
            if (!deadline_) deadline_ = now + Door::openHoldDuration;
            return closeObservationReady && !physicalOpen_ && now >= *deadline_;
        }

    private:
        bool physicalOpen_{}, physicalHold_{}, remoteHold_{}, backendHold_{};
        bool safetyHold_{}, safetyCycle_{}, cClose_{}, cycleOpen_{};
        std::optional<Door::Time> deadline_;
    };
} // namespace elevsafe::model
