#pragma once

#include "elevsafe/door_simulation.h"
#include "hardware_bridge.h"
#include <iostream>
#include <syncstream>
#include <utility>

namespace elevsafe::model
{
    // Owned by the Radar thread and retained across Radar TCP sessions.
    class FeedbackDoor
    {
    public:
        using Door = DoorSimulation;
        using Time = Door::Time;
        using State = Door::State;
        using Mode = Door::Mode;

        explicit FeedbackDoor(HardwareBridge& bridge) : bridge_(bridge) {}

        void poll(Time now)
        {
            auto feedback = bridge_.drainFeedback();
            const auto previous = state_;
            if (feedback.identity)
            {
                const auto identity = std::pair{feedback.identity->boot, feedback.identity->session};
                if (deviceIdentity_ && *deviceIdentity_ != identity) ++deviceEpoch_;
                deviceIdentity_ = identity;
            }
            const bool failure = feedback.failedGeneration != generation_;
            generation_ = feedback.failedGeneration;
            state_ = map(feedback, now, bridge_.timedFeedback());
            usable_ = state_ != State::Unknown;
            buttons_ = usable_ ? std::move(feedback.buttons) : std::deque<Command>{};
            if (usable_ && previous == State::Unknown) ++revision_;
            activeTicket_ = feedback.activeTicket;
            if (failure || !usable_)
            {
                if (failure || previous != State::Unknown)
                {
                    ++revision_;
                    applied_.reset();
                    if (active_)
                        fail("device unavailable or invalid feedback", feedback.ready);
                }
                return;
            }
            for (const auto& event : feedback.results)
            {
                if (!active_ || event.ticket != active_->ticket) continue;
                if (!active_->publish && event.outcome == HardwareBridge::Outcome::Cancelled)
                {
                    active_.reset();
                    continue;
                }
                if (!event.response ||
                    (event.response->type != Type::Ack && event.response->type != Type::Done &&
                     event.response->type != Type::Applied && event.response->type != Type::Estimated))
                {
                    fail("request rejected, expired or cancelled");
                    return;
                }
                if (!active_->accepted)
                {
                    active_->accepted = true;
                    if (active_->publish && !bridge_.timedFeedback()) applied_ = active_->command;
                    std::osyncstream(std::cerr) << "[model-feedback] ACCEPTED ticket=" << event.ticket
                        << " command=" << Door::name(active_->command) << '\n';
                }
                if (event.response->type == Type::Applied)
                {
                    appliedTicket_ = event.ticket;
                    const auto reported = event.response->state;
                    const bool syncAtEndpoint = initialSyncSource(event.response->source) &&
                        (reported == model::State::Open || reported == model::State::Closed);
                    if (bridge_.exhibitFeedback())
                    {
                        active_->appliedAtEndpoint = syncAtEndpoint || reported == model::State::Held;
                        state_ = active_->appliedAtEndpoint ?
                            (reported == model::State::Closed ? State::Closed : State::Open) :
                            reported == model::State::Closing ? State::Closing : State::Opening;
                    }
                    if (active_->publish && !syncAtEndpoint) applied_ = active_->command;
                    std::osyncstream(std::cerr) << "[model-feedback] OUTPUT_APPLIED ticket=" << event.ticket << '\n';
                }
                if (event.response->type == Type::Estimated)
                {
                    estimatedTicket_ = event.ticket;
                    std::osyncstream(std::cerr) << "[model-feedback] TARGET_ESTIMATED ticket=" << event.ticket << '\n';
                    if (bridge_.exhibitFeedback())
                    {
                        state_ = active_->command == Door::Command::Close ? State::Closed : State::Open;
                        active_->estimateReceived = true;
                    }
                    // Hold keeps its manual priority until a new command or owner disconnect.
                    if (active_->command != Door::Command::Hold) { completed_ = true; active_.reset(); }
                }
                else if (event.response->type == Type::Done)
                {
                    completed_ = true;
                    std::osyncstream(std::cerr) << "[model-feedback] COMPLETED ticket=" << event.ticket
                        << " command=" << Door::name(active_->command) << " mode=AUTO\n";
                    active_.reset();
                }
            }
            if (bridge_.exhibitFeedback() && active_ && !active_->estimateReceived)
            {
                // STATUS can describe a superseded ticket or reach an endpoint before this ticket's estimate.
                if (appliedTicket_ == active_->ticket)
                    state_ = active_->command == Door::Command::Close ?
                        (active_->appliedAtEndpoint ? State::Closed : State::Closing) :
                        (active_->appliedAtEndpoint ? State::Open : State::Opening);
                else if (previous != State::Unknown)
                    state_ = previous;
            }
        }
        bool advanceMotion(Time) { return std::exchange(completed_, false); }

