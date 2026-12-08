#include "door_controller.h"

namespace elevsafe::model
{
Controller::Controller(Id boot, Settings settings, Emit emit, void *context, bool watchdogReset,
                       Device device, bool pwmBuild)
    : boot_(boot), device_(device), pwmBuild_(pwmBuild), settings_(settings), emit_(emit), context_(context)
{
    if (watchdogReset && !timed())
    {
        state_ = State::Fault;
        reason_ = Reason::Blocked;
    }
}
Message Controller::status(Type type) const
{
    Message m{type, boot_, session_};
    m.state = timed() && type != Type::Status && type != Type::Applied && type != Type::Estimated && state_ != State::Stopped && state_ != State::Fault
        ? State::Unknown : state_;
    m.opened = !timed() && qualified_ && stable_.opened;
    m.closed = !timed() && qualified_ && stable_.closed;
    m.stopped = state_ == State::Stopped;
    m.fault = state_ == State::Fault;
    m.active = active_ ? active_->request.id : 0;
    m.reason = reason_;
    if (timed() && type == Type::Status)
    {
        m.device = device_;
        m.firmware = reportedFirmwareVersion();
        m.flags = demoCapable() ? identity(Type::Identity, 0).flags :
            TimedEstimate | (armed_ ? Recovered : 0u) | (pwmBuild_ ? PwmBuild : 0u);
    }
    return m;
}
Output Controller::output() const
{
    return {drive_, state_ != State::Unknown, state_ == State::Fault || state_ == State::Stopped};
}
void Controller::finish(Type type, Reason reason)
{
    if (!active_)
        return;
    auto &entry = *active_;
    active_ = nullptr;
    auto m = status(type);
    m.id = entry.request.id;
    m.command = entry.request.command;
    m.source = entry.request.source;
    m.reason = reason;
    entry.result = m;
    send(m);
}
void Controller::inhibit(State state, Reason why)
{
    bool changed = state_ != state || reason_ != why;
    savedEndpoint_ = State::Unknown;
    startEpoch_ = 0;
    stageMode_ = awaitStart_ = chordReleased_ = suppressAfterStart_ = false;
    chordAt_ = 0;
    drive_ = Drive::Off;
    outputStarted_.reset();
    state_ = state;
    reason_ = why;
    armed_ = false;
    demoEnabled_ = false;
    syncEnabled_ = false;
    measuredFollowEnabled_ = false;
    buttonsReleased_ = false;
    exhibitOpenSince_.reset();
    exhibitHoldSent_ = false;
    finish(Type::Fault, why);
    if (changed)
        send(status(state == State::Fault ? Type::Fault : Type::Event));
}
void Controller::button(Command command)
{
    auto event = status(Type::Button);
    event.id = ++buttonSequence_;
    event.source = Source::Local;
    event.command = command;
    send(event);
}
void Controller::sample(Millis now, Pins pins)
{
    if (!sampled_ || pins.opened != raw_.opened || pins.closed != raw_.closed)
    {
        changed_ = now;
        sampled_ = true;
        qualified_ = false;
    }
    if (pins.openButton != raw_.openButton || pins.closeButton != raw_.closeButton)
        buttonsChanged_ = now;
    if (pins.stop != raw_.stop)
        stopChanged_ = now;
    if (pins.stop || now - stopChanged_ >= settings_.debounce)
        stable_.stop = pins.stop;
    raw_ = pins;
    if (session_ && now - contact_ >= settings_.heartbeatTimeout)
        disconnect();
    if (drive_ != Drive::Off && now - started_ >= settings_.travelTimeout)
        inhibit(State::Fault, Reason::Timeout);
    if (pins.stop)
        inhibit(State::Stopped, Reason::Stop);
    if (now - buttonsChanged_ >= settings_.debounce)
    {
        const bool openPressed = pins.openButton && !stable_.openButton;
        const bool closePressed = pins.closeButton && !stable_.closeButton;
        const bool buttonEdge = openPressed || closePressed;
        stable_.openButton = pins.openButton;
        stable_.closeButton = pins.closeButton;
        if (!pins.openButton && !pins.closeButton && !pins.suppressButtons)
            buttonsReleased_ = true;
        if (buttonEdge && !demoCapable()) send(status(Type::Event));
        if (stageMode_ && (awaitStart_ || suppressAfterStart_))
        {
            if (!pins.openButton && !pins.closeButton)
            {
                chordReleased_ = true;
                suppressAfterStart_ = false;
            }
            if (awaitStart_ && startEpoch_ && chordReleased_ && pins.openButton && pins.closeButton &&
                !pins.stop && armed_ && demoEnabled_ && !hostInhibited_ && !active_ && drive_ == Drive::Off)
            {
                if (!chordAt_) chordAt_ = now;
                if (now - chordAt_ >= 1000)
                {
                    Message start{Type::StageStart, boot_, session_, startEpoch_};
                    start.state = state_;
                    send(start);
                    awaitStart_ = false;
                    suppressAfterStart_ = true;
                    buttonsReleased_ = false;
                }
            }
            else chordAt_ = 0;
        }
        else if (settings_.exhibitDemo)
        {
            if (buttonsReleased_ && demoEnabled_ && armed_ && !pins.stop && !pins.suppressButtons)
            {
                if (openPressed)
                {
                    exhibitOpenSince_ = now;
                    exhibitHoldSent_ = false;
                    button(Command::Open);
                }
                if (exhibitOpenSince_ && !pins.openButton)
                {
                    exhibitOpenSince_.reset();
                    button(Command::None); // Release only the physical OPEN/HOLD.
                }
                else if (exhibitOpenSince_ && !exhibitHoldSent_ && now - *exhibitOpenSince_ >= 1000)
                {
                    exhibitHoldSent_ = true;
                    button(Command::Hold);
                }
                if (closePressed && !pins.openButton)
                    button(Command::Close);
            }
        }
        else
        {
            if (pins.suppressButtons || (pins.openButton && pins.closeButton)) buttonsReleased_ = false;
            if (buttonEdge && buttonsReleased_ && demoEnabled_ && armed_ && !pins.stop)
            {
                buttonsReleased_ = false;
                button(pins.openButton ? Command::Open : Command::Close);
            }
        }
    }
    if (now - changed_ >= settings_.debounce)
    {
        stable_.opened = pins.opened;
        stable_.closed = pins.closed;
        qualified_ = true;
        if (timed()) return;
        if (stable_.opened && stable_.closed && !pins.stop)
            inhibit(State::Fault, Reason::LimitConflict);
        if (state_ == State::Unknown && reason_ == Reason::None && stable_.opened != stable_.closed)
        {
            state_ = stable_.opened ? State::Open : State::Closed;
            armed_ = true;
        }
        if ((drive_ == Drive::Open && stable_.opened && !stable_.closed) ||
            (drive_ == Drive::Close && stable_.closed && !stable_.opened))
        {
            const bool holding = active_ && active_->request.command == Command::Hold;
            state_ = holding ? State::Held : drive_ == Drive::Open ? State::Open : State::Closed;
            drive_ = Drive::Off;
            if (holding)
                active_ = nullptr;
            else
                finish(Type::Done, Reason::None);
        }
    }
}
void Controller::disconnect()
{
    inhibit(State::Fault, Reason::LinkLost);
    demoEnabled_ = false;
    syncEnabled_ = false;
    buttonsReleased_ = false;
    buttonSequence_ = 0;
    session_ = 0;
    highest_ = 0;
    lastInhibit_ = 0;
    history_ = {};
}
void Controller::recover()
{
    if (timed() || !session_ || !qualified_ || stable_.stop || raw_.stop || stable_.opened == stable_.closed ||
        drive_ != Drive::Off)
        return;
    state_ = stable_.opened ? State::Open : State::Closed;
    reason_ = Reason::None;
    armed_ = true;
    hostInhibited_ = false;
    send(status());
}
bool Controller::declareInitialPosition(Drive endpoint)
{
    if (!timed() || armed_ || !session_ || !qualified_ || stable_.stop || raw_.stop || active_ ||
        drive_ != Drive::Off || (endpoint != Drive::Open && endpoint != Drive::Close))
        return false;
    savedEndpoint_ = State::Unknown;
    state_ = endpoint == Drive::Open ? State::Open : State::Closed;
    armed_ = true;
    reason_ = Reason::None;
    hostInhibited_ = false;
    send(status());
    return true;
}
Millis Controller::motionDuration() const
{
    return drive_ != Drive::Off ? selectedDuration_ : 0;
}
void Controller::timedDriveApplied(Millis now, Drive direction, bool targetPulseApplied)
{
    if (!timed() || !armed_ || raw_.stop || !active_ || direction == Drive::Off || direction != drive_)
        return;
    if (!outputStarted_) outputStarted_ = now;
    if (demoEnabled_ && !driveReported_)
    {
        driveReported_ = true;
        reportDemo(Type::Applied, active_->request);
    }
    const auto duration = motionDuration();
    if (!targetPulseApplied || now - *outputStarted_ < duration)
        return;
    state_ = active_->request.command == Command::Hold ? State::Held :
        direction == Drive::Open ? State::Open : State::Closed;
    drive_ = Drive::Off;
    const auto request = active_->request;
    active_ = nullptr;
    outputStarted_.reset();
    if (demoEnabled_) reportDemo(Type::Estimated, request);
    send(status()); // Open-loop estimate. Never resolve the request with DONE.
}
void Controller::reject(const Message &req, Reason why)
{
    auto m = status(Type::Fault);
    m.id = req.id;
    m.reason = why;
    m.command = req.command;
    m.source = req.source;
    send(m);
}
bool Controller::demoCapable() const
{
    return timed() && settings_.integratedDemo &&
        (device_ == Device::Virtual || (device_ == Device::Esp32Wroom32E && pwmBuild_));
}

void Controller::reportDemo(Type type, const Message& request)
{
    auto m = status(type);
    m.id = request.id;
    m.command = request.command;
    m.source = request.source;
    send(m);
}

bool Controller::measuredFollowCapable() const
{
    return settings_.measuredFollow && settings_.exhibitDemo && demoCapable() &&
        device_ == Device::Esp32Wroom32E && pwmBuild_;
}

Id Controller::reportedFirmwareVersion() const
{
    if (stageCapable()) return stageFirmwareVersion;
    if (measuredFollowCapable()) return measuredFollowFirmwareVersion;
    return settings_.estimatedCloseTravel ? exhibitFirmwareVersion : firmwareVersion;
}

Message Controller::identity(Type type, Id id) const
{
    auto m = status(type);
    m.id = id;
    m.device = device_;
    m.firmware = reportedFirmwareVersion();
    m.flags = CanInhibit;
    if (stageCapable()) m.flags |= CanStageStart;
    if (measuredFollowCapable()) m.flags |= CanMeasuredFollow;
    if (pwmBuild_) m.flags |= PwmBuild;
    if (timed()) m.flags |= TimedEstimate;
    if (armed_) m.flags |= Recovered;
    if (demoCapable()) m.flags |= IntegratedDemo | (settings_.exhibitDemo ? ExhibitDemo : 0u);
    if (demoEnabled_ && armed_ && !hostInhibited_ && !raw_.stop && qualified_ &&
        state_ != State::Unknown && state_ != State::Stopped && state_ != State::Fault)
        m.flags |= MotionReady | OutputAllowed;
    if (hostInhibited_) m.flags |= InhibitLatched;
    if (!timed() && armed_ && session_ && !hostInhibited_ && !raw_.stop && qualified_ &&
        !(stable_.opened && stable_.closed) && (m.state != State::Unknown) &&
        ((m.state != State::Open && m.state != State::Held) || m.opened) &&
        (m.state != State::Closed || m.closed))
    {
        if (pwmBuild_) m.flags |= OutputAllowed;
        if (pwmBuild_ || device_ == Device::Virtual) m.flags |= MotionReady;
    }
    return m;
}

void Controller::receive(Millis now, const Message &req)
{
    if (req.boot != boot_ || !req.session)
        return;
    if (req.type == Type::Hello && !session_)
    {
        session_ = req.session;
        contact_ = now;
        send(status());
        return;
    }
    if (req.session != session_)
        return;
    if (req.type == Type::Ping || req.type == Type::Hello)
    {
        contact_ = now;
        send(status());
        return;
    }
    if (req.type == Type::Identify && req.id == 0)
    {
        send(identity(Type::Identity, 0));
        return;
    }
    if (req.type == Type::EnableDemo)
    {
        if (demoCapable() && !req.id && armed_ && !hostInhibited_ && !raw_.stop)
        {
            if (!demoEnabled_)
            {
                buttonsReleased_ = false;
                stageMode_ = stageCapable() && (req.flags & ArmStageStart);
                awaitStart_ = stageMode_;
                syncEnabled_ = settings_.exhibitDemo && (req.flags & ArmInitialSync);
                measuredFollowEnabled_ = measuredFollowCapable() && (req.flags & ArmMeasuredFollow);
            }
            demoEnabled_ = true;
            send(identity(Type::Identity, 0));
            send(status());
        }
        return;
    }
    if (req.type == Type::StageResume)
    {
        // Only a planned, quiescent cut owns this one-use checkpoint.
        if (stageCapable() && !armed_ && savedEndpoint_ == req.state &&
            savedSession_ == req.active && savedInhibit_ == req.id && now - savedAt_ <= 15000 &&
            declareInitialPosition(req.state == State::Open ? Drive::Open : Drive::Close))
            savedEndpoint_ = State::Unknown;
        return;
    }
    if (req.type == Type::StageArm)
    {
        if (stageMode_ && awaitStart_ && !startEpoch_ && req.id && state_ == req.state &&
            armed_ && demoEnabled_ && !hostInhibited_ && !active_ && drive_ == Drive::Off && !raw_.stop)
        {
            startEpoch_ = req.id;
            chordAt_ = 0;
            chordReleased_ = false;
        }
        return;
    }
    const bool transfer = req.type == Type::StageHandoff && stageCapable() && hostInhibited_ &&
        req.active == lastInhibit_ && savedInhibit_ == lastInhibit_ && savedSession_ == session_ &&
        savedEndpoint_ != State::Unknown && now - savedAt_ <= 15000 && req.id > lastInhibit_;
    if (req.type == Type::Inhibit || (req.type == Type::StageHandoff && stageCapable()))
    {
        if (!req.id || req.id < lastInhibit_ || (req.id == lastInhibit_ && !hostInhibited_))
            return;
        lastInhibit_ = req.id;
        if (highest_ < req.id) highest_ = req.id;
        const State checkpoint = stageMode_ && demoEnabled_ && armed_ && !hostInhibited_ && !raw_.stop &&
            !active_ && drive_ == Drive::Off ? state_ : State::Unknown;
        if (!hostInhibited_)
        {
            hostInhibited_ = true;
            if (state_ == State::Stopped || state_ == State::Fault)
                inhibit(state_, reason_);
            else
                inhibit(State::Fault, Reason::Blocked);
        }
        if (checkpoint == State::Closed || checkpoint == State::Open || checkpoint == State::Held)
        {
            savedEndpoint_ = checkpoint == State::Held ? State::Open : checkpoint;
            savedSession_ = session_;
            savedInhibit_ = req.id;
            savedAt_ = now;
        }
        if (!transfer && req.id != savedInhibit_) savedEndpoint_ = State::Unknown;
        auto reply = identity(Type::Inhibited, req.id);
        if (transfer) reply.state = savedEndpoint_;
        send(reply);
        if (transfer)
        {
            const auto endpoint = savedEndpoint_;
            const auto owner = session_;
            disconnect();
            savedEndpoint_ = endpoint;
            savedSession_ = owner;
            savedInhibit_ = req.id;
            // Keep the original INHIBIT timestamp; a handoff never extends the deadline.
        }
        return;
    }
    if (req.type != Type::Command)
        return;
    const bool sync = initialSyncSource(req.source);
    const bool measured = req.source == Source::MeasuredFollow;
    if ((stageMode_ && awaitStart_ && (!sync || startEpoch_)) || (measured && (!demoEnabled_ || !measuredFollowEnabled_ || !qualified_ ||
            (req.command != Command::Open && req.command != Command::Close))) || (sync && (!syncEnabled_ || (req.command != Command::Open && req.command != Command::Close))) ||
        (demoCapable() && !demoEnabled_) || (timed() && !demoEnabled_ && req.source != Source::Local) ||
        (demoEnabled_ && device_ == Device::Esp32Wroom32E && req.source == Source::Auto &&
         (!settings_.exhibitDemo || req.command == Command::Open)))
    {
        reject(req, Reason::Blocked);
        return;
    }
    if (hostInhibited_)
    {
        if (highest_ < req.id) highest_ = req.id;
        reject(req, Reason::Blocked);
        return;
    }
    if (!req.id || req.command == Command::None || req.source == Source::None)
    {
        reject(req, Reason::Invalid);
        return;
    }
    if (req.id <= highest_)
    {
        for (auto &h : history_)
            if (h.request.id == req.id)
            {
                if (h.request.command != req.command || h.request.source != req.source)
                    reject(req, Reason::Conflict);
                else
                {
                    send(h.result);
                    if (timed()) send(status());
                }
                return;
            }
        reject(req, Reason::Stale);
        return;
    }
    highest_ = req.id;
    if (!armed_ || raw_.stop || state_ == State::Stopped || state_ == State::Fault)
    {
        auto m = status(Type::Fault);
        m.id = req.id;
        m.command = req.command;
        m.source = req.source;
        m.reason = Reason::Blocked;
        history_[req.id % history_.size()] = {req, m};
        send(m);
        return;
    }
    if (measured && active_)
    {
        reject(req, Reason::Blocked);
        return;
    }
    const auto normalDuration = req.command == Command::Close && settings_.estimatedCloseTravel
        ? settings_.estimatedCloseTravel : settings_.estimatedTravel;
    const auto fastDuration = req.command == Command::Close ? settings_.syncCloseTravel : settings_.syncOpenTravel;
    const auto duration = req.source == Source::InitialSyncFast && fastDuration && fastDuration < normalDuration
        ? fastDuration : normalDuration;
    const bool promote = active_ && active_->request.command == req.command &&
        active_->request.source == Source::InitialSync && req.source == Source::InitialSyncFast;
    if (active_ && active_->request.command == req.command && !promote)
    {
        reject(req, Reason::Blocked);
        return;
    }
    // The original movement may finish while its profile update is on the wire.
    const bool syncAtTarget = sync && ((req.command == Command::Open && state_ == State::Open) ||
        (req.command == Command::Close && state_ == State::Closed));
    if (syncAtTarget)
    {
        auto ack = status(Type::Ack);
        ack.id = req.id;
        ack.command = req.command;
        ack.source = req.source;
        history_[req.id % history_.size()] = {req, ack};
        send(ack);
        reportDemo(Type::Applied, req);
        reportDemo(Type::Estimated, req);
        return;
    }
    if (demoEnabled_ && ((req.command == Command::Open && (state_ == State::Open || state_ == State::Held)) ||
                         (req.command == Command::Close && state_ == State::Closed) ||
                         (req.command == Command::Hold && state_ == State::Held)))
    {
        reject(req, Reason::Blocked);
        return;
    }
    if (!sync) syncEnabled_ = false;
    const bool continueOpening = req.command == Command::Hold && drive_ == Drive::Open;
    const bool changeSpeed = promote && outputStarted_ && selectedDuration_ > duration &&
        now - *outputStarted_ < selectedDuration_ - duration;
    if (!promote || changeSpeed) selectedDuration_ = duration;
    drive_ = Drive::Off;
    finish(Type::Event, Reason::Cancelled);
    auto &h = history_[req.id % history_.size()];
    h.request = req;
    active_ = &h;
    driveReported_ = false;
    const bool open = req.command != Command::Close;
    const bool reached = timed() ?
        (open ? state_ == State::Open || state_ == State::Held : state_ == State::Closed) :
        qualified_ && (open ? stable_.opened : stable_.closed);
    if (req.command == Command::Hold && reached)
    {
        state_ = State::Held;
        active_ = nullptr;
    }
    else if (reached)
    {
        state_ = open ? State::Open : State::Closed;
    }
    else
    {
        drive_ = open ? Drive::Open : Drive::Close;
        state_ = open ? State::Opening : State::Closing;
        if (changeSpeed) outputStarted_.reset();
        if (!continueOpening && !promote)
        {
            started_ = now;
            outputStarted_.reset();
            ++starts_;
        }
    }
    h.result = status(Type::Ack);
    h.result.id = req.id;
    h.result.command = req.command;
    h.result.source = req.source;
    send(h.result);
    if (timed())
    {
        if (reached)
        {
            active_ = nullptr;
            if (demoEnabled_ && req.command == Command::Hold)
            {
                reportDemo(Type::Applied, req);
                reportDemo(Type::Estimated, req);
            }
        }
        send(status());
    }
    else if (active_ && reached)
        finish(Type::Done, Reason::None);
}
} // namespace elevsafe::model
