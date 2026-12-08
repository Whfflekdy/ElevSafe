#pragma once
#include "device_protocol.h"

namespace elevsafe::model
{
enum class Drive
{
    Off,
    Open,
    Close
};
struct Pins
{
    bool opened{}, closed{}, stop{}, openButton{}, closeButton{}, suppressButtons{};
};
struct Settings
{
    Millis debounce{25}, travelTimeout{5000}, heartbeatTimeout{1200};
    bool integratedDemo{};
    Millis estimatedTravel{}; // Zero selects the sensor-confirmed policy.
    bool exhibitDemo{};
    Millis estimatedCloseTravel{}; // Nonzero for the exhibit profile.
    Millis syncOpenTravel{}, syncCloseTravel{}; // Zero keeps the normal speed.
    bool measuredFollow{}, stageStart{};
};
struct Output
{
    Drive drive;
    bool led, buzzer;
};
class Controller
{
  public:
    using Emit = void (*)(void *, const Message &);
    Controller(Id boot, Settings settings, Emit emit, void *context, bool watchdogReset = false,
               Device device = Device::Virtual, bool pwmBuild = false);
    Controller(const Controller &) = delete;
    Controller &operator=(const Controller &) = delete;
    void sample(Millis now, Pins pins);
    void receive(Millis now, const Message &);
    void disconnect();
    void recover(); // Local service action. Requires one stable end point.
    bool declareInitialPosition(Drive endpoint); // Local-only declaration in the timed policy.
    void timedDriveApplied(Millis now, Drive direction, bool targetPulseApplied);
    bool localDeclarationAllowed(Millis now) const { return savedEndpoint_ == State::Unknown || now - savedAt_ > 15000; }
    bool integratedDemoEnabled() const { return demoEnabled_; }
    bool holding() const { return state_ == State::Held && armed_; }
    bool retainOpenPulse() const
    {
        return settings_.estimatedCloseTravel && demoEnabled_ && armed_ && state_ == State::Open;
    }
    Message status(Type type = Type::Status) const;
    Id reportedFirmwareVersion() const;
    Output output() const;
    Millis motionDuration() const;
    unsigned starts() const
    {
        return starts_;
    }

  private:
    struct History
    {
        Message request{}, result{};
    };
    void button(Command command);
    void send(Message m) const
    {
        emit_(context_, m);
    }
    void reject(const Message &, Reason);
    void finish(Type, Reason);
    void inhibit(State, Reason);
    Message identity(Type type, Id id) const;
    void reportDemo(Type, const Message& request);
    bool demoCapable() const;
    bool measuredFollowCapable() const;
    bool stageCapable() const { return settings_.stageStart && measuredFollowCapable(); }
    State savedEndpoint_{State::Unknown};
    Id savedSession_{}, savedInhibit_{}, startEpoch_{};
    Millis savedAt_{}, chordAt_{};
    bool stageMode_{}, awaitStart_{}, chordReleased_{}, suppressAfterStart_{};
    bool timed() const { return settings_.estimatedTravel != 0; }
    Id boot_, session_{}, highest_{}, lastInhibit_{}, buttonSequence_{};
    bool syncEnabled_{}, measuredFollowEnabled_{};
    Millis selectedDuration_{};
    bool demoEnabled_{}, buttonsReleased_{}, driveReported_{};
    Device device_;
    bool pwmBuild_, hostInhibited_{};
    Settings settings_;
    Emit emit_;
    void *context_;
    State state_{State::Unknown};
    Reason reason_{};
    Drive drive_{};
    Pins raw_{}, stable_{};
    bool sampled_{}, qualified_{}, armed_{};
    Millis stopChanged_{}, buttonsChanged_{}, changed_{}, started_{}, contact_{};
    unsigned starts_{};
    std::optional<Millis> outputStarted_, exhibitOpenSince_;
    bool exhibitHoldSent_{};
    std::array<History, 8> history_{};
    History *active_{};
};
} // namespace elevsafe::model