        bool autoClosing() const
        {
            return active_ && active_->mode == Mode::Auto && active_->command == Door::Command::Close &&
                active_->ticket == activeTicket_;
        }
        Mode mode() const { return active_ ? active_->mode : Mode::Auto; }
        State state() const { return state_; }
        State dashboardState() const
        {
            if (!bridge_.timedFeedback()) return state_;
            // Endpoint states in exhibit mode are timed estimates, using the existing Dashboard vocabulary.
            if (bridge_.exhibitFeedback() && (state_ == State::Open || state_ == State::Closed)) return state_;
            if ((state_ == State::Opening || state_ == State::Closing) &&
                (bridge_.exhibitFeedback() ? active_ && active_->ticket == appliedTicket_ :
                 activeTicket_ && activeTicket_ == appliedTicket_)) return state_;
            return State::Unknown;
        }
        std::deque<Command> takeButtons() { return std::exchange(buttons_, {}); }
        std::optional<HardwareBridge::Ticket> ticket() const
        {
            return active_ ? std::optional{active_->ticket} : std::nullopt;
        }
        bool applied(HardwareBridge::Ticket ticket) const { return appliedTicket_ == ticket; }
        bool estimated(HardwareBridge::Ticket ticket) const { return estimatedTicket_ == ticket; }
        auto deviceEpoch() const { return deviceEpoch_; }
        bool applyInitialSync(Door::Command command, bool fast)
        {
            return submit(command, Mode::Auto, fast ? Source::InitialSyncFast : Source::InitialSync);
        }
        bool applyRemote(Door::Command command, HardwareBridge::Authorization authorization)
        {
            return submit(command, Mode::Manual, Source::Remote, std::move(authorization));
        }
        std::optional<Door::Command> activeCommand() const
        {
            return active_ ? std::optional{active_->command} : std::nullopt;
        }
        bool apply(Door::Command command, Time) { return submit(command, Mode::Manual, Source::Local); }
        bool applyAuto(Door::Command command, Time)
        {
            return mode() == Mode::Auto && (!bridge_.timedFeedback() || bridge_.mockTimedFeedback()) &&
                submit(command, Mode::Auto, Source::Auto);
        }
        bool applyExhibitAuto(Door::Command command)
        {
            return bridge_.exhibitFeedback() && submit(command, Mode::Auto, Source::Auto);
        }
        std::optional<Door::Command> takeAppliedCommand() { return std::exchange(applied_, {}); }
        std::uint64_t revision() const { return revision_; }

        bool busyForMeasuredFollow() const
        {
            return active_ && (active_->command != Door::Command::Hold || !active_->estimateReceived);
        }
        bool applyMeasuredFollow(Door::Command command, HardwareBridge::Authorization authorization)
        {
            if (busyForMeasuredFollow() || !authorization.valid()) return false;
            authorization.measuredFollow = true;
            return submit(command, Mode::Auto,
                bridge_.serialMeasuredFollow() ? Source::MeasuredFollow : Source::Auto, std::move(authorization));
        }
        bool endRadar(bool prepareReplay = false, bool allowVirtualOpen = false)
        {
            bridge_.discardQueued();
            const bool awaitingDeclaration = prepareReplay && bridge_.prepareReplayDeclaration(allowVirtualOpen);
            if (!awaitingDeclaration && bridge_.timedFeedback()) bridge_.requestInhibit();
            completed_ = false;
            applied_.reset();
            if (active_) active_->publish = false;
            return awaitingDeclaration;
        }

        static State map(const HardwareBridge::Feedback& feedback, Time now, bool timed = false)
        {
            if (!feedback.connected || !feedback.ready || !feedback.status ||
                now - feedback.observed > std::chrono::milliseconds(750))
                return State::Unknown;
            const auto& status = *feedback.status;
            if (!status.boot || !status.session || status.stopped || status.fault ||
                (status.opened && status.closed)) return State::Unknown;
            if (timed && (!(status.flags & TimedEstimate) || status.opened || status.closed)) return State::Unknown;
            switch (status.state)
            {
            case model::State::Open:
            case model::State::Held:
                return (timed || status.opened) ? State::Open : State::Unknown;
            case model::State::Closed:
                return (timed || status.closed) ? State::Closed : State::Unknown;
            case model::State::Opening: return State::Opening;
            case model::State::Closing: return State::Closing;
            default: return State::Unknown;
            }
        }

    private:
        struct Active {
            HardwareBridge::Ticket ticket;
            Door::Command command;
            Mode mode;
            bool accepted{}, publish{true}, estimateReceived{}, appliedAtEndpoint{}, syncing{};
        };

