#pragma once

#include "door_controller.h"

namespace elevsafe::model::esp32
{
using PulseWriter = bool (*)(unsigned widthUs);

struct ServoProfile
{
    unsigned openUs{1700}, closeUs{1300};
    Millis rampMs{}; // Zero preserves the limit-mode pulse behavior.
    Millis closeRampMs{}; // Nonzero selects monotonic interpolation for the exhibit.
};

inline bool stopPressed(bool pinLow, bool normallyOpen)
{
    return pinLow == normallyOpen;
}

class InitialGesture
{
public:
    Drive poll(Millis now, Id session, bool stop, bool recover, bool open, bool close)
    {
        if (session_ != session)
        {
            session_ = session;
            ready_ = false;
            started_.reset();
        }
        if (!session || stop)
        {
            ready_ = false;
            started_.reset();
            return Drive::Off;
        }
        if (!recover && !open && !close)
        {
            ready_ = true;
            started_.reset();
        }
        if (!recover && started_)
        {
            ready_ = false;
            started_.reset();
        }
        if (!ready_ || !recover) return Drive::Off;
        const Drive selected = open == close ? Drive::Off : open ? Drive::Open : Drive::Close;
        if (started_ && selected != choice_)
        {
            ready_ = false;
            started_.reset();
            return Drive::Off;
        }
        if (selected == Drive::Off)
        {
            if (open && close) ready_ = false;
            return Drive::Off;
        }
        if (!started_)
        {
            started_ = now;
            choice_ = selected;
        }
        if (now - *started_ < 1000) return Drive::Off;
        ready_ = false;
        started_.reset();
        return selected;
    }

private:
    Id session_{};
    bool ready_{};
    std::optional<Millis> started_;
    Drive choice_{};
};

class Servo
{
public:
    explicit Servo(PulseWriter write, ServoProfile profile = {}) : write_(write), profile_(profile) {}

    void reference(Drive endpoint) { width_ = target(endpoint); }
    Drive applied() const { return applied_; }
    bool targetSettled(Millis now) const { return atTarget() && now - updatedAt_ >= 40; }

    bool stop(Millis now)
    {
        if (!write_(0)) return false;
        if (applied_ != Drive::Off)
        {
            last_ = applied_;
            offAt_ = now;
        }
        applied_ = Drive::Off;
        return true;
    }

    bool service(Millis now, Drive desired, Millis travel = 0)
    {
        if (applied_ == desired)
        {
            if (applied_ == Drive::Off || !profile_.rampMs || atTarget()) return true;
            const unsigned goal = target(applied_);
            if (profile_.closeRampMs)
            {
                const auto duration = travel ? travel : applied_ == Drive::Open ? profile_.rampMs : profile_.closeRampMs;
                if (duration != duration_)
                {
                    duration_ = duration;
                    rampStarted_ = now;
                    startWidth_ = width_;
                }
                const auto elapsed = now - rampStarted_;
                if (elapsed >= duration) return apply(now, goal);
                if (now - updatedAt_ < 20) return true;
                const auto span = startWidth_ < goal ? goal - startWidth_ : startWidth_ - goal;
                // Keep the final target for the terminal update, even for a one-count reversal.
                const auto offset = static_cast<unsigned>(span * elapsed / duration);
                return apply(now, startWidth_ <= goal ? startWidth_ + offset : startWidth_ - offset);
            }
            if (now - updatedAt_ < 20) return true;
            const unsigned gap = width_ < goal ? goal - width_ : width_ - goal;
            const unsigned span = profile_.openUs > profile_.closeUs ? profile_.openUs - profile_.closeUs :
                profile_.closeUs - profile_.openUs;
            const unsigned steps = static_cast<unsigned>(profile_.rampMs / 20);
            const unsigned step = steps ? (span + steps - 1) / steps : span;
            return apply(now, gap <= step ? goal : width_ < goal ? width_ + step : width_ - step);
        }
        // Leaving the stable OPEN endpoint is a new closing motion, not a mid-travel reversal.
        const bool closeFromOpen = profile_.closeRampMs && applied_ == Drive::Open &&
            desired == Drive::Close && targetSettled(now);
        if (applied_ != Drive::Off && !closeFromOpen && !stop(now)) return false;
        if (desired == Drive::Off) return true;
        if (!closeFromOpen && last_ != Drive::Off && last_ != desired && now - offAt_ < 100) return true;
        if (!apply(now, profile_.rampMs && width_ ? width_ : target(desired))) return false;
        applied_ = desired;
        rampStarted_ = now;
        startWidth_ = width_;
        duration_ = travel ? travel : desired == Drive::Open ? profile_.rampMs : profile_.closeRampMs;
        return true;
    }

private:
    bool atTarget() const { return applied_ != Drive::Off && width_ == target(applied_); }
    unsigned target(Drive drive) const { return drive == Drive::Open ? profile_.openUs : profile_.closeUs; }
    bool apply(Millis now, unsigned width)
    {
        if (!write_(width)) return false;
        width_ = width;
        updatedAt_ = now;
        return true;
    }

    PulseWriter write_;
    ServoProfile profile_;
    Millis updatedAt_{}, rampStarted_{}, duration_{};
    unsigned width_{}, startWidth_{};
    Drive applied_{Drive::Off};
    Drive last_{Drive::Off};
    Millis offAt_{};
};

template<class Enqueue>
bool sendWithGate(Millis now, Servo& servo, const Message& message, Enqueue enqueue)
{
    if (message.type == Type::Inhibited && !servo.stop(now)) return false;
    enqueue(message);
    return true;
}

template<class Enqueue>
void receiveBench(Controller& controller, Millis now, const Message& message, Enqueue enqueue)
{
    if (message.type != Type::Command || message.source != Source::Remote || controller.integratedDemoEnabled())
    {
        controller.receive(now, message);
        return;
    }
    // The legacy host can mirror simulated remote commands to Serial. ESP32 bench firmware blocks them.
    auto reply = controller.status(Type::Fault);
    if (!reply.session || reply.session != message.session || reply.boot != message.boot || !message.id) return;
    reply.id = message.id;
    reply.command = message.command;
    reply.source = message.source;
    reply.reason = Reason::Blocked;
    enqueue(reply);
}

inline Drive requestedDrive(const Controller& controller, bool stopPressed)
{
    const auto status = controller.status();
    if (!status.session || status.fault || status.stopped || stopPressed) return Drive::Off;
    if (controller.retainOpenPulse() ||
        (controller.holding() && (status.opened || (status.flags & TimedEstimate)))) return Drive::Open;
    return controller.output().drive;
}
} // namespace elevsafe::model::esp32
