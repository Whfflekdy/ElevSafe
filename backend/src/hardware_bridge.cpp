#include "hardware_bridge.h"
#include <chrono>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <syncstream>
#include <utility>

namespace elevsafe::model
{
namespace
{
Millis clockMs()
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
struct Pending
{
    Message request;
    Millis sent;
    bool retried{}, acked{};
    HardwareBridge::Ticket ticket{};
    bool applied{};
    HardwareBridge::Authorization authorization;
};
} // namespace
HardwareBridge::HardwareBridge(std::unique_ptr<Transport> transport, bool feedback)
    : HardwareBridge(std::move(transport), feedback ? FeedbackMode::Virtual : FeedbackMode::Legacy)
{}
HardwareBridge::HardwareBridge(std::unique_ptr<Transport> transport, FeedbackMode mode, bool initialSync, bool virtualReplay, bool measuredFollow, bool serialStage)
    : transport_(std::move(transport)), mode_(mode), feedbackEnabled_(mode != FeedbackMode::Legacy),
      virtualReplay_(virtualReplay && mode == FeedbackMode::ExhibitVirtual),
    measuredFollow_(measuredFollow && (virtualReplay_ || mode == FeedbackMode::ExhibitSerial)), serialStage_(serialStage && mode == FeedbackMode::ExhibitSerial && measuredFollow), initialSync_(initialSync && exhibitFeedback()), thread_(&HardwareBridge::run, this)
{
}
HardwareBridge::~HardwareBridge()
{
    if (feedbackEnabled_)
    {
        std::unique_lock lock(mutex_);
        requestInhibitLocked();
        if (!cv_.wait_for(lock, std::chrono::milliseconds(700), [&] {
                return feedback_.inhibit != InhibitState::Pending;
            }))
            std::osyncstream(std::cerr) << "[model] INHIBIT unconfirmed at shutdown\n";
    }
    {
        std::lock_guard lock(mutex_);
        stopping_ = true;
        ready_ = false;
        queue_.clear();
    }
    cv_.notify_all();
    thread_.join();
}
bool HardwareBridge::timedFeedback() const
{
    return mode_ == FeedbackMode::TimedVirtual || mode_ == FeedbackMode::TimedSerial || exhibitFeedback();
}
bool HardwareBridge::ready() const
{
    std::lock_guard lock(mutex_);
    return ready_;
}
bool HardwareBridge::submit(Command cmd, Source source)
{
    std::lock_guard lock(mutex_);
    if (!ready_ || stopping_ || queue_.size() >= 16 || initialSyncSource(source) || source == Source::MeasuredFollow)
        return false;
    queue_.push_back({cmd, source, clockMs()});
    cv_.notify_one();
    return true;
}
std::optional<HardwareBridge::Ticket> HardwareBridge::submitFeedback(
    Command cmd, Source source, std::optional<Ticket> replace)
{
    return submitFeedback(cmd, source, replace, {});
}
std::optional<HardwareBridge::Ticket> HardwareBridge::submitFeedback(
    Command cmd, Source source, std::optional<Ticket> replace, Authorization authorization)
{
    std::lock_guard lock(mutex_);
    const bool safety = replace && source == Source::Auto && cmd == Command::Hold;
    const bool syncReplacement = replace && initialSync_ &&
        (initialSyncSource(source) || source == Source::Remote || source == Source::Local);
    const bool measured = authorization.measuredFollow && measuredFollow_ && authorization.current &&
        source == (serialMeasuredFollow() ? Source::MeasuredFollow : Source::Auto) &&
        !replace && (cmd == Command::Open || cmd == Command::Close) &&
        (!serialMeasuredFollow() || (feedback_.identity && compatibleFirmware(*feedback_.identity)));
    if (((authorization.measuredFollow || source == Source::MeasuredFollow) && !measured) || !feedbackEnabled_ || !ready_ || stopping_ || reset_ || !authorization.valid() ||
        (timedFeedback() && source == Source::Remote && !authorization.current) ||
        (mode_ == FeedbackMode::TimedSerial && source == Source::Auto) ||
        (exhibitFeedback() && source == Source::Auto && cmd == Command::Open && !measured) ||
        (initialSyncSource(source) && (!initialSync_ || (cmd != Command::Open && cmd != Command::Close))) ||
        (!safety && queue_.size() >= 16) ||
        (replace && (safetyHold_ || (!safety && !syncReplacement))))
        return {};
    Request request{cmd, source, clockMs(), ++nextTicket_, std::move(authorization)};
    if (replace)
    {
        superseded_ = replace;
        std::erase_if(queue_, [&](const Request& queued) { return queued.ticket == *replace; });
        if (safety) safetyHold_ = request;
        else queue_.push_back(request);
        reportLocked({*replace, {}, Outcome::Cancelled});
    }
    else queue_.push_back(request);
    cv_.notify_one();
    return request.ticket;
}
HardwareBridge::Feedback HardwareBridge::drainFeedback()
{
    std::lock_guard lock(mutex_);
    Feedback result;
    result.connected = feedback_.connected;
    result.ready = ready_;
    result.status = feedback_.status;
    result.identity = feedback_.identity;
    result.inhibit = feedback_.inhibit;
    result.activeTicket = feedback_.activeTicket;
    result.observed = feedback_.observed;
    result.failedGeneration = feedback_.failedGeneration;
    result.results.swap(feedback_.results);
    result.buttons.swap(feedback_.buttons);
    return result;
}
void HardwareBridge::disarmInitialSync()
{
    std::lock_guard lock(mutex_);
    initialSync_ = false;
}
bool HardwareBridge::prepareReplayDeclaration(bool allowVirtualOpen)
{
    std::lock_guard lock(mutex_);
    replayOpen_ = allowVirtualOpen && (virtualReplay_ || serialStage_) && feedback_.status &&
        (feedback_.status->state == State::Open || feedback_.status->state == State::Held);
    if (!exhibitFeedback() || !ready_ || !feedback_.status ||
        (!replayOpen_ && feedback_.status->state != State::Closed) || feedback_.status->active)
        return false;
    initialSync_ = false;
    requestInhibitLocked();
    if (feedback_.inhibit != InhibitState::Pending) return false;
    replayDeclaration_ = ReplayDeclaration::Waiting;
    return true;
}

bool HardwareBridge::takeReplayDeclaration()
{
    std::lock_guard lock(mutex_);
    if (replayDeclaration_ == ReplayDeclaration::None) return false;
    const bool confirmed = replayDeclaration_ == ReplayDeclaration::Confirmed && ready_ &&
        feedback_.status && (feedback_.status->state == (replayOpen_ ? State::Open : State::Closed) ||
        (serialStage_ && feedback_.status->state == State::Closed)) && !feedback_.status->active;
    replayDeclaration_ = ReplayDeclaration::None;
    if (!confirmed) initialSync_ = false;
    return confirmed;
}

void HardwareBridge::resumeStage(const std::optional<StageCheckpoint>& transferred)
{
    std::lock_guard lock(mutex_);
    if (!serialStage_ || stopping_ || resumeIssued_ || !feedback_.identity || ready_ ||
        !compatibleFirmware(*feedback_.identity)) return;
    const auto& identity = *feedback_.identity;
    const auto& proof = checkpoint_ ? checkpoint_ : transferred;
    if (!proof || proof->boot != identity.boot || (identity.flags & Recovered) ||
        (feedback_.inhibit != InhibitState::Confirmed && feedback_.inhibit != InhibitState::Idle)) return;
    Message resume{Type::StageResume, identity.boot, identity.session, proof->inhibit};
    resume.active = proof->session;
    resume.state = proof->endpoint;
    stageControl_ = resume;
    resumeIssued_ = true;
}

bool HardwareBridge::stageStartPressed(std::uint64_t epoch, State endpoint)
{
    std::lock_guard lock(mutex_);
    if (!serialStage_ || !ready_ || !epoch || !feedback_.identity || !feedback_.status ||
        feedback_.status->active || feedback_.status->state != endpoint ||
        feedback_.inhibit != InhibitState::Idle) return false;
    if (!armEpoch_)
    {
        if (++nextArm_ == 0) throw std::runtime_error("Stage request sequence exhausted");
        armId_ = nextArm_;
        armEpoch_ = epoch;
        armEndpoint_ = endpoint;
        stageControl_ = Message{Type::StageArm, feedback_.identity->boot, feedback_.identity->session, armId_};
        stageControl_->state = endpoint;
    }
    return armEpoch_ == epoch && armEndpoint_ == endpoint && pressed_;
}

void HardwareBridge::waitForLocalStageRecovery()
{
    std::lock_guard lock(mutex_);
    if (serialStage_ && (feedback_.inhibit == InhibitState::Pending || feedback_.inhibit == InhibitState::Confirmed))
    {
        replayDeclaration_ = ReplayDeclaration::LocalOnly;
        replayOpen_ = false;
        checkpoint_.reset();
    }
}

void HardwareBridge::requestStageHandoff()
{
    std::lock_guard lock(mutex_);
    const Id prior = serialStage_ && feedback_.inhibit == InhibitState::Confirmed && checkpoint_ ?
        checkpoint_->inhibit : 0;
    if (feedback_.inhibit == InhibitState::Confirmed) feedback_.inhibit = InhibitState::Idle;
    requestInhibitLocked();
    handoffFrom_ = prior;
}

void HardwareBridge::requestInhibit(bool renewConfirmation)
{
    std::lock_guard lock(mutex_);
    if (renewConfirmation && feedback_.inhibit == InhibitState::Confirmed)
        feedback_.inhibit = InhibitState::Idle;
    requestInhibitLocked();
}

void HardwareBridge::requestInhibitLocked()
{
    if (!feedbackEnabled_ || feedback_.inhibit != InhibitState::Idle) return;
    checkpoint_.reset();
    handoffFrom_ = armId_ = 0;
    armEpoch_ = 0;
    pressed_ = resumeIssued_ = false;
    stageControl_.reset();
    if (replayDeclaration_ != ReplayDeclaration::None)
    {
        initialSync_ = false;
        replayDeclaration_ = ReplayDeclaration::None;
    }
    if (ready_ && exhibitFeedback())
        std::osyncstream(std::cerr) << "[exhibit-launcher] motion_ready=0\n";
    ready_ = false;
    queue_.clear();
    safetyHold_.reset();
    ++feedback_.failedGeneration;
    feedback_.inhibit = feedback_.identity && (feedback_.identity->flags & CanInhibit) ?
        InhibitState::Pending : InhibitState::Unconfirmed;
    std::osyncstream(std::cerr) << "[model] INHIBIT "
        << (feedback_.inhibit == InhibitState::Pending ? "pending" : "unconfirmed: no capability") << '\n';
    cv_.notify_all();
}

void HardwareBridge::reportLocked(Result result)
{
    if (feedback_.results.size() < 32)
        feedback_.results.push_back(std::move(result));
    else if (feedback_.inhibit == InhibitState::Idle && !reset_)
    {
        std::osyncstream(std::cerr) << "[model] feedback result queue overflow\n";
        requestInhibitLocked();
    }
}
void HardwareBridge::report(Ticket ticket, std::optional<Message> message)
{
    if (!ticket) return;
    std::lock_guard lock(mutex_);
    reportLocked({ticket, message, message ? Outcome::Response : Outcome::Expired});
}
void HardwareBridge::discardQueued()
{
    std::lock_guard lock(mutex_);
    noRetryThrough_ = nextTicket_;
    feedback_.buttons.clear();
    auto dropped = std::move(queue_);
    queue_.clear();
    auto safety = std::exchange(safetyHold_, {});
    for (const auto& request : dropped)
        reportLocked({request.ticket, {}, Outcome::Cancelled});
    if (safety) reportLocked({safety->ticket, {}, Outcome::Cancelled});
}
bool HardwareBridge::waitReady(std::chrono::milliseconds timeout)
{
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, timeout, [&] { return ready_ || stopping_; }) && ready_;
}
void HardwareBridge::invalidate()
{
    std::lock_guard lock(mutex_);
    ready_ = false;
    queue_.clear();
    safetyHold_.reset();
    reset_ = true;
    cv_.notify_all();
}
bool HardwareBridge::compatibleFirmware(const Message& identity) const
{
    const bool stageFirmware = identity.firmware == stageFirmwareVersion && (identity.flags & CanStageStart);
    if (serialStage_ && !stageFirmware) return false;
    const bool followFirmware = mode_ == FeedbackMode::ExhibitSerial &&
        identity.device == Device::Esp32Wroom32E && (stageFirmware || identity.firmware == measuredFollowFirmwareVersion) &&
        (identity.flags & CanMeasuredFollow);
    if (serialMeasuredFollow()) return followFirmware;
    return followFirmware || identity.firmware == (exhibitFeedback() ? exhibitFirmwareVersion : firmwareVersion);
}