        bool submit(Door::Command command, Mode mode, Source source,
            HardwareBridge::Authorization authorization = {})
        {
            const bool alreadyAtTarget = bridge_.timedFeedback() &&
                ((command == Door::Command::Close && state_ == State::Closed) ||
                 (command == Door::Command::Open && state_ == State::Open));
            if (!usable_) return false;
            if (bridge_.exhibitFeedback() && active_ && active_->command == command)
            {
                // Transfer an in-flight sync to eligible manual control without restarting the motor.
                if ((source == Source::Remote && authorization.valid()) ||
                    (source == Source::Local && active_->syncing))
                {
                    active_->mode = Mode::Manual;
                    active_->syncing = false;
                    return true;
                }
                if (!active_->syncing || source != Source::InitialSyncFast) return false;
            }
            const bool sync = initialSyncSource(source);
            const bool replacesSync = active_ && active_->syncing;
            if (alreadyAtTarget || (!sync && active_ && active_->command == command && active_->mode == mode))
                return false;
            const bool safety = mode == Mode::Auto && command == Door::Command::Hold &&
                active_ && (active_->mode == Mode::Auto || bridge_.exhibitFeedback()) &&
                active_->command == Door::Command::Close;
            if (mode == Mode::Auto && active_ && active_->command == Door::Command::Close && !safety && !replacesSync)
                return false;
            const auto wire = command == Door::Command::Open ? Command::Open :
                command == Door::Command::Close ? Command::Close : Command::Hold;
            auto ticket = bridge_.submitFeedback(wire, source,
                (safety || replacesSync) ? std::optional{active_->ticket} : std::nullopt, std::move(authorization));
            if (!ticket)
            {
                fail(safety ? "safety HOLD submission failed" : "device submission failed");
                return false;
            }
            active_ = Active{.ticket = *ticket, .command = command, .mode = mode, .syncing = sync};
            std::osyncstream(std::cerr) << "[model-feedback] PENDING ticket=" << *ticket
                << " command=" << Door::name(command) << " source=" << static_cast<int>(source) << '\n';
            return true;
        }
        void fail(const char* reason, bool invalidate = true)
        {
            std::osyncstream(std::cerr) << "[model-feedback] FAILED ticket="
                << (active_ ? active_->ticket : 0) << " reason=" << reason << '\n';
            state_ = State::Unknown;
            appliedTicket_ = 0;
            completed_ = false;
            usable_ = false;
            applied_.reset();
            active_.reset();
            ++revision_;
            if (invalidate) bridge_.requestInhibit();
        }

        HardwareBridge& bridge_;
        std::optional<Active> active_;
        std::optional<Door::Command> applied_;
        std::uint64_t generation_{}, revision_{}, deviceEpoch_{};
        std::optional<std::pair<Id, Id>> deviceIdentity_;
        State state_{State::Unknown};
        bool usable_{}, completed_{};
        HardwareBridge::Ticket activeTicket_{}, appliedTicket_{}, estimatedTicket_{};
        std::deque<Command> buttons_;
    };

    // One runtime seam for the existing arbitration and Snapshot publishers.
    class DoorTarget
    {
    public:
        using Door = DoorSimulation;
        explicit DoorTarget(FeedbackDoor* feedback) : feedback_(feedback) {}
        bool feedbackMode() const { return feedback_ != nullptr; }
        auto state() const { return feedback_ ? feedback_->state() : simulation_.state(); }
        auto dashboardState() const { return feedback_ ? feedback_->dashboardState() : simulation_.state(); }
        auto mode() const { return feedback_ ? feedback_->mode() : simulation_.mode(); }
        auto activeCommand() const { return feedback_ ? feedback_->activeCommand() : simulation_.activeCommand(); }
        auto takeAppliedCommand() { return feedback_ ? feedback_->takeAppliedCommand() : simulation_.takeAppliedCommand(); }
        bool advanceMotion(Door::Time now) { return feedback_ ? feedback_->advanceMotion(now) : simulation_.advanceMotion(now); }
        bool apply(Door::Command cmd, Door::Time now) { return feedback_ ? feedback_->apply(cmd, now) : simulation_.apply(cmd, now); }
        bool applyAuto(Door::Command cmd, Door::Time now) { return feedback_ ? feedback_->applyAuto(cmd, now) : simulation_.applyAuto(cmd, now); }
        bool autoClosing() const { return feedback_ ? feedback_->autoClosing() : mode() == Door::Mode::Auto; }
        void recordManualTakeover() { simulation_.recordManualTakeover(); }
    private:
        FeedbackDoor* feedback_;
        Door simulation_;
    };
}
