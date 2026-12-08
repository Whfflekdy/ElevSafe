#pragma once
#include "model_transport.h"
#include <atomic>
#include <chrono>
#include <memory>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace elevsafe::model
{
class HardwareBridge
{
  public:
    using Ticket = std::uint64_t;
    enum class InhibitState { Idle, Pending, Confirmed, Unconfirmed };
    void requestInhibit(bool renewConfirmation = false);
    struct StageCheckpoint { Id boot{}, session{}, inhibit{}; State endpoint{State::Unknown}; };
    void resumeStage(const std::optional<StageCheckpoint>& transferred);
    bool stageStartPressed(std::uint64_t epoch, State endpoint);
    void requestStageHandoff();
    void waitForLocalStageRecovery();
    void disarmInitialSync();
    bool prepareReplayDeclaration(bool allowVirtualOpen = false);
    bool takeReplayDeclaration();
    enum class FeedbackMode { Legacy, Virtual, TimedVirtual, TimedSerial, ExhibitVirtual, ExhibitSerial };
    struct Authorization {
        std::shared_ptr<const std::atomic_bool> current;
        std::chrono::steady_clock::time_point expires{};
        bool measuredFollow{};
        bool valid() const { return !current || (current->load() && std::chrono::steady_clock::now() < expires); }
    };
    enum class Outcome { Response, Expired, Cancelled };
    struct Result { Ticket ticket; std::optional<Message> response; Outcome outcome; };
    struct Feedback {
        bool connected{}, ready{};
        std::optional<Message> status, identity;
        InhibitState inhibit{};
        Ticket activeTicket{};
        std::chrono::steady_clock::time_point observed{};
        std::deque<Result> results;
        std::deque<Command> buttons;
        // Advances on a link failure, reboot, device inhibit or result overflow.
        std::uint64_t failedGeneration{};
    };
    explicit HardwareBridge(std::unique_ptr<Transport>, bool feedback = false);
    HardwareBridge(std::unique_ptr<Transport>, FeedbackMode, bool initialSync = false, bool virtualReplay = false, bool measuredFollow = false, bool serialStage = false);
    std::optional<Ticket> submitFeedback(Command, Source, std::optional<Ticket> replace = {});
    std::optional<Ticket> submitFeedback(Command, Source, std::optional<Ticket>, Authorization);
    bool timedFeedback() const;
    bool serialMeasuredFollow() const { return measuredFollow_ && mode_ == FeedbackMode::ExhibitSerial; }
    bool incompatibleMeasuredFollow() const;
    bool mockTimedFeedback() const { return mode_ == FeedbackMode::TimedVirtual || mode_ == FeedbackMode::ExhibitVirtual; }
    bool exhibitFeedback() const { return mode_ == FeedbackMode::ExhibitSerial || mode_ == FeedbackMode::ExhibitVirtual; }
    Feedback drainFeedback();
    void discardQueued();
    ~HardwareBridge();
    HardwareBridge(const HardwareBridge &) = delete;
    bool submit(Command, Source);
    bool ready() const;
    bool waitReady(std::chrono::milliseconds timeout);
    void invalidate();

  private:
    struct Request
    {
        Command cmd;
        Source source;
        Millis at;
        Ticket ticket{};
        Authorization authorization;
    };
    void run() noexcept;
    bool compatibleFirmware(const Message&) const;
    void setReady(bool);
    void report(Ticket, std::optional<Message>);
    void reportLocked(Result);
    void requestInhibitLocked();
    std::unique_ptr<Transport> transport_;
    const FeedbackMode mode_;
    const bool feedbackEnabled_;
    const bool virtualReplay_;
    const bool measuredFollow_;
    const bool serialStage_;
    std::optional<StageCheckpoint> checkpoint_;
    std::optional<Message> stageControl_;
    Id handoffFrom_{}, nextArm_{}, armId_{};
    std::uint64_t armEpoch_{};
    State armEndpoint_{State::Unknown};
    bool pressed_{}, resumeIssued_{};
    enum class ReplayDeclaration { None, Waiting, LocalOnly, Confirmed };
    bool initialSync_;
    bool replayOpen_{};
    ReplayDeclaration replayDeclaration_{};
    Feedback feedback_;
    std::optional<Request> safetyHold_;
    std::optional<Ticket> superseded_;
    Ticket nextTicket_{}, noRetryThrough_{};

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool ready_{}, stopping_{}, reset_{};
    std::deque<Request> queue_;
    std::thread thread_;
};
} // namespace elevsafe::model