bool HardwareBridge::incompatibleMeasuredFollow() const
{
    std::lock_guard lock(mutex_);
    return serialMeasuredFollow() && feedback_.identity && !compatibleFirmware(*feedback_.identity);
}

void HardwareBridge::setReady(bool value)
{
    std::lock_guard lock(mutex_);
    if (feedbackEnabled_ && !value && ready_)
        ++feedback_.failedGeneration;
    const auto demoFlags = CanInhibit | TimedEstimate | IntegratedDemo | Recovered | MotionReady | OutputAllowed;
    const auto demoReady = feedback_.identity && feedback_.status &&
        compatibleFirmware(*feedback_.identity) &&
        feedback_.status->firmware == feedback_.identity->firmware &&
        feedback_.identity->device == (mockTimedFeedback() ? Device::Virtual : Device::Esp32Wroom32E) &&
        feedback_.status->device == feedback_.identity->device &&
        bool(feedback_.identity->flags & ExhibitDemo) == exhibitFeedback() &&
        bool(feedback_.status->flags & ExhibitDemo) == exhibitFeedback() &&
        (mockTimedFeedback() || (feedback_.identity->flags & PwmBuild)) &&
        (feedback_.identity->flags & (demoFlags | InhibitLatched)) == demoFlags &&
        (feedback_.status->flags & (demoFlags | InhibitLatched)) == demoFlags;
    const bool wasReady = ready_;
    ready_ = value && !stopping_ && !reset_ && feedback_.inhibit == InhibitState::Idle &&
        (!feedbackEnabled_ || (timedFeedback() ? demoReady :
         (feedback_.identity && feedback_.identity->device == Device::Virtual &&
          !(feedback_.identity->flags & TimedEstimate) && (feedback_.identity->flags & CanInhibit) &&
          (ready_ || (feedback_.identity->flags & MotionReady)))));
    if (!ready_) safetyHold_.reset();
    if (exhibitFeedback() && ready_ != wasReady)
        std::osyncstream(std::cerr) << "[exhibit-launcher] motion_ready=" << ready_ << '\n';
    if (ready_ && !wasReady && replayDeclaration_ == ReplayDeclaration::Confirmed)
        std::osyncstream(std::cerr) << "[initial-sync] ready for next replay\n";
    cv_.notify_all();
    if (!ready_ && !queue_.empty())
    {
        std::osyncstream(std::cerr) << "[model] discarded queued requests=" << queue_.size() << '\n';
        queue_.clear();
    }
}
void HardwareBridge::run() noexcept
{
    try
    {
        std::random_device random;
        Id session = (static_cast<Id>(random()) | 1u);
        for (;;)
        {
            {
                std::lock_guard lock(mutex_);
                if (stopping_)
                    break;
            }
            try
            {
                if (++session == 0)
                    ++session;
                Id boot = 0, sequence = 0, lastButton = 0;
                std::map<Id, Pending> pending;
                Decoder decoder;
                std::optional<Message> lastStatus;
                Id inhibitId{};
                Millis inhibitSent{};
                bool inhibitRetried{};
                auto lastRx = clockMs(), lastPing = lastRx;
                auto send = [&](const Message &m, const Authorization& authorization = {}) {
                    {
                        std::lock_guard lock(mutex_);
                        if (stopping_ || reset_)
                            throw std::runtime_error("device session cancelled");
                        if (m.type == Type::StageArm && (!ready_ || m.id != armId_ || feedback_.inhibit != InhibitState::Idle)) return false;
                        if (m.type == Type::StageResume && (!resumeIssued_ || ready_ ||
                            (feedback_.inhibit != InhibitState::Idle && feedback_.inhibit != InhibitState::Confirmed))) return false;
                        if (m.type == Type::Command &&
                            (feedback_.inhibit != InhibitState::Idle || (timedFeedback() && !ready_) || !authorization.valid()))
                            return false;
                        if (m.source == Source::MeasuredFollow && (!serialMeasuredFollow() ||
                            !authorization.measuredFollow || !authorization.current || !feedback_.identity ||
                            !compatibleFirmware(*feedback_.identity) || feedback_.identity->boot != m.boot ||
                            feedback_.identity->session != m.session)) return false;
                    }
                    // A write already handed to the transport may finish during cancellation.
                    transport_->write(encode(m).view(), clockMs());
                    return true;
                };
                transport_->open(lastRx);
                for (;;)
                {
                    const auto now = clockMs();
                    {
                        std::unique_lock lock(mutex_);
                        if (stopping_)
                            break;
                        if (reset_)
                        {
                            reset_ = false;
                            throw std::runtime_error("radar session ended");
                        }
                    }
                    std::array<char, 512> buffer;
                    auto n = transport_->read(buffer, now);
                    decoder.feed({buffer.data(), n}, [&](auto decoded) {
                        if (!decoded)
                        {
                            std::osyncstream(std::cerr) << "[model] invalid device record\n";
                            return;
                        }
                        auto m = *decoded;
                        if (m.type == Type::Hello && m.boot && !m.session)
                        {
                            if (boot && boot != m.boot)
                                throw std::runtime_error("MCU reboot");
                            {
                                std::lock_guard lock(mutex_);
                                if (handoffFrom_) return; // The next Backend owns the new handshake.
                            }
                            boot = m.boot;
                            send({Type::Hello, boot, session});
                            send({Type::Identify, boot, session});
                            return;
                        }
                        if (!boot || m.boot != boot || m.session != session)
                            return;
                        if (m.type == Type::Identity || m.type == Type::Inhibited)
                        {
                            std::lock_guard lock(mutex_);
                            if (m.device == Device::Unknown || !m.firmware || !(m.flags & CanInhibit)) return;
                            if (m.type == Type::Identity && m.id == 0)
                            {
                                if (!feedback_.identity || feedback_.identity->flags != m.flags)
                                    std::osyncstream(std::cerr) << "[model] IDENTITY v=2 device="
                                        << unsigned(m.device) << " fw=" << m.firmware << " flags=" << m.flags << '\n';
                                const Id recovery = CanInhibit | IntegratedDemo | TimedEstimate | Recovered;
                                if (timedFeedback() && feedback_.inhibit == InhibitState::Confirmed &&
                                    feedback_.identity && m.device == feedback_.identity->device &&
                                    compatibleFirmware(m) &&
                                    (m.flags & (recovery | InhibitLatched | MotionReady | OutputAllowed)) == recovery)
                                {
                                    feedback_.inhibit = InhibitState::Idle;
                                    if (replayDeclaration_ == ReplayDeclaration::Waiting || replayDeclaration_ == ReplayDeclaration::LocalOnly)
                                    {
                                        replayDeclaration_ = ReplayDeclaration::Confirmed;
                                        initialSync_ = true;
                                        std::osyncstream(std::cerr) << (serialStage_ && resumeIssued_ ?
                                            "[initial-sync] endpoint recovered for next replay\n" : "[initial-sync] CLOSED declared for next replay\n");
                                    }
                                    inhibitId = 0;
                                    inhibitRetried = false;
                                }
                                feedback_.identity = m;
                            }
                            else if (m.type == Type::Inhibited && inhibitId && m.id == inhibitId && !m.active &&
                                feedback_.identity && m.device == feedback_.identity->device &&
                                m.firmware == feedback_.identity->firmware &&
                                (m.flags & InhibitLatched) && !(m.flags & (OutputAllowed | MotionReady)) &&
                                feedback_.inhibit == InhibitState::Pending)
                            {
                                feedback_.identity = m;
                                feedback_.inhibit = InhibitState::Confirmed;
                                if (serialStage_ && replayDeclaration_ == ReplayDeclaration::Waiting)
                                    checkpoint_ = StageCheckpoint{m.boot, m.session, m.id, replayOpen_ ? State::Open : State::Closed};
                                if (handoffFrom_ && m.state == (replayOpen_ ? State::Open : State::Closed))
                                    std::osyncstream(std::cerr) << "[preplay] handoff " << m.boot << ' ' << m.session << ' ' << m.id << '\n';
                                if (!stopping_ && virtualReplay_ && replayDeclaration_ == ReplayDeclaration::Waiting)
                                {
                                    if (replayOpen_) transport_->redeclareVirtualOpen();
                                    else transport_->redeclareVirtualClosed();
                                }
                                std::osyncstream(std::cerr) << "[model] INHIBIT confirmed id=" << m.id << '\n';
                                inhibitId = 0;
                                inhibitRetried = false;
                                cv_.notify_all();
                            }
                            return;
                        }
                        if (m.type == Type::StageStart)
                        {
                            std::lock_guard lock(mutex_);
                            if (serialStage_ && ready_ && armId_ && m.id == armId_ && m.state == armEndpoint_ &&
                                feedback_.inhibit == InhibitState::Idle) pressed_ = true;
                            return;
                        }
                        if (!timedFeedback() && (m.flags & TimedEstimate))
                        {
                            lastRx = now;
                            setReady(false); // Keep the link alive without admitting estimates to feedback.
                            return;
                        }
                        if (timedFeedback() && m.type == Type::Button)
                        {
                            std::lock_guard lock(mutex_);
                            if (ready_ && !m.stopped && !m.fault && m.source == Source::Local && m.id > lastButton &&
                                (exhibitFeedback() || m.command == Command::Open || m.command == Command::Close))
                            {
                                lastButton = m.id;
                                if (feedback_.buttons.size() == 16) requestInhibitLocked();
                                else feedback_.buttons.push_back(m.command);
                            }
                            return;
                        }
                        if (timedFeedback() && m.type == Type::Status && !(m.flags & TimedEstimate)) return;
                        if (m.type != Type::Status && m.type != Type::Event && m.type != Type::Fault &&
                            m.type != Type::Ack && m.type != Type::Done &&
                            !(timedFeedback() && (m.type == Type::Applied || m.type == Type::Estimated)))
                            return;
                        Ticket resultTicket{};
                        if (m.id)
                        {
                            if (m.type == Type::Status)
                                return;
                            auto it = pending.find(m.id);
                            if (it == pending.end() || it->second.request.command != m.command ||
                                it->second.request.source != m.source)
                                return;
                            if (timedFeedback() && m.type == Type::Done) return;
                            if (m.type == Type::Done &&
                                (m.active != 0 || m.fault || m.stopped || m.reason != Reason::None ||
                                 (m.command == Command::Open ?
                                    m.state != State::Open || !m.opened || m.closed :
                                    m.command != Command::Close || m.state != State::Closed || !m.closed || m.opened)))
                                return;
                            if (m.type == Type::Ack && (m.fault || m.stopped || m.reason != Reason::None))
                                return;
                            if (m.type == Type::Ack && it->second.acked)
                                return;
                            if (it->second.ticket && m.type == Type::Ack && !timedFeedback())
                            {
                                const bool opening = m.state == State::Opening && m.active == m.id;
                                const bool closing = m.state == State::Closing && m.active == m.id;
                                const bool open = m.state == State::Open && m.opened && !m.closed && m.active == m.id;
                                const bool closed = m.state == State::Closed && m.closed && !m.opened && m.active == m.id;
                                const bool held = m.state == State::Held && m.opened && !m.closed && m.active == 0;
                                if ((m.opened && m.closed) ||
                                    !(m.command == Command::Open ? opening || open :
                                      m.command == Command::Close ? closing || closed : opening || held))
                                    return;
                            }
                            resultTicket = it->second.ticket;
                            if (timedFeedback() && m.type == Type::Applied)
                            {
                                const auto expected = m.command == Command::Close ? State::Closing : State::Opening;
                                const bool held = m.command == Command::Hold && m.state == State::Held && !m.active;
                                const bool syncedEndpoint = initialSyncSource(m.source) && !m.active &&
                                    m.state == (m.command == Command::Close ? State::Closed : State::Open);
                                if (!it->second.acked || it->second.applied || m.fault || m.stopped ||
                                    ((m.state != expected || m.active != m.id) && !held && !syncedEndpoint)) return;
                                it->second.applied = true;
                            }
                            else if (timedFeedback() && m.type == Type::Estimated)
                            {
                                const auto expected = m.command == Command::Close ? State::Closed :
                                    m.command == Command::Hold ? State::Held : State::Open;
                                if (!it->second.applied || m.active || m.fault || m.stopped || m.state != expected) return;
                                pending.erase(it);
                            }
                            else if (m.type == Type::Ack && (timedFeedback() || m.command != Command::Hold))
                                it->second.acked = true;
                            else if (m.type != Type::Status)
                                pending.erase(it);
                        }
                        else if (m.type == Type::Ack || m.type == Type::Done)
                            return;
                        lastRx = now;
                        if (feedbackEnabled_)
                        {
                            std::lock_guard lock(mutex_);
                            if (feedback_.inhibit != InhibitState::Idle && m.id) return;
                            if (resultTicket && superseded_ == resultTicket) return;
                            if (m.type == Type::Status || (!timedFeedback() && (m.type == Type::Ack ||
                                m.type == Type::Done)) || m.fault || m.stopped)
                            {
                                feedback_.connected = true;
                                feedback_.status = m;
                                const auto motion = pending.find(m.active);
                                feedback_.activeTicket = motion == pending.end() ? 0 : motion->second.ticket;
                                if (m.type == Type::Status)
                                    feedback_.observed = std::chrono::steady_clock::now();
                            }
                            if (resultTicket) reportLocked({resultTicket, m, Outcome::Response});
                        }
                        if (m.fault || m.stopped)
                        {
                            setReady(false);
                            pending.clear();
                        }
                        else if (m.type == Type::Status)
                            setReady(m.state != State::Unknown);
                        if (m.type == Type::Status)
                        {
                            const auto previous = lastStatus;
                            lastStatus = m;
                            if (previous && previous->state == m.state &&
                                previous->opened == m.opened && previous->closed == m.closed &&
                                previous->active == m.active && previous->stopped == m.stopped &&
                                previous->fault == m.fault && previous->reason == m.reason)
                                return;
                        }
                        std::osyncstream(std::cerr)
                            << "[model] " << name(m.type) << " boot=" << boot << " session=" << session
                            << " id=" << m.id << " cmd=" << name(m.command) << " source=" << static_cast<unsigned>(m.source) << " state=" << name(m.state)
                            << " active=" << m.active << " position_permille=" << transport_->positionPermille()
                            << " limits=" << m.opened << ',' << m.closed << " stop=" << m.stopped
                            << " fault=" << m.fault << " reason=" << name(m.reason) << '\n';
                    });
                    if (timedFeedback())
                    {
                        bool stale;
                        {
                            std::lock_guard lock(mutex_);
                            stale = ready_ && std::chrono::steady_clock::now() - feedback_.observed >
                                std::chrono::milliseconds(750);
                        }
                        if (stale) requestInhibit();
                    }
                    if (now - lastRx > 1500)
                        throw std::runtime_error("handshake/status timeout");
                    if (boot && now - lastPing >= 200)
                    {
                        send({Type::Ping, boot, session});
                        if (feedbackEnabled_) send({Type::Identify, boot, session});
                        bool enableDemo = false, armSync = false;
                        if (timedFeedback())
                        {
                            std::lock_guard lock(mutex_);
                            const auto& identity = feedback_.identity;
                            const Id requirements = CanInhibit | TimedEstimate | IntegratedDemo | Recovered;
                            enableDemo = !ready_ && identity && compatibleFirmware(*identity) &&
                                identity->device == (mockTimedFeedback() ? Device::Virtual : Device::Esp32Wroom32E) &&
                                (mockTimedFeedback() || (identity->flags & PwmBuild)) &&
                                bool(identity->flags & ExhibitDemo) == exhibitFeedback() &&
                                (identity->flags & (requirements | InhibitLatched)) == requirements &&
                                feedback_.inhibit == InhibitState::Idle;
                            armSync = initialSync_;
                        }
                        if (enableDemo)
                        {
                            Message enable{Type::EnableDemo, boot, session};
                            if (armSync) enable.flags = ArmInitialSync;
                            if (serialMeasuredFollow()) enable.flags |= ArmMeasuredFollow;
                            if (serialStage_) enable.flags |= ArmStageStart;
                            send(enable);
                        }
                        lastPing = now;
                    }
                    std::optional<Request> urgent;
                    {
                        std::lock_guard lock(mutex_);
                        if (superseded_)
                        {
                            std::erase_if(pending, [&](const auto& item) {
                                return item.second.ticket == *superseded_;
                            });
                            superseded_.reset();
                        }
                        urgent = std::exchange(safetyHold_, {});
                    }
                    InhibitState protection;
                    std::optional<Message> stageControl;
                    Id handoff;
                    {
                        std::lock_guard lock(mutex_);
                        protection = feedback_.inhibit;
                        stageControl = std::exchange(stageControl_, {});
                        handoff = handoffFrom_;
                    }
                    if (stageControl && stageControl->boot == boot && stageControl->session == session &&
                        (protection == InhibitState::Idle ||
                         (stageControl->type == Type::StageResume && protection == InhibitState::Confirmed)))
                        send(*stageControl);
                    if (protection != InhibitState::Idle)
                    {
                        pending.clear();
                        if (protection == InhibitState::Pending)
                        {
                            if (!inhibitId)
                            {
                                if (++sequence == 0) throw std::runtime_error("INHIBIT request sequence exhausted");
                                inhibitId = sequence;
                                inhibitSent = now;
                                Message cut{handoff ? Type::StageHandoff : Type::Inhibit, boot, session, inhibitId};
                                cut.active = handoff;
                                send(cut);
                            }
                            else if (now - inhibitSent >= 600)
                                throw std::runtime_error("INHIBIT response timeout");
                            else if (!inhibitRetried && now - inhibitSent >= 250)
                            {
                                inhibitRetried = true;
                                Message cut{handoff ? Type::StageHandoff : Type::Inhibit, boot, session, inhibitId};
                                cut.active = handoff;
                                send(cut);
                            }
                        }
                        if (protection == InhibitState::Unconfirmed)
                            throw std::runtime_error("INHIBIT unconfirmed");
                        std::unique_lock lock(mutex_);
                        cv_.wait_for(lock, std::chrono::milliseconds(10), [&] { return stopping_; });
                        continue;
                    }
                    bool awaitingAck = false;
                    for (auto &[id, p] : pending)
                    {
                        auto elapsed = now - p.sent;
                        // After ACK the per-send deadline is no longer the motion deadline.
                        if (p.request.source == Source::MeasuredFollow &&
                            (!p.authorization.current->load() || (!p.acked && !p.authorization.valid())))
                        {
                            std::osyncstream(std::cerr) << "[model] measured command authority revoked in flight"
                                << " reason=" << (p.authorization.current->load() ? "send-deadline" : "permit-revoked")
                                << " ticket=" << p.ticket << " id=" << id << " boot=" << p.request.boot
                                << " session=" << p.request.session << " ack=" << p.acked << " applied=" << p.applied << '\n';
                            requestInhibit();
                            break;
                        }
                        if (elapsed > 6500 || (!p.acked && elapsed > 600))
                        {
                            if (!feedbackEnabled_)
                                throw std::runtime_error(!p.acked ? "device ACK timeout" : "device DONE timeout");
                            const char* timeout = !p.acked ? "device ACK timeout" :
                                !timedFeedback() ? "device DONE timeout" :
                                !p.applied ? "device output-application timeout" : "device timed estimate timeout";
                            std::osyncstream(std::cerr) << "[model] " << timeout << '\n';
                            requestInhibit();
                            break;
                        }
                        if (!timedFeedback() && !p.acked && elapsed > 250 && !p.retried)
                        {
                            bool cancelled = false;
                            {
                                std::lock_guard lock(mutex_);
                                cancelled = p.ticket && (p.ticket <= noRetryThrough_ ||
                                    (superseded_ && *superseded_ == p.ticket));
                            }
                            if (!cancelled)
                            {
                                if (send(p.request, p.authorization)) p.retried = true;
                            }
                        }
                        awaitingAck |= !p.acked;
                    }
                    auto req = urgent;
                    {
                        std::lock_guard lock(mutex_);
                        if (!req && !awaitingAck && ready_ && !queue_.empty() && pending.size() < 16)
                        {
                            req = queue_.front();
                            queue_.pop_front();
                        }
                    }
                    if (req)
                    {
                        if (clockMs() - req->at > 500 || !req->authorization.valid())
                        {
                            std::osyncstream(std::cerr) << "[model] expired queued " << name(req->cmd) << '\n';
                            report(req->ticket, {});
                            if (urgent) requestInhibit();
                        }
                        else
                        {
                            if (++sequence == 0)
                                throw std::runtime_error("request sequence exhausted");
                            Message m{Type::Command, boot, session, sequence, req->cmd, req->source};
                            pending.emplace(sequence, Pending{m, clockMs(), false, false, req->ticket, false, req->authorization});
                            if (!send(m, req->authorization))
                            {
                                pending.erase(sequence);
                                report(req->ticket, {});
                                continue;
                            }
                            std::osyncstream(std::cerr)
                                << "[model] SUBMIT session=" << session << " id=" << sequence
                                << " cmd=" << name(m.command) << " source=" << static_cast<unsigned>(m.source) << '\n';
                        }
                    }
                    std::unique_lock lock(mutex_);
                    cv_.wait_for(lock, std::chrono::milliseconds(10), [&] { return stopping_ || reset_; });
                }
            }
            catch (const std::exception &e)
            {
                std::osyncstream(std::cerr) << "[model] disconnected: " << e.what() << '\n';
            }
            setReady(false);
            {
                std::lock_guard lock(mutex_);
                if (feedback_.connected) ++feedback_.failedGeneration;
                if (feedback_.inhibit == InhibitState::Pending ||
                    (feedback_.inhibit == InhibitState::Confirmed && !stopping_))
                {
                    feedback_.inhibit = InhibitState::Unconfirmed;
                    std::osyncstream(std::cerr) << "[model] INHIBIT unconfirmed: transport ended\n";
                    cv_.notify_all();
                }
                if (replayDeclaration_ != ReplayDeclaration::None)
                {
                    initialSync_ = false;
                    replayDeclaration_ = ReplayDeclaration::None;
                }
                stageControl_.reset();
                checkpoint_.reset();
                armEpoch_ = armId_ = handoffFrom_ = 0;
                pressed_ = resumeIssued_ = false;
                feedback_.identity.reset();
                feedback_.connected = false;
                feedback_.status.reset();
                feedback_.buttons.clear();
                feedback_.activeTicket = 0;
                feedback_.observed = {};
                superseded_.reset();
            }
            transport_->close();
            std::unique_lock lock(mutex_);
            if (feedback_.inhibit == InhibitState::Unconfirmed ||
                cv_.wait_for(lock, std::chrono::milliseconds(300), [&] { return stopping_; }))
                break;
        }
    }
    catch (const std::exception &e)
    {
        setReady(false);
        transport_->close();
        std::osyncstream(std::cerr) << "[model] worker stopped: " << e.what() << '\n';
    }
}
} // namespace elevsafe::model
