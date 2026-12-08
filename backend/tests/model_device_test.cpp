#include "hardware_bridge.h"
#include "feedback_door.h"
#include "exhibit_door_cycle.h"
#include "exhibit_initial_sync.h"
#include "exhibit_measured_follow.h"
#include "model_diagnostics.h"
#include "virtual_transport.h"
#include "../../firmware/boards/esp32_devkitc/main/board_logic.h"
#include <fstream>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

using namespace elevsafe::model;
namespace
{
void check(bool value, const char *detail)
{
    if (!value)
        throw std::runtime_error(detail);
}
struct Rig
{
    VirtualTransport transport;
    Decoder decoder;
    std::vector<Message> rows;
    Millis now{};
    Id session = 55, boot = 1;
    void read()
    {
        char chunk[17];
        while (auto n = transport.read(chunk, now))
            decoder.feed({chunk, n}, [&](auto m) {
                check(m.has_value(), "invalid response");
                rows.push_back(*m);
            });
    }
    void send(Type t, Id id = 0, Command cmd = Command::None, Source source = Source::Local)
    {
        auto line = encode({t, boot, session, id, cmd, cmd == Command::None ? Source::None : source});
        transport.write(line.view(), now);
        read();
    }
    void buttons(bool open, bool close, bool recovery = false)
    {
        transport.buttons(open, close, recovery);
        read();
    }
    void advance(unsigned ms)
    {
        auto end = now + ms;
        while (now < end)
        {
            now = std::min(end, now + 10);
            if (now % 200 == 0)
                send(Type::Ping);
            read();
        }
    }
    bool seen(Type t, Id id, State state) const
    {
        return std::any_of(rows.begin(), rows.end(),
                           [&](auto &m) { return m.type == t && m.id == id && m.state == state; });
    }
    explicit Rig(Settings settings = {}) : transport(settings)
    {
        transport.open(0);
        read();
        send(Type::Hello);
        advance(50);
        send(Type::Ping);
    }
};
void protocol()
{
    Message command{Type::Command, 1, 2, 3, Command::Open, Source::Local};
    auto line = encode(command);
    Decoder d;
    unsigned good = 0, bad = 0;
    auto sink = [&](auto m) {
        if (m)
        {
            check(m->id == 3, "id changed");
            ++good;
        }
        else
            ++bad;
    };
    d.feed(line.view().substr(0, 5), sink);
    check(good == 0, "fragment dispatched");
    d.feed(line.view().substr(5), sink);
    d.feed(line.view(), sink);
    d.feed("\n{}\n", sink);
    d.feed(std::string(2000, 'a'), sink);
    d.feed("\n", sink);
    d.feed(line.view(), sink);
    check(good == 3 && bad == 3, "line recovery");
    for (auto [from, to] : std::vector<std::pair<std::string, std::string>>{{"\"v\":1", "\"v\":2"},
                                                                            {"\"id\":3", "\"id\":\"3\""},
                                                                            {"\"OPEN\"", "\"RUN\""},
                                                                            {"\"v\":1", "\"v\":1,\"v\":1"}})
    {
        std::string data(line.view());
        data.pop_back();
        data.replace(data.find(from), from.size(), to);
        check(!decode(data), "invalid schema accepted");
    }
}
void esp32OutputGate()
{
    static unsigned pulse;
    static bool writerFails;
    writerFails = false;
    esp32::Servo servo([](unsigned width) {
        if (writerFails) return false;
        pulse = width;
        return true;
    });
    check(servo.stop(0) && pulse == 0, "ESP32 output starts off");
    check(servo.service(10, Drive::Close) && pulse == 1300, "ESP32 close output");
    check(servo.service(11, Drive::Open) && pulse == 0, "ESP32 reversal gates output");
    check(servo.service(110, Drive::Open) && pulse == 0, "ESP32 reversal waits");
    check(servo.service(111, Drive::Open) && pulse == 1700, "ESP32 reverses after gap");

    unsigned replies = 0;
    const auto enqueue = [&](const Message& message) {
        check(message.type == Type::Inhibited && pulse == 0, "gate off before INHIBITED enqueue");
        ++replies;
    };
    check(esp32::sendWithGate(112, servo, {Type::Inhibited}, enqueue) && replies == 1, "ESP32 inhibit reply");
    check(esp32::sendWithGate(113, servo, {Type::Inhibited}, enqueue) && replies == 2, "ESP32 duplicate inhibit reply");
    writerFails = true;
    check(!esp32::sendWithGate(114, servo, {Type::Inhibited}, enqueue) && replies == 2,
          "ESP32 never confirms failed gate cutoff");

    Pins unplugged{.stop = true};
    std::vector<Message> events;
    Controller controller(8, {}, [](void* context, const Message& m) {
        static_cast<std::vector<Message>*>(context)->push_back(m);
    }, &events, true, Device::Esp32Wroom32E, false);
    controller.sample(0, unplugged);
    controller.sample(26, unplugged);
    controller.receive(27, {Type::Hello, 8, 2});
    controller.recover();
    controller.receive(28, {Type::Command, 8, 2, 1, Command::Open, Source::Local});
    check(esp32::requestedDrive(controller, true) == Drive::Off && controller.starts() == 0,
          "unwired STOP and limits cannot permit motion");
    controller.receive(29, {Type::Identify, 8, 2});
    check(events.back().type == Type::Identity && events.back().device == Device::Esp32Wroom32E &&
          !(events.back().flags & (PwmBuild | OutputAllowed | MotionReady)), "unwired PWM OFF identity");
    const auto enqueueReply = [&](const Message& message) { events.push_back(message); };
    esp32::receiveBench(controller, 30, {Type::Command, 8, 2, 2, Command::Open, Source::Remote}, enqueueReply);
    check(events.back().type == Type::Fault && events.back().reason == Reason::Blocked &&
          events.back().id == 2 && events.back().source == Source::Remote && !controller.starts(),
          "ESP32 reports rejected remote bench command");
    controller.receive(31, {Type::Inhibit, 8, 2, 3});
    check(events.back().type == Type::Inhibited && events.back().stopped, "unwired PWM OFF inhibit");

    Controller armed(9, {}, [](void* context, const Message& m) {
        static_cast<std::vector<Message>*>(context)->push_back(m);
    }, &events, true, Device::Esp32Wroom32E, true);
    armed.sample(0, {false, true});
    armed.sample(30, {false, true});
    armed.receive(31, {Type::Hello, 9, 3});
    armed.recover();
    esp32::receiveBench(armed, 32, {Type::Command, 9, 3, 1, Command::Open, Source::Remote}, enqueueReply);
    check(armed.status().state == State::Closed && !armed.starts() && events.back().reason == Reason::Blocked,
          "ESP32 cannot move for a remote command even when armed");
    esp32::receiveBench(armed, 33, {Type::Command, 9, 3, 2, Command::Open, Source::Local}, enqueueReply);
    check(armed.output().drive == Drive::Open && armed.starts() == 1, "ESP32 preserves local bench command");
}
void timedDemo()
{
    const auto latest = [](const Rig& rig) {
        const auto it = std::find_if(rig.rows.rbegin(), rig.rows.rend(),
                                    [](const Message& m) { return m.type == Type::Status; });
        check(it != rig.rows.rend(), "missing timed STATUS");
        return *it;
    };
    Rig rig({.estimatedTravel = 300});
    const auto checkState = [&](State state, Id active = 0) {
        const auto m = latest(rig);
        check(m.state == state && m.active == active && (m.flags & TimedEstimate) &&
              !m.opened && !m.closed && rig.transport.positionPermille() == -1,
              "timed estimate keeps both limit flags clear");
    };
    checkState(State::Unknown);
    rig.send(Type::Identify);
    check(rig.rows.back().type == Type::Identity && (rig.rows.back().flags & TimedEstimate) &&
          !(rig.rows.back().flags & (MotionReady | OutputAllowed)), "timed identity cannot enable feedback");
    rig.send(Type::Command, 1, Command::Open);
    rig.send(Type::Recover);
    check(rig.transport.starts() == 0, "no motion and no wire recovery before local declaration");
    check(rig.transport.declareInitialPosition(Drive::Close), "explicit closed declaration");
    rig.read();
    checkState(State::Closed);
    check(!rig.transport.declareInitialPosition(Drive::Open), "armed reference cannot be silently replaced");
    for (const auto source : {Source::Remote, Source::Auto})
    {
        rig.send(Type::Command, 2, Command::Open, source);
        check(rig.rows.back().reason == Reason::Blocked && !rig.transport.starts(), "timed source is local only");
    }
    rig.send(Type::Command, 2, Command::Open);
    check(rig.seen(Type::Ack, 2, State::Unknown), "legacy ACK carries no estimated position");
    checkState(State::Opening, 2);
    rig.advance(299);
    checkState(State::Opening, 2);
    rig.advance(1);
    checkState(State::Open);
    rig.send(Type::Command, 2, Command::Open);
    checkState(State::Open);
    check(rig.transport.starts() == 1, "duplicate command replays ACK without restarting");
    rig.send(Type::Command, 3, Command::Close);
    rig.advance(300);
    checkState(State::Closed);
    rig.send(Type::Command, 4, Command::Open);
    rig.advance(300);
    rig.send(Type::Command, 5, Command::Close);
    rig.advance(100);
    rig.send(Type::Command, 6, Command::Hold);
    checkState(State::Opening, 6);
    check(rig.seen(Type::Event, 5, State::Unknown), "HOLD supersedes closing");
    rig.advance(300);
    checkState(State::Held);
    check(std::none_of(rig.rows.begin(), rig.rows.end(), [](const Message& m) { return m.type == Type::Done; }),
          "timed requests never emit sensor DONE");

    rig.send(Type::Command, 7, Command::Close);
    rig.transport.injection.stop = true;
    rig.advance(10);
    rig.send(Type::Ping);
    checkState(State::Stopped);
    check(!rig.transport.declareInitialPosition(Drive::Close), "active STOP blocks declaration");
    rig.transport.injection.stop = false;
    rig.read(); // Sample the released input at the start of its debounce interval.
    rig.advance(24);
    check(!rig.transport.declareInitialPosition(Drive::Open), "STOP release is still debouncing");
    rig.advance(1);
    check(rig.transport.declareInitialPosition(Drive::Open), "STOP recovery requires local reference");
    rig.send(Type::Command, 8, Command::Close);
    rig.send(Type::Inhibit, 9);
    rig.send(Type::Inhibit, 9);
    check(rig.rows.back().type == Type::Inhibited && (rig.rows.back().flags & TimedEstimate) &&
          (rig.rows.back().flags & InhibitLatched), "timed INHIBIT idempotent");
    rig.send(Type::Command, 10, Command::Close);
    check(rig.rows.back().reason == Reason::Blocked, "inhibit blocks motion");

    rig.transport.reboot(rig.now);
    rig.read();
    rig.send(Type::Hello); // Old boot ID.
    check(!rig.transport.declareInitialPosition(Drive::Open), "new boot rejects stale handshake");
    ++rig.boot;
    ++rig.session;
    rig.send(Type::Hello);
    checkState(State::Unknown);
    rig.send(Type::Command, 1, Command::Open);
    check(rig.transport.starts() == 0, "reboot clears reference and commands");

    Rig stall({.travelTimeout = 500, .estimatedTravel = 300});
    check(stall.transport.declareInitialPosition(Drive::Close), "declare before stall");
    stall.transport.injection.stall = true;
    stall.send(Type::Command, 1, Command::Open);
    stall.advance(500);
    check(stall.seen(Type::Fault, 1, State::Fault), "no output acknowledgement triggers travel fault");

    Rig link({.estimatedTravel = 300});
    check(link.transport.declareInitialPosition(Drive::Close), "declare before link loss");
    link.send(Type::Command, 1, Command::Open);
    link.now += 1200;
    link.read();
    check(std::any_of(link.rows.begin(), link.rows.end(), [](const Message& m) {
        return m.type == Type::Fault && m.id == 1 && m.reason == Reason::LinkLost;
    }), "link loss wins over elapsed arrival estimate");
    ++link.session;
    link.send(Type::Hello);
    link.send(Type::Command, 1, Command::Open);
    check(link.transport.starts() == 1, "next session needs a new reference");

    const auto m = latest(rig);
    auto invalid = m;
    invalid.opened = true;
    const auto wire = encode(invalid);
    check(!decode(wire.view().substr(0, wire.size - 1)), "timed STATUS rejects fabricated sensor flags");
    invalid = m;
    invalid.device = Device::NucleoG474RE;
    const auto wrongDevice = encode(invalid);
    check(!decode(wrongDevice.view().substr(0, wrongDevice.size - 1)), "timed status cannot masquerade as STM32");
}
class DeclaredTimedTransport final : public Transport
{
public:
    explicit DeclaredTimedTransport(bool simulateEsp32 = false, bool pwm = false)
        : simulateEsp32_(simulateEsp32), pwm_(pwm) {}
    void open(Millis now) override { declared_ = false; model_.open(now); }
    void close() noexcept override { model_.close(); }
    std::size_t read(std::span<char> bytes, Millis now) override
    {
        const auto count = model_.read(bytes, now);
        if (!declared_) declared_ = model_.declareInitialPosition(Drive::Close);
        if (!simulateEsp32_ || !count) return count;
        check(bytes[count - 1] == '\n', "expected one complete record in the diagnostic fixture");
        auto message = decode({bytes.data(), count - 1});
        check(bool(message), "diagnostic fixture record");
        if (!(message->flags & TimedEstimate)) return count;
        message->device = Device::Esp32Wroom32E;
        if (pwm_) message->flags |= PwmBuild;
        const auto line = encode(*message);
        check(line.size <= bytes.size(), "diagnostic fixture buffer size");
        std::copy_n(line.data.data(), line.size, bytes.data());
        return line.size;
    }
    void write(std::string_view bytes, Millis now) override
    {
        const auto message = decode(bytes.substr(0, bytes.size() - 1));
        if (message && message->type == Type::Command)
        {
            check(message->source == Source::Local, "bench diagnostic command is LOCAL");
            ++commands;
        }
        model_.write(bytes, now);
    }
    unsigned commands{};

private:
    VirtualTransport model_{{.estimatedTravel = 300}};
    bool simulateEsp32_, pwm_, declared_{};
};

void timedBridgeIsolation()
{
    for (bool feedbackEnabled : {false, true})
    {
        HardwareBridge bridge(std::make_unique<DeclaredTimedTransport>(), feedbackEnabled);
        check(!bridge.waitReady(std::chrono::milliseconds(250)), "bridge cannot become ready from timed STATUS");
        const auto observed = bridge.drainFeedback();
        check(observed.identity && (observed.identity->flags & TimedEstimate), "bridge saw timed firmware identity");
        check(!observed.status && !bridge.submit(Command::Open, Source::Local),
              "estimated status cannot reach Backend feedback or actuation");
    }
}
void timedBenchDiagnostic()
{
    DeclaredTimedTransport board(true, true);
    std::ostringstream log;
    diagnoseDevice(board, 16, log, false, Command::Open);
    check(board.commands == 1 && log.str().find("Bench estimate reached OPEN") != std::string::npos &&
          log.str().find("INHIBITED confirmed id=2") != std::string::npos,
          "timed bench local command, estimate, and shutdown confirmation");

    DeclaredTimedTransport off(true, false);
    bool rejected = false;
    try { diagnoseDevice(off, 17, log, false, Command::Open); }
    catch (const std::runtime_error& error)
    {
        rejected = std::string_view(error.what()) == "timed bench requires ESP32 timed PWM ON firmware";
    }
    check(rejected && off.commands == 0, "PWM OFF diagnostic cannot send motion");
}
void esp32TimedInputs()
{
    using namespace elevsafe::model::esp32;
    check(stopPressed(false, false) && !stopPressed(true, false) &&
          !stopPressed(false, true) && stopPressed(true, true), "NC and NO STOP polarity");
    InitialGesture gesture;
    check(gesture.poll(0, 1, false, true, true, false) == Drive::Off, "held buttons at session start");
    gesture.poll(5, 1, false, false, false, false);
    gesture.poll(10, 1, false, true, true, false);
    check(gesture.poll(1009, 1, false, true, true, false) == Drive::Off, "timed recovery at 999 ms");
    check(gesture.poll(1010, 1, false, true, true, false) == Drive::Open, "timed recovery at one second");
    check(gesture.poll(2100, 1, false, true, true, false) == Drive::Off, "held gesture cannot repeat");
    gesture.poll(2200, 1, false, false, false, false);
    gesture.poll(2300, 1, false, true, false, true);
    check(gesture.poll(3300, 2, false, true, false, true) == Drive::Off, "session change invalidates gesture");

    static unsigned pulse;
    Servo servo([](unsigned width) { pulse = width; return true; }, {1700, 1300, 300});
    servo.reference(Drive::Close);
    check(pulse == 0, "declaration causes no pulse");
    check(servo.service(0, Drive::Open) && pulse == 1300, "ramp starts at declared pulse");
    check(servo.service(19, Drive::Open) && pulse == 1300, "ramp waits for next 20 ms slot");
    check(servo.service(20, Drive::Open) && pulse == 1327, "bounded pulse step");
    check(servo.service(200, Drive::Open) && pulse == 1354, "delayed tick cannot burst pulse steps");
    check(servo.service(201, Drive::Close) && pulse == 0, "reversal gates immediately");
    check(servo.service(300, Drive::Close) && pulse == 0, "reversal delay");
    check(servo.service(301, Drive::Close) && pulse == 1354, "reversal uses last applied pulse");
    check(servo.service(321, Drive::Close) && pulse == 1327, "reverse ramp toward closed endpoint");
    check(servo.service(341, Drive::Close) && pulse == 1300 && !servo.targetSettled(380) &&
          servo.targetSettled(381), "target pulse needs two periods before estimate");
}
void startup()
{
    std::vector<Message> events;
    auto emit = [](void *ctx, const Message &m) { static_cast<std::vector<Message> *>(ctx)->push_back(m); };
    Controller core(4, Settings{}, emit, &events);
    core.sample(0, {});
    core.sample(50, {});
    core.receive(50, {Type::Hello, 4, 6});
    core.receive(51, {Type::Command, 4, 6, 1, Command::Open, Source::Auto});
    check(core.status().state == State::Unknown && core.starts() == 0, "unreferenced motion");
    Controller rebooted(5, Settings{}, emit, &events, true);
    rebooted.sample(0, {false, true});
    rebooted.sample(50, {false, true});
    rebooted.receive(50, {Type::Hello, 5, 7});
    rebooted.receive(60, {Type::Command, 5, 7, 1, Command::Open, Source::Local});
    check(rebooted.status().fault && rebooted.starts() == 0, "watchdog restart");
    rebooted.recover();
    check(rebooted.status().state == State::Closed, "referenced explicit recovery");
}
void motion()
{
    Rig r;
    check(r.seen(Type::Status, 0, State::Closed), "initial closed limit");
    r.transport.injection.dropAck = true;
    r.send(Type::Command, 1, Command::Open);
    r.advance(100);
    r.transport.injection.dropAck = false;
    r.send(Type::Command, 1, Command::Open);
    check(r.transport.starts() == 1 && r.seen(Type::Ack, 1, State::Opening), "ACK replay");
    r.send(Type::Command, 1, Command::Close);
    check(r.rows.back().reason == Reason::Conflict, "id conflict");
    r.advance(1000);
    check(r.seen(Type::Done, 1, State::Open), "open limit");
    r.send(Type::Command, 2, Command::Close);
    r.advance(100);
    r.send(Type::Command, 3, Command::Open);
    r.advance(200);
    check(r.seen(Type::Done, 3, State::Open) && !r.seen(Type::Done, 2, State::Closed), "reversal");
    r.send(Type::Command, 4, Command::Hold);
    r.advance(100);
    check(r.seen(Type::Ack, 4, State::Held) && !r.seen(Type::Done, 4, State::Held), "hold");
    r.send(Type::Command, 5, Command::Close);
    r.advance(1100);
    check(r.seen(Type::Done, 5, State::Closed), "closed limit");
}
void holdMotion()
{
    Rig r;
    // Closed -> HOLD opens to the limit; a repeated HOLD cannot reset travel.
    r.send(Type::Command, 1, Command::Hold);
    r.advance(100);
    r.send(Type::Command, 2, Command::Hold);
    check(r.transport.starts() == 1 && r.seen(Type::Ack, 1, State::Opening), "closed HOLD opening");
    r.advance(1000);
    r.send(Type::Ping);
    check(r.seen(Type::Status, 0, State::Held) && !r.seen(Type::Done, 1, State::Held), "HOLD endpoint");
    r.send(Type::Command, 3, Command::Close);
    r.advance(300);
    r.send(Type::Command, 4, Command::Hold);
    check(r.seen(Type::Event, 3, State::Closing) && r.seen(Type::Ack, 4, State::Opening),
          "closing HOLD reverses");
    r.advance(400);
    r.send(Type::Ping);
    check(r.rows.back().state == State::Held && r.rows.back().opened &&
              !r.seen(Type::Done, 3, State::Closed), "reopened on the limit");
    r.send(Type::Command, 5, Command::Open);
    check(r.seen(Type::Done, 5, State::Open), "OPEN releases HOLD");
    Rig opening;
    opening.send(Type::Command, 1, Command::Open);
    opening.advance(200);
    opening.send(Type::Command, 2, Command::Hold);
    check(opening.transport.starts() == 1, "HOLD continues opening without restarting drive");
    opening.transport.injection.stop = true;
    opening.advance(10);
    opening.send(Type::Command, 3, Command::Hold);
    check(opening.rows.back().stopped && opening.transport.starts() == 1, "STOP overrides HOLD");
}
void interlocks()
{
    Rig r;
    r.transport.injection.stop = true;
    r.send(Type::Command, 1, Command::Open);
    check(r.transport.starts() == 0 && r.rows.back().reason == Reason::Blocked, "STOP priority");
    r.transport.injection.stop = false;
    r.advance(50);
    r.send(Type::Command, 2, Command::Open);
    check(r.transport.starts() == 0, "STOP latched");
    r.send(Type::Recover);
    r.transport.injection.stall = true;
    r.send(Type::Command, 3, Command::Open);
    r.advance(5100);
    check(r.seen(Type::Fault, 3, State::Fault), "stalled motor");
    r.transport.injection.stall = false;
    r.send(Type::Recover);
    r.transport.injection.both = true;
    r.advance(40);
    check(r.rows.back().reason == Reason::LimitConflict, "contradictory limits");
    r.transport.injection.both = false;
    r.advance(40);
    r.send(Type::Recover);
    auto starts = r.transport.starts();
    r.transport.close();
    r.transport.open(r.now);
    r.read();
    ++r.session;
    r.send(Type::Hello);
    --r.session;
    r.send(Type::Command, 4, Command::Open);
    ++r.session;
    r.send(Type::Command, 1, Command::Open);
    check(r.transport.starts() == starts, "reconnect restarted motion");
    r.transport.reboot(r.now);
    r.send(Type::Command, 5, Command::Open);
    check(r.transport.starts() == 0, "preboot command replayed");
}
void bounce()
{
    Rig r;
    r.send(Type::Command, 1, Command::Open);
    r.advance(100);
    r.transport.injection.stickOpen = true;
    r.advance(10);
    r.transport.injection.stickOpen = false;
    r.advance(40);
    check(!r.seen(Type::Done, 1, State::Open), "limit bounce");
    r.now += 1500;
    r.read();
    check(r.rows.back().reason == Reason::LinkLost, "missed heartbeat");
}
// This wrapper only injects wire faults on the worker thread. Observers never
// access the virtual device concurrently.
struct Observations
{
    std::atomic<unsigned> commands{}, starts{}, opens{}, done{}, retries{};
};
class LossyLink final : public Transport
{
  public:
    explicit LossyLink(Observations &observed) : observed_(observed)
    {
    }
    void open(Millis now) override
    {
        ++observed_.opens;
        device_.open(now);
    }
    void close() noexcept override
    {
        device_.close();
    }
    void write(std::string_view bytes, Millis now) override
    {
        auto m = decode(bytes.substr(0, bytes.size() - 1));
        if (m && m->type == Type::Command)
        {
            ++observed_.commands;
            if (!first_)
            {
                first_ = *m;
                device_.injection.dropAck = true;
                auto stale = *m;
                --stale.session;
                stale.type = Type::Done;
                stale.state = State::Open;
                stale.opened = true;
                stale_ = encode(stale);
            }
            else if (first_->id == m->id && first_->session == m->session)
            {
                ++observed_.retries;
                device_.injection.dropAck = false;
                device_.injection.duplicate = true;
                device_.injection.delay = 20;
            }
        }
        device_.write(bytes, now);
        observed_.starts = device_.starts();
    }
    std::size_t read(std::span<char> buffer, Millis now) override
    {
        if (stale_.size)
        {
            auto n = stale_.size;
            check(n <= buffer.size(), "test buffer");
            std::copy_n(stale_.data.begin(), n, buffer.begin());
            stale_.size = 0;
            return n;
        }
        auto n = device_.read(buffer, now);
        decoder_.feed({buffer.data(), n}, [&](auto m) {
            if (m && m->type == Type::Done && m->opened)
                ++observed_.done;
        });
        return n;
    }

  private:
    Observations &observed_;
    VirtualTransport device_;
    Decoder decoder_;
    std::optional<Message> first_;
    Line stale_;
};
template <class Predicate> bool eventually(Predicate condition)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    do
    {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
void recoveryBridge()
{
    Observations observed;
    HardwareBridge bridge(std::make_unique<LossyLink>(observed));
    check(bridge.waitReady(std::chrono::seconds(2)), "initial synchronization");
    check(bridge.submit(Command::Open, Source::Auto), "approved motion");
    check(eventually([&] { return observed.done.load() >= 2; }), "delayed and duplicate DONE");
    check(observed.retries == 1 && observed.commands == 2 && observed.starts == 1, "same-ID retry after stale DONE");
    bridge.invalidate();
    check(!bridge.submit(Command::Close, Source::Remote), "submit after invalidation");
    check(eventually([&] { return observed.opens.load() >= 2; }), "link did not reopen");
    check(!bridge.waitReady(std::chrono::milliseconds(300)) && observed.commands == 2, "reconnect replay");
}
void esp32ReplyBurst()
{
    std::vector<Message> pending;
    Controller controller(90, {.integratedDemo = true, .estimatedTravel = 1000, .exhibitDemo = true},
        [](void* context, const Message& message) {
            static_cast<std::vector<Message>*>(context)->push_back(message);
        }, &pending, true, Device::Esp32Wroom32E, true);
    static unsigned pulse;
    esp32::Servo servo([](unsigned width) { pulse = width; return true; }, {1625, 1550, 1000});
    controller.sample(0, {});
    controller.sample(26, {});
    controller.receive(27, {Type::Hello, 90, 7});
    check(controller.declareInitialPosition(Drive::Close), "burst CLOSED declaration");
    servo.reference(Drive::Close);
    controller.receive(28, {Type::EnableDemo, 90, 7});
    pending.clear();

    const auto driveAt = [&](Millis now) {
        controller.sample(now, {});
        check(servo.service(now, esp32::requestedDrive(controller, false)), "burst PWM update");
        controller.timedDriveApplied(now, servo.applied(), servo.targetSettled(now));
        check(servo.service(now, esp32::requestedDrive(controller, false)), "burst PWM cutoff");
    };
    const Message open{Type::Command, 90, 7, 1, Command::Open, Source::Local};
    controller.receive(50, open);
    driveAt(50);
    controller.receive(51, {Type::Ping, 90, 7});
    controller.receive(52, {Type::Identify, 90, 7});
    const std::array expected{Type::Ack, Type::Status, Type::Applied, Type::Status, Type::Identity};
    check(pending.size() == expected.size(), "OPEN/PING/IDENTIFY reply count");
    for (std::size_t i = 0; i < expected.size(); ++i)
    {
        check(pending[i].type == expected[i], "OPEN/PING/IDENTIFY reply order");
        const auto encoded = encode(pending[i]);
        check(encoded.size && decode(encoded.view().substr(0, encoded.size - 1)).has_value(),
              "burst reply encodes and decodes");
    }
    check(pending[0].id == open.id && pending[2].id == open.id, "burst command ID preserved");
    pending.clear();
    for (Millis now = 70; now <= 1050; now += 20)
    {
        if (now % 200 == 50) controller.receive(now, {Type::Ping, 90, 7});
        driveAt(now);
    }
    check(std::any_of(pending.begin(), pending.end(), [](const auto& message) {
        return message.type == Type::Estimated && message.id == 1 && message.state == State::Open;
    }), "OPEN reaches an estimate under continuing heartbeat");

    const Message close{Type::Command, 90, 7, 2, Command::Close, Source::Local};
    controller.receive(1060, close);
    driveAt(1160);
    check(pulse && controller.status().active == 2, "CLOSE is active before injected UART fault");
    check(servo.stop(1161) && pulse == 0, "output cut before UART-fault disconnect");
    controller.disconnect();
    check(!controller.status().session && controller.status().reason == Reason::LinkLost &&
          esp32::requestedDrive(controller, false) == Drive::Off, "UART fault disarms the session");
    controller.receive(1162, {Type::Hello, 90, 8});
    const auto starts = controller.starts();
    controller.receive(1163, close);
    check(controller.starts() == starts && !controller.status().active, "previous UART session cannot replay CLOSE");
}

void integratedController()
{
    Rig rig({.integratedDemo = true, .estimatedTravel = 120});
    check(rig.transport.declareInitialPosition(Drive::Close), "local declaration");
    rig.send(Type::Command, 1, Command::Open, Source::Remote);
    check(!rig.transport.starts(), "local declaration alone cannot admit remote");
    rig.buttons(true, false, true);
    rig.send(Type::EnableDemo);
    rig.advance(40);
    rig.buttons(true, false);
    rig.advance(40);
    check(!rig.seen(Type::Button, 1, State::Unknown), "recovery chord is not a button request");
    rig.buttons(false, false);
    rig.advance(40);
    rig.buttons(true, false);
    rig.advance(100);
    check(std::count_if(rig.rows.begin(), rig.rows.end(), [](const Message& m) {
        return m.type == Type::Button && m.command == Command::Open && m.source == Source::Local;
    }) == 1 && !rig.transport.starts(), "physical input emits one event without starting PWM");
    rig.buttons(false, false);
    rig.advance(40);
    rig.buttons(false, true);
    rig.advance(40);
    check(rig.rows.back().type == Type::Button && rig.rows.back().command == Command::Close,
          "physical CLOSE stays distinguishable");
    rig.transport.injection.stall = true;
    rig.send(Type::Command, 2, Command::Open, Source::Remote);
    check(rig.seen(Type::Ack, 2, State::Unknown) && !rig.seen(Type::Applied, 2, State::Opening),
          "ACK arrived while output was stalled");
    rig.transport.injection.stall = false;
    rig.advance(20);
    check(rig.seen(Type::Applied, 2, State::Opening), "output applied following device ACK");
    rig.send(Type::Command, 2, Command::Open, Source::Remote);
    rig.advance(150);
    check(rig.transport.starts() == 1 && rig.seen(Type::Estimated, 2, State::Open) &&
          !rig.seen(Type::Done, 2, State::Open), "retry cannot start twice or create DONE");
    rig.send(Type::Command, 3, Command::Close, Source::Auto);
    rig.send(Type::Command, 4, Command::Hold, Source::Auto);
    check(rig.seen(Type::Applied, 3, State::Closing) && rig.seen(Type::Applied, 4, State::Opening),
          "automatic CLOSE and safety HOLD reverse direction");
    rig.transport.injection.stop = true;
    rig.advance(20);
    rig.send(Type::Identify);
    check(rig.rows.back().stopped && !(rig.rows.back().flags & OutputAllowed), "STOP removes output permission");
    rig.send(Type::Inhibit, 5);
    check(rig.rows.back().type == Type::Inhibited && (rig.rows.back().flags & InhibitLatched),
          "inhibit confirms gate only");
    rig.transport.injection.stop = false;
    rig.advance(40);
    check(rig.transport.declareInitialPosition(Drive::Open), "local re-declaration");
    rig.send(Type::Command, 6, Command::Close, Source::Remote);
    check(rig.rows.back().reason == Reason::Blocked, "recovery requires a new host enable");
}

class TimedLink final : public Transport
{
public:
    std::atomic_bool openButton{}, closeButton{}, stop{}, declareClosed{};
    explicit TimedLink(Settings settings = {.integratedDemo = true, .estimatedTravel = 240})
        : device_(settings, true)
    {
        device_.injection.duplicate = true;
    }
    void open(Millis now) override { device_.open(now); }
    void close() noexcept override { device_.close(); }
    void write(std::string_view data, Millis now) override { device_.write(data, now); }
    std::size_t read(std::span<char> data, Millis now) override
    {
        device_.buttons(openButton.load(), closeButton.load());
        device_.injection.stop = stop.load();
        if (declareClosed.exchange(false)) device_.declareInitialPosition(Drive::Close);
        return device_.read(data, now);
    }

private:
    VirtualTransport device_;
};

// Real wire codec, HardwareBridge worker and ESP32 controller; only GPIO, PWM and UART are simulated.
struct StageBoard
{
    Id boot{77};
    std::atomic_bool declareClosed{}, chord{}, armedForStart{};
    std::atomic_bool withholdOpenStatus{};
    std::atomic_uint starts{}, moves{}, cuts{};
    HardwareBridge::StageCheckpoint transfer{};
    std::string bytes;
    Controller core{boot, {.integratedDemo=true, .estimatedTravel=150, .exhibitDemo=true,
        .estimatedCloseTravel=150, .syncOpenTravel=150, .syncCloseTravel=150, .measuredFollow=true, .stageStart=true},
        [](void* ptr, const Message& m) {
            auto& board = *static_cast<StageBoard*>(ptr);
            if (m.type == Type::Status && m.state == State::Open && board.withholdOpenStatus) return;
            board.bytes += encode(m).view();
            if (m.type == Type::StageStart) ++board.starts;
            if (m.type == Type::Inhibited) ++board.cuts;
        }, this, false, Device::Esp32Wroom32E, true};
};

class StageWire final : public Transport
{
public:
    explicit StageWire(StageBoard& board) : board_(board) {}
    void open(Millis) override { board_.bytes = std::string(encode({Type::Hello, board_.boot, 0}).view()); }
    void close() noexcept override {}
    void write(std::string_view data, Millis now) override
    {
        decoder_.feed(data, [&](auto m) {
            if (!m) throw std::runtime_error("Invalid host wire record");
            board_.core.receive(now, *m);
            if (m->type == Type::Command) ++board_.moves;
            if (m->type == Type::StageArm) board_.armedForStart = true;
            if (m->type == Type::StageHandoff)
                board_.transfer = {m->boot, m->session, m->id, State::Closed};
        });
    }
    std::size_t read(std::span<char> data, Millis now) override
    {
        const bool pressed = board_.chord.load();
        board_.core.sample(now, {.openButton=pressed, .closeButton=pressed});
        if (board_.declareClosed.load() && board_.core.declareInitialPosition(Drive::Close))
            board_.declareClosed = false;
        board_.core.timedDriveApplied(now, board_.core.output().drive, true);
        const auto n = std::min(data.size(), board_.bytes.size());
        std::copy_n(board_.bytes.begin(), n, data.begin());
        board_.bytes.erase(0, n);
        return n;
    }
private:
    StageBoard& board_;
    Decoder decoder_;
};

void stageCheckpointFences()
{
    for (const bool stop : {false, true})
    {
        StageBoard board;
        auto& device = board.core;
        device.sample(1, {});
        device.sample(50, {});
        device.receive(50, {Type::Hello, board.boot, 9});
        check(device.declareInitialPosition(Drive::Close), "local reference");
        Message enable{Type::EnableDemo, board.boot, 9};
        enable.flags = ArmInitialSync | ArmMeasuredFollow | ArmStageStart;
        device.receive(51, enable);
        device.receive(55, {Type::Inhibit, board.boot, 9, 1});
        Message resume{Type::StageResume, board.boot, 9, 1};
        resume.state = State::Closed;
        resume.active = 8; // A different host session cannot use this checkpoint.
        device.receive(56, resume);
        check((device.status().flags & InhibitLatched) && !device.localDeclarationAllowed(56), "wrong owner");
        if (stop) device.sample(57, {.stop=true});
        resume.active = 9;
        device.receive(stop ? 58 : 15056, resume);
        check(!(device.status().flags & (Recovered | MotionReady | OutputAllowed)), "expired or stopped checkpoint");
        check(device.output().drive == Drive::Off && !board.starts, "invalid resume leaves PWM and replay off");
    }
}

void serialPreplay()
{
    using namespace std::chrono_literals;
    using Mode = HardwareBridge::FeedbackMode;
    using Door = elevsafe::DoorSimulation;
    StageBoard board;
    {
        HardwareBridge bridge(std::make_unique<StageWire>(board), Mode::ExhibitSerial, true, false, true, true);
        FeedbackDoor door(bridge);
        check(!bridge.waitReady(200ms) && board.moves == 0, "first boot needs real local declaration");
        board.declareClosed = true;
        check(bridge.waitReady(2s), "204 stage enabled after local CLOSED");
        board.withholdOpenStatus = true; // ESTIMATED can arrive before the endpoint STATUS.
        board.chord = true; // This press spans alignment and must be released first.
        door.poll(Door::Clock::now());
        check(door.applyInitialSync(Door::Command::Open, true), "stage open accepted");
        const auto ticket = *door.ticket();
        check(eventually([&] { door.poll(Door::Clock::now()); return door.estimated(ticket); }), "open estimate");
        const std::uint64_t epoch = 0x100000001ULL;
        check(!bridge.stageStartPressed(epoch, State::Open), "alignment alone cannot start");
        board.withholdOpenStatus = false;
        check(eventually([&] {
            check(!bridge.stageStartPressed(epoch, State::Open), "alignment cannot authorize playback");
            return board.armedForStart.load();
        }), "board armed for selection");
        std::this_thread::sleep_for(1100ms);
        check(!bridge.stageStartPressed(epoch, State::Open) && !board.starts, "held early chord rejected");
        board.chord = false;
        std::this_thread::sleep_for(100ms);
        board.chord = true;
        check(eventually([&] { return bridge.stageStartPressed(epoch, State::Open); }), "fresh chord reached host");
        check(board.starts == 1 && !bridge.stageStartPressed(epoch+1, State::Open), "single epoch-bound start");
        board.chord = false;
        check(door.endRadar(true, true), "settled OPEN eligible for planned cut");
        check(eventually([&] { return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }), "first cut acknowledged");
        check(eventually([&] { bridge.resumeStage({}); return bridge.ready(); }), "resume OPEN without local declaration");
        check(bridge.takeReplayDeclaration(), "open checkpoint recovered");
        door.poll(Door::Clock::now());
        check(door.applyInitialSync(Door::Command::Close, true), "stage close accepted");
        const auto closing = *door.ticket();
        check(eventually([&] { door.poll(Door::Clock::now()); return door.estimated(closing); }), "close estimate");
        check(!bridge.stageStartPressed(epoch+1, State::Closed), "previous chord not replayed");
        check(door.endRadar(true, true), "closed transfer eligible");
        check(eventually([&] { return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }), "second cut");
        bridge.requestStageHandoff();
        check(eventually([&] { return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }), "profile handoff fresh INHIBIT");
    }
    {
        HardwareBridge next(std::make_unique<StageWire>(board), Mode::ExhibitSerial, true, false, true, true);
        auto wrong = board.transfer;
        ++wrong.boot;
        check(!next.waitReady(200ms), "replacement cannot fabricate CLOSED");
        next.resumeStage(wrong);
        check(!next.waitReady(150ms), "wrong boot cannot recover");
        check(eventually([&] { next.resumeStage(board.transfer); return next.ready(); }), "replacement recovers one-use checkpoint");
        check(!next.stageStartPressed(1, State::Closed), "replacement waits for own start");
    }
    check(board.cuts >= 4 && board.moves == 2 && board.starts == 1, "gates preserve command count");
}

void integratedBridge()
{
    using Door = elevsafe::DoorSimulation;
    auto transport = std::make_unique<TimedLink>();
    auto& link = *transport;
    HardwareBridge bridge(std::move(transport), HardwareBridge::FeedbackMode::TimedVirtual);
    FeedbackDoor door(bridge);
    check(bridge.waitReady(std::chrono::seconds(2)), "integrated bridge identity, declaration and EnableDemo");
    auto poll = [&] { door.poll(Door::Clock::now()); };
    poll();
    check(door.state() == Door::State::Closed && door.dashboardState() == Door::State::Unknown,
          "estimated endpoint is private to feedback");
    auto permit = std::make_shared<std::atomic_bool>(false);
    const auto expires = Door::Clock::now() + std::chrono::seconds(2);
    check(!bridge.submitFeedback(Command::Open, Source::Remote, {}, {permit, expires}), "revoked request rejected");
    permit->store(true);
    check(!bridge.submitFeedback(Command::Open, Source::Remote, {}, {permit, Door::Clock::now()}),
          "expired request rejected");
    check(door.applyRemote(Door::Command::Open, {permit, expires}), "remote queued");
    const auto ticket = door.ticket().value();
    check(!door.takeAppliedCommand(), "submission cannot publish hardware applied");
    check(eventually([&] { poll(); return door.applied(ticket); }), "correlated output applied");
    check(door.takeAppliedCommand() == Door::Command::Open && !door.takeAppliedCommand(),
          "one applied event per ticket");
    check(eventually([&] { poll(); return door.state() == Door::State::Open && door.mode() == Door::Mode::Auto; }),
          "estimation ends motion without DONE");
    link.closeButton.store(true);
    check(eventually([&] {
        poll();
        const auto buttons = door.takeButtons();
        if (buttons.empty()) return false;
        check(buttons.size() == 1 && buttons.front() == Command::Close, "one event despite duplicate wire delivery");
        return door.apply(Door::Command::Close, Door::Clock::now());
    }), "physical event takes the local command path");
    check(eventually([&] { poll(); return door.takeAppliedCommand() == Door::Command::Close; }),
          "physical CLOSE output applied");
    link.stop.store(true);
    check(eventually([&] { poll(); return !bridge.ready() && door.dashboardState() == Door::State::Unknown; }),
          "STOP fences command admission and feedback");
    door.endRadar();
    check(eventually([&] { return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }),
          "Radar EOF fences device commands");
    poll();
    check(!door.apply(Door::Command::Close, Door::Clock::now()) &&
          door.dashboardState() == Door::State::Unknown, "no old state or command after Radar EOF");
}

void feedbackMotion()
{
    using Door = elevsafe::DoorSimulation;
    HardwareBridge bridge(std::make_unique<VirtualTransport>(), true);
    FeedbackDoor door(bridge);
    check(bridge.waitReady(std::chrono::seconds(2)), "feedback handshake");
    auto poll = [&] { door.poll(Door::Clock::now()); };
    poll();
    check(door.state() == Door::State::Closed, "feedback start state");
    check(door.apply(Door::Command::Open, Door::Clock::now()), "feedback OPEN submit");
    check(!door.takeAppliedCommand() && door.mode() == Door::Mode::Manual, "submit is not ACK");
    check(eventually([&] {
        poll();
        return door.state() == Door::State::Opening && door.takeAppliedCommand() == Door::Command::Open;
    }), "feedback OPEN acceptance");
    check(door.mode() == Door::Mode::Manual && !door.advanceMotion(Door::Clock::now()),
          "ACK is not completion");
    check(eventually([&] { poll(); return door.advanceMotion(Door::Clock::now()); }), "feedback OPEN DONE");
    check(door.mode() == Door::Mode::Auto && door.state() == Door::State::Open &&
        !door.takeAppliedCommand(), "DONE restores AUTO without second event");
    const auto before = bridge.drainFeedback().status;
    door.endRadar();
    poll();
    const auto after = bridge.drainFeedback().status;
    check(before && after && before->session == after->session && door.state() == Door::State::Open,
          "Radar reconnect preserved device session");
    check(door.apply(Door::Command::Hold, Door::Clock::now()), "manual HOLD");
    check(eventually([&] { poll(); return door.takeAppliedCommand() == Door::Command::Hold; }), "HOLD ACK");
    check(door.mode() == Door::Mode::Manual && !door.applyAuto(Door::Command::Close, Door::Clock::now()),
          "manual HOLD blocks AUTO");
    check(door.apply(Door::Command::Close, Door::Clock::now()), "manual CLOSE");
    check(eventually([&] { poll(); return door.advanceMotion(Door::Clock::now()); }), "feedback CLOSE DONE");
    check(door.state() == Door::State::Closed && door.mode() == Door::Mode::Auto, "close endpoint");

    HardwareBridge::Feedback snapshot;
    snapshot.connected = snapshot.ready = true;
    snapshot.observed = Door::Clock::now();
    snapshot.status = Message{Type::Status, 1, 2};
    snapshot.status->state = State::Open;
    check(FeedbackDoor::map(snapshot, snapshot.observed) == Door::State::Unknown, "missing limit");
    snapshot.status->opened = true;
    check(FeedbackDoor::map(snapshot, snapshot.observed) == Door::State::Open, "valid limit");
    check(FeedbackDoor::map(snapshot, snapshot.observed + std::chrono::seconds(1)) == Door::State::Unknown,
          "stale feedback");
    snapshot.status->closed = true;
    check(FeedbackDoor::map(snapshot, snapshot.observed) == Door::State::Unknown, "contradictory limits");
}

void feedbackSafety()
{
    using Door = elevsafe::DoorSimulation;
    HardwareBridge bridge(std::make_unique<VirtualTransport>(), true);
    FeedbackDoor door(bridge);
    check(bridge.waitReady(std::chrono::seconds(2)), "safety handshake");
    auto poll = [&] { door.poll(Door::Clock::now()); };
    poll();
    check(door.applyAuto(Door::Command::Open, Door::Clock::now()), "auto OPEN");
    check(eventually([&] { poll(); return door.advanceMotion(Door::Clock::now()); }), "auto OPEN DONE");
    check(door.applyAuto(Door::Command::Close, Door::Clock::now()), "auto CLOSE");
    check(eventually([&] { poll(); return door.state() == Door::State::Closing && door.autoClosing(); }),
          "correlated automatic CLOSE");
    check(door.applyAuto(Door::Command::Hold, Door::Clock::now()), "safety HOLD preempts CLOSE");
    check(eventually([&] { poll(); return door.takeAppliedCommand() == Door::Command::Hold; }), "safety ACK");
    check(eventually([&] { poll(); return door.state() == Door::State::Open; }), "safety reopened");
    check(!door.advanceMotion(Door::Clock::now()), "cancelled CLOSE did not complete");
}
void protocolProtection()
{
    for (const auto device : {Device::Virtual, Device::NucleoG474RE, Device::Esp32Wroom32E})
    {
        for (bool pwm : {false, true})
        {
            std::vector<Message> messages;
            Controller controller(1, {}, [](void* ctx, const Message& m) {
                static_cast<std::vector<Message>*>(ctx)->push_back(m);
            }, &messages, device != Device::Virtual, device, pwm);
            controller.sample(0, {false, true});
            controller.sample(30, {false, true});
            controller.receive(31, {Type::Hello, 1, 2});
            controller.receive(32, {Type::Identify, 1, 2});
            auto record = encode(messages.back());
            auto identity = decode(record.view().substr(0, record.size - 1));
            check(identity && identity->device == device && identity->firmware == 0x000200 &&
                bool(identity->flags & PwmBuild) == pwm, "device identity");
            if (device != Device::Virtual)
                check(!(identity->flags & MotionReady), "board starts locked");
            controller.recover();
            controller.receive(33, {Type::Identify, 1, 2});
            check(bool(messages.back().flags & MotionReady) == (pwm || device == Device::Virtual),
                  "ready follows capability and recovery");
            controller.receive(34, {Type::Command, 1, 2, 1, Command::Open, Source::Local});
            check(controller.output().drive == Drive::Open, "test motion");
            controller.receive(35, {Type::Inhibit, 1, 3, 2});
            check(controller.output().drive == Drive::Open, "stale session cannot inhibit");
            controller.receive(36, {Type::Inhibit, 1, 2, 2});
            check(controller.output().drive == Drive::Off && messages.back().type == Type::Inhibited &&
                messages.back().id == 2 && (messages.back().flags & InhibitLatched) &&
                !(messages.back().flags & (OutputAllowed | MotionReady)), "confirmed inhibit");
            controller.receive(37, {Type::Inhibit, 1, 2, 2});
            check(messages.back().type == Type::Inhibited, "duplicate confirmation");
            controller.receive(38, {Type::Command, 1, 2, 3, Command::Close, Source::Local});
            check(controller.output().drive == Drive::Off && messages.back().type == Type::Fault, "inhibit rejects motion");
            controller.recover();
            controller.receive(39, {Type::Inhibit, 1, 2, 2});
            controller.receive(40, {Type::Identify, 1, 2});
            check(!(messages.back().flags & InhibitLatched), "old protection replay ignored after local recovery");
        }
    }
    for (const bool reverse : {false, true})
    {
        Rig rig;
        rig.send(Type::Command, 1, Command::Open);
        rig.advance(1100);
        rig.send(Type::Command, 2, Command::Close);
        rig.advance(200);
        if (reverse) rig.send(Type::Command, 3, Command::Hold);
        rig.send(Type::Inhibit, 4);
        rig.advance(1200);
        check(rig.seen(Type::Inhibited, 4, State::Fault) && rig.transport.positionPermille() > 0,
              "inhibit cancels closing or HOLD reversal");
        check(!rig.seen(Type::Done, 2, State::Closed), "no CLOSE DONE after inhibit");
    }
    Rig stopped;
    stopped.transport.injection.stop = true;
    stopped.advance(30);
    stopped.send(Type::Inhibit, 1);
    check(stopped.rows.back().type == Type::Inhibited && stopped.rows.back().stopped,
          "inhibit preserves physical STOP");

    Message widest{Type::Identity, UINT32_MAX, UINT32_MAX, UINT32_MAX};
    widest.active = UINT32_MAX;
    widest.firmware = 0xffffff;
    widest.flags = 63;
    widest.device = Device::Esp32Wroom32E;
    const auto line = encode(widest);
    check(line.size <= maxLine + 1 && decode(line.view().substr(0, line.size - 1)).has_value(),
          "v2 length and round trip");
    widest.device = static_cast<Device>(4);
    const auto unsupported = encode(widest);
    check(!decode(unsupported.view().substr(0, unsupported.size - 1)), "unsupported device ID");
}
class NoProtectionReply final : public Transport
{
public:
    explicit NoProtectionReply(bool failWrite) : failWrite_(failWrite) {}
    void open(Millis now) override { device_.open(now); }
    void close() noexcept override { device_.close(); }
    void write(std::string_view bytes, Millis now) override
    {
        const auto msg = decode(bytes.substr(0, bytes.size() - 1));
        if (failWrite_ && msg && msg->type == Type::Inhibit)
            throw std::runtime_error("injected INHIBIT write failure");
        device_.write(bytes, now);
    }
    std::size_t read(std::span<char> bytes, Millis now) override
    {
        const auto n = device_.read(bytes, now);
        const auto msg = n ? decode({bytes.data(), n - 1}) : std::nullopt;
        return msg && msg->type == Type::Inhibited ? 0 : n;
    }
private:
    VirtualTransport device_;
    bool failWrite_;
};

void unconfirmedProtection()
{
    for (const bool failWrite : {false, true})
    {
        HardwareBridge bridge(std::make_unique<NoProtectionReply>(failWrite), true);
        check(bridge.waitReady(std::chrono::seconds(2)), "protection test ready");
        bridge.requestInhibit();
        check(eventually([&] {
            return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Unconfirmed;
        }), "no false confirmation");
        check(!bridge.submitFeedback(Command::Open, Source::Local), "unconfirmed protection blocks motion");
    }
}

void bridgeProtection()
{
    HardwareBridge bridge(std::make_unique<VirtualTransport>(), true);
    check(bridge.waitReady(std::chrono::seconds(2)), "protection handshake");
    check(bridge.submitFeedback(Command::Open, Source::Local).has_value(), "submit before protection");
    check(eventually([&]{
        const auto f = bridge.drainFeedback();
        return f.status && f.status->state == State::Opening;
    }), "motion visible");
    bridge.requestInhibit();
    check(!bridge.submitFeedback(Command::Close, Source::Local), "protection fences ingress");
    check(eventually([&]{ return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }),
          "worker confirmation");
    const auto first = bridge.drainFeedback().identity->id;
    bridge.requestInhibit(true);
    check(eventually([&]{
        const auto feedback = bridge.drainFeedback();
        return feedback.inhibit == HardwareBridge::InhibitState::Confirmed && feedback.identity &&
            feedback.identity->id > first;
    }), "managed shutdown gets a fresh INHIBIT response even while already inhibited");
}
enum class Scenario { Replace, HoldFailure, Shutdown, BadReply, LinkLoss, Reboot, Diagnostic, Legacy, OldExhibit, Serial202, SerialFollow };
struct WireCounts
{
    std::atomic<unsigned> close{}, hold{}, command{}, late{}, lateRead{}, inhibit{}, replies{}, opens{}, closes{};
    std::atomic<bool> injectLate{}, armedFollow{};
    std::atomic<Id> oldSession{}, oldCommand{};
};
class CompoundLink final : public Transport
{
public:
    CompoundLink(Scenario scenario, WireCounts& counts) : scenario_(scenario), counts_(counts) {}
    void open(Millis) override
    {
        ++counts_.opens;
        queue({Type::Hello, scenario_ == Scenario::Reboot ? Id{8} : Id{7}});
    }
    void close() noexcept override { ++counts_.closes; }
    void write(std::string_view bytes, Millis) override
    {
        const auto packet = decode(bytes.substr(0, bytes.size() - 1));
        check(packet.has_value(), "wire request malformed");
        const auto& m = *packet;
        if (m.type == Type::Hello || m.type == Type::Ping)
        {
            Message status{Type::Status, m.boot, m.session};
            if (scenario_ == Scenario::OldExhibit || serial()) identify(status);
            if (scenario_ == Scenario::Reboot)
            {
                status.state = State::Fault;
                status.fault = true;
                status.reason = Reason::Blocked;
            }
            queue(status);
            if (scenario_ == Scenario::Reboot && m.type == Type::Hello)
            {
                original_ = Message{Type::Command, 7, counts_.oldSession, counts_.oldCommand,
                                    Command::Close, Source::Auto};
                late();
            }
        }
        if (m.type == Type::Identify && scenario_ != Scenario::Legacy)
        {
            Message identity{Type::Identity, m.boot, m.session};
            identify(identity);
            if (scenario_ != Scenario::Reboot) identity.flags |= MotionReady | Recovered;
            if (scenario_ == Scenario::Diagnostic) identity.flags |= OutputAllowed;
            queue(identity);
        }
        if (m.type == Type::EnableDemo && serial())
        {
            counts_.armedFollow = (m.flags & ArmMeasuredFollow) != 0;
            enabled_ = true;
        }
        if (m.type == Type::Command)
        {
            if (scenario_ == Scenario::SerialFollow) check(m.source == Source::MeasuredFollow, "physical follow uses distinct wire source");
            ++counts_.command;
            auto response = m;
            response.type = Type::Ack;
            if (m.command == Command::Close)
            {
                original_ = m;
                counts_.oldSession = m.session;
                counts_.oldCommand = m.id;
                ++counts_.close;
                return; // Withhold ACK until the safety replacement has been sent.
            }
            if (m.command == Command::Hold)
            {
                ++counts_.hold;
                if (scenario_ == Scenario::HoldFailure)
                {
                    response.type = Type::Fault;
                    response.reason = Reason::Blocked;
                    queue(response);
                    return;
                }
                response.state = State::Held;
            }
            queue(response);
        }
        if (m.type == Type::Inhibit)
        {
            const auto attempt = ++counts_.inhibit;
            firstInhibit_ = firstInhibit_ ? firstInhibit_ : m.id;
            check(m.id == firstInhibit_, "INHIBIT retry changed sequence");
            if (scenario_ == Scenario::LinkLoss)
                throw std::runtime_error("injected loss while sending INHIBIT");
            if (scenario_ == Scenario::Shutdown || scenario_ == Scenario::BadReply)
            {
                if (attempt == 1) return;
            }
            if (scenario_ == Scenario::HoldFailure) late();
            auto reply = m;
            reply.type = Type::Inhibited;
            identify(reply);
            reply.flags |= InhibitLatched;
            if (scenario_ == Scenario::BadReply) reply.flags |= OutputAllowed;
            queue(reply);
        }
    }
    std::size_t read(std::span<char> bytes, Millis) override
    {
        if (counts_.injectLate.exchange(false)) late();
        if (replies_.empty()) return 0;
        auto message = replies_.front();
        replies_.pop_front();
        if (message.type == Type::Inhibited) ++counts_.replies;
        if (scenario_ == Scenario::Reboot && message.boot == 7) ++counts_.lateRead;
        const auto line = encode(message);
        check(line.size <= bytes.size(), "wire reply too large");
        std::copy_n(line.data.begin(), line.size, bytes.begin());
        return line.size;
    }
private:
    void queue(Message m)
    {
        if (m.state == State::Unknown) m.state = State::Open;
        m.opened = !(m.flags & TimedEstimate) && (m.state == State::Open || m.state == State::Held);
        m.closed = !(m.flags & TimedEstimate) && m.state == State::Closed;
        replies_.push_back(m);
    }
    bool serial() const { return scenario_ == Scenario::Serial202 || scenario_ == Scenario::SerialFollow; }
    void identify(Message& m) const
    {
        m.device = scenario_ == Scenario::Diagnostic ? Device::NucleoG474RE : Device::Virtual;
        m.firmware = firmwareVersion;
        m.flags = CanInhibit | (scenario_ == Scenario::Diagnostic ? PwmBuild : 0u);
        if (serial())
        {
            m.device = Device::Esp32Wroom32E;
            m.firmware = scenario_ == Scenario::SerialFollow ? measuredFollowFirmwareVersion : exhibitFirmwareVersion;
            m.flags = CanInhibit | PwmBuild | TimedEstimate | IntegratedDemo | ExhibitDemo | Recovered;
            if (scenario_ == Scenario::SerialFollow) m.flags |= CanMeasuredFollow;
            if (m.type != Type::Inhibited)
            {
                m.state = State::Closed;
                if (enabled_) m.flags |= MotionReady | OutputAllowed;
            }
        }
        if (scenario_ == Scenario::OldExhibit)
        {
            m.firmware = 0x000201;
            m.flags |= TimedEstimate | IntegratedDemo | ExhibitDemo | Recovered | MotionReady | OutputAllowed;
        }
    }
    void late()
    {
        if (!original_) return;
        auto old = *original_;
        old.type = Type::Ack;
        old.state = State::Closing;
        old.active = old.id;
        queue(old);
        old.type = Type::Done;
        old.state = State::Closed;
        old.active = 0;
        queue(old);
        ++counts_.late;
    }
    Scenario scenario_;
    WireCounts& counts_;
    std::deque<Message> replies_;
    std::optional<Message> original_;
    Id firstInhibit_{};
    bool enabled_{};
};

void compoundProtection()
{
    using Door = elevsafe::DoorSimulation;
    for (auto scenario : {Scenario::Replace, Scenario::HoldFailure})
    {
        WireCounts counts;
        HardwareBridge bridge(std::make_unique<CompoundLink>(scenario, counts), true);
        check(bridge.waitReady(std::chrono::seconds(2)), "compound fixture ready");
        FeedbackDoor door(bridge);
        auto poll = [&] { door.poll(Door::Clock::now()); };
        poll();
        check(door.applyAuto(Door::Command::Close, Door::Clock::now()), "compound AUTO CLOSE");
        check(eventually([&] { return counts.close == 1; }), "CLOSE outstanding");
        if (scenario == Scenario::Replace)
        {
            for (unsigned i = 0; i < 16; ++i)
                check(bridge.submitFeedback(Command::Open, Source::Local).has_value(), "fill ordinary queue");
            check(!bridge.submitFeedback(Command::Open, Source::Local), "ordinary queue saturated");
        }
        check(door.applyAuto(Door::Command::Hold, Door::Clock::now()), "reserve replacement safety HOLD");
        check(eventually([&] { return counts.hold == 1; }), "HOLD dispatched despite missing CLOSE ACK");
        if (scenario == Scenario::Replace)
        {
            counts.injectLate = true;
            check(eventually([&] { return counts.late == 1; }), "late CLOSE replies injected");
            check(eventually([&] { poll(); return door.takeAppliedCommand() == Door::Command::Hold; }),
                "HOLD published");
            std::this_thread::sleep_for(std::chrono::milliseconds(280));
            poll();
            check(counts.close == 1 && !door.advanceMotion(Door::Clock::now()) &&
                !door.takeAppliedCommand(), "late CLOSE does not retry, finish or publish");
        }
        else
        {
            check(eventually([&] { poll(); return counts.replies == 1; }), "HOLD rejection sends INHIBIT");
            check(eventually([&] {
                return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed;
            }), "HOLD failure confirmed inhibited");
            poll();
            for (auto cmd : {Door::Command::Open, Door::Command::Close, Door::Command::Hold})
                check(!door.apply(cmd, Door::Clock::now()), "late DONE cannot re-enable submission");
            check(counts.late == 1 && counts.command == 2 && !door.advanceMotion(Door::Clock::now()) &&
                !door.takeAppliedCommand(), "no completion or application after inhibit");
        }
    }
    std::cout << "compound A/B passed\n";

    for (auto scenario : {Scenario::Shutdown, Scenario::BadReply})
    {
        WireCounts counts;
        auto bridge = std::make_unique<HardwareBridge>(std::make_unique<CompoundLink>(scenario, counts), true);
        check(bridge->waitReady(std::chrono::seconds(2)), "overflow fixture ready");
        for (unsigned i = 1; i <= 33; ++i)
        {
            check(bridge->submitFeedback(Command::Hold, Source::Local).has_value(), "queue result without drain");
            check(eventually([&] { return counts.hold == i; }), "result-producing command reached transport");
        }
        check(eventually([&] { return counts.inhibit == 1; }), "result overflow starts protection");
        check(!bridge->submitFeedback(Command::Close, Source::Local), "overflow fences new commands");
        if (scenario == Scenario::BadReply)
            check(eventually([&] {
                return bridge->drainFeedback().inhibit == HardwareBridge::InhibitState::Unconfirmed;
            }), "output-allowed response cannot confirm");
        bridge.reset();
        check(counts.inhibit == 2 && counts.replies == 1 && counts.command == 33 && counts.closes == 1,
              "shutdown waits for same-ID retry without sending more commands");
    }
    std::cout << "compound C passed\n";

    WireCounts counts;
    HardwareBridge bridge(std::make_unique<CompoundLink>(Scenario::LinkLoss, counts), true);
    check(bridge.waitReady(std::chrono::seconds(2)), "link loss fixture ready");
    check(bridge.submitFeedback(Command::Close, Source::Auto).has_value(), "CLOSE before link loss");
    check(eventually([&] { return counts.close == 1; }), "CLOSE before link loss on wire");
    bridge.requestInhibit();
    check(eventually([&] {
        return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Unconfirmed;
    }), "link loss cannot confirm");
    check(!bridge.submitFeedback(Command::Open, Source::Local) && counts.opens == 1,
          "Bridge does not reconnect and replay after unconfirmed protection");
    HardwareBridge restarted(std::make_unique<CompoundLink>(Scenario::Reboot, counts), true);
    check(eventually([&] {
        const auto f = restarted.drainFeedback();
        return counts.lateRead == 2 && f.status && f.status->boot == 8 && f.status->fault &&
            f.results.empty() && !f.ready;
    }), "new Bridge accepts fault status from boot 8 and fences older responses");
    check(!restarted.submitFeedback(Command::Open, Source::Local) && counts.command == 1,
          "new device session does not authorize OPEN before recovery");

    Rig device;
    device.send(Type::Command, 1, Command::Open);
    device.advance(100);
    device.send(Type::Inhibit, 2);
    device.transport.close();
    device.transport.open(device.now);
    device.read();
    ++device.session;
    device.send(Type::Hello);
    device.transport.reboot(device.now);
    device.read();
    device.boot = device.rows.back().boot;
    ++device.session;
    device.send(Type::Hello);
    device.send(Type::Command, 1, Command::Open);
    check(device.transport.starts() == 0, "reboot and new session cannot bypass explicit recovery");
    std::cout << "compound D passed\n";
}

void diagnostic()
{
    WireCounts counts;
    CompoundLink board(Scenario::Diagnostic, counts);
    std::ostringstream log;
    diagnoseDevice(board, 11, log);
    check(log.str().find("WARNING PWM ON") != std::string::npos &&
          log.str().find("INHIBITED confirmed") != std::string::npos &&
          counts.command == 0 && counts.inhibit == 1 && counts.closes == 1,
          "diagnostics never sends motion to detected PWM board");
    VirtualTransport virtualDevice;
    std::ostringstream virtualLog;
    diagnoseDevice(virtualDevice, 12, virtualLog);
    check(virtualLog.str().find("device=1 firmware=0.2.0") != std::string::npos &&
          virtualDevice.starts() == 0, "virtual diagnostics no motion");
    WireCounts legacyCounts;
    CompoundLink legacy(Scenario::Legacy, legacyCounts);
    try { diagnoseDevice(legacy, 13, virtualLog); }
    catch (const std::runtime_error& e)
    {
        check(std::string_view(e.what()) == "HELLO/STATUS/IDENTITY incomplete" &&
              legacyCounts.inhibit == 0 && legacyCounts.command == 0 && legacyCounts.closes == 1,
              "legacy diagnostics fails closed and closes transport");
        return;
    }
    throw std::runtime_error("legacy device accepted as v2");
}

void exhibitButtons()
{
    Rig rig({.integratedDemo = true, .estimatedTravel = 500, .exhibitDemo = true});
    check(rig.transport.declareInitialPosition(Drive::Close), "exhibit starts with a declared endpoint");
    rig.send(Type::Identify);
    check((rig.rows.back().flags & ExhibitDemo) != 0, "exhibit advertises a distinct mode");
    rig.send(Type::EnableDemo);
    rig.advance(50);
    rig.rows.clear();

    rig.buttons(true, true);
    rig.advance(990);
    std::vector<Command> events;
    auto collect = [&] {
        events.clear();
        for (const auto& row : rig.rows)
            if (row.type == Type::Button) events.push_back(row.command);
        return events;
    };
    check(collect() == std::vector{Command::Open}, "simultaneous press emits only OPEN");
    rig.advance(4100);
    check(collect() == std::vector{Command::Open, Command::Hold}, "long OPEN emits HOLD once");
    rig.buttons(false, true);
    rig.advance(50);
    check(collect() == std::vector{Command::Open, Command::Hold, Command::None},
          "release does not replay a suppressed CLOSE");
    rig.buttons(false, false);
    rig.advance(50);
    rig.buttons(false, true);
    rig.advance(1100);
    check(collect() == std::vector{Command::Open, Command::Hold, Command::None, Command::Close},
          "new CLOSE emits once and the firmware never drives from button events");
    check(rig.transport.starts() == 0, "no motion without Backend authorization");
}

void exhibitVersion()
{
    const auto exercise = [](Millis closeTime, Id expected) {
        std::vector<Message> rows;
        Controller controller(9, {.integratedDemo = true, .estimatedTravel = 2680,
            .exhibitDemo = true, .estimatedCloseTravel = closeTime},
            [](void* ctx, const Message& msg) { static_cast<std::vector<Message>*>(ctx)->push_back(msg); },
            &rows, false, Device::Esp32Wroom32E, true);
        controller.sample(0, {});
        controller.sample(26, {});
        controller.receive(27, {Type::Hello, 9, 1});
        controller.receive(28, {Type::Identify, 9, 1});
        check(rows.back().type == Type::Identity && rows.back().firmware == expected &&
              !(rows.back().flags & MotionReady), "versioned exhibit starts inhibited");
        check(controller.declareInitialPosition(Drive::Close), "declare endpoint without driving");
        controller.receive(29, {Type::Command, 9, 1, 1, Command::Open, Source::Local});
        check(controller.output().drive == Drive::Off, "no motion before version-gated host enable");
        controller.receive(30, {Type::EnableDemo, 9, 1});
        const auto statusWire = encode(controller.status());
        const auto status = decode(statusWire.view().substr(0, statusWire.size - 1));
        check(status && status->firmware == expected && !(status->flags & CanMeasuredFollow),
              "legacy STATUS matches IDENTITY version without measured follow");
        controller.receive(31, {Type::Command, 9, 1, 2, Command::Open, Source::Auto});
        check(controller.output().drive == Drive::Off && rows.back().reason == Reason::Blocked,
              "physical AUTO OPEN remains blocked");
        controller.receive(32, {Type::Command, 9, 1, 3, Command::Open, Source::InitialSync});
        check(controller.output().drive == Drive::Off && rows.back().reason == Reason::Blocked,
              "ordinary Exhibit enable cannot grant initial sync");
    };
    exercise(0, firmwareVersion);
    exercise(elevsafe::door_timing::closeMs, exhibitFirmwareVersion);
    check(exhibitFirmwareVersion != 0x000201, "Stage 23 host rejects the Stage 24 identity");
    WireCounts counts;
    HardwareBridge bridge(std::make_unique<CompoundLink>(Scenario::OldExhibit, counts),
        HardwareBridge::FeedbackMode::ExhibitVirtual, true);
    check(eventually([&] {
        const auto feedback = bridge.drainFeedback();
        return feedback.identity && feedback.identity->firmware == 0x000201;
    }), "Stage 24 observed a Stage 23 IDENTITY");
    check(!bridge.ready() && !bridge.submitFeedback(Command::Open, Source::InitialSync, {}) &&
        counts.command == 0, "version mismatch prevents Stage 24 motion");
}

void exhibitRamp()
{
    using namespace elevsafe::door_timing;
    static unsigned width;
    esp32::Servo servo([](unsigned pulse) { width = pulse; return true; },
                       {exhibitOpenUs, exhibitClosedUs, openMs, closeMs});
    servo.reference(Drive::Close);
    check(servo.service(100, Drive::Open) && width == 1000, "Stage 22 starts at declared CLOSED");
    check(servo.service(1440, Drive::Open) && width == 1750, "delayed tick uses elapsed time");
    check(servo.service(2780, Drive::Open) && width == 2500, "opens in 2680ms");
    check(!servo.targetSettled(2819) && servo.targetSettled(2820), "final pulse settles");
    check(servo.service(2929, Drive::Open) && width == 2500, "OPEN dwell keeps the target pulse");
    check(servo.service(2930, Drive::Close) && width == 2500, "close starts without dropping OPEN PWM");
    check(servo.service(4105, Drive::Close) && width == 1750, "2350ms closing midpoint");
    check(servo.service(5280, Drive::Close) && width == 1000, "closes in 2350ms");
    check(servo.service(5320, Drive::Off) && width == 0, "endpoint PWM can be stopped");
    check(servo.service(5420, Drive::Open) && width == 1000, "second open from reference");
    check(servo.service(6760, Drive::Open) && width == 1750, "opening midpoint before reversal");
    check(servo.service(6761, Drive::Close) && width == 0, "mid-travel reversal guard");
    check(servo.service(6860, Drive::Close) && width == 0, "reversal guard lasts 100ms");
    check(servo.service(6861, Drive::Close) && width == 1750, "reversal starts from current pulse");
    check(servo.service(9210, Drive::Close) && width > 1000, "partial reversal uses full time");
    check(servo.service(9211, Drive::Close) && width == 1000, "partial reversal reaches exact endpoint");
}

void exhibitDwell()
{
    using namespace std::chrono_literals;
    using elevsafe::DoorSimulation;
    using enum DoorSimulation::Command;
    ExhibitDoorCycle cycle;
    const auto start = DoorSimulation::Time{};
    check(!cycle.closeDue(start + 10s, true), "no autonomous close from a declared endpoint");
    check(cycle.button(Command::Open) == Open, "short OPEN");
    cycle.applied(Open);
    check(!cycle.closeDue(start + 8s, true), "no close while OPEN is down");
    check(cycle.button(Command::Hold) == Hold, "HOLD follows an admitted press");
    check(!cycle.button(Command::None), "release emits no immediate command");
    check(!cycle.closeDue(start + 9s, true) && !cycle.closeDue(start + 12999ms, true) &&
          cycle.closeDue(start + 13s, true), "release starts a fresh four-second dwell");

    cycle.button(Command::Open);
    cycle.button(Command::None);
    check(cycle.closeDue(start + 14s, true), "duplicate short OPEN preserves dwell");
    cycle.remoteApplied(Hold);
    cycle.button(Command::Open);
    cycle.button(Command::None);
    check(cycle.blocks(Close) && !cycle.closeDue(start + 100s, true), "physical release leaves remote HOLD");
    cycle.observeSafety(true, false);
    check(!cycle.button(Command::Close), "C HOLD vetoes an explicit local CLOSE after ownership is released");
    cycle.observeSafety(false, true);
    check(cycle.button(Command::Close) == Close, "fresh local CLOSE can replace a departed operator's HOLD");
    check(cycle.blocks(Close), "a raw button request leaves the retained HOLD intact");
    cycle.physicalApplied(Close);
    check(!cycle.blocks(Close) && !cycle.closeDue(start + 100s, true), "accepted local CLOSE ends the retained hold cycle");
    cycle.button(Command::Open);
    cycle.remoteApplied(Close);
    check(!cycle.button(Command::Hold) && !cycle.closeDue(start + 100s, true),
          "remote CLOSE overrides physical OPEN/HOLD and release cannot replay it");
    cycle.remoteApplied(Open);
    cycle.observeSafety(true, false);
    check(cycle.blocks(Close), "C hold blocks closing");
    cycle.observeSafety(false, false);
    check(cycle.blocks(Close), "unknown observation keeps C hold");
    cycle.observeSafety(false, true);
    check(!cycle.closeDue(start + 101s, true, false) && !cycle.closeDue(start + 105s, false) &&
          cycle.closeDue(start + 106s, true), "fresh C CLOSE skips normal dwell");
    cycle.remoteApplied(Hold);
    check(!cycle.closeDue(start + 110s, true), "C CLOSE does not override remote HOLD");
    cycle.remoteApplied(Open);
    cycle.applied(Close);
    cycle.remoteApplied(Open);
    check(!cycle.closeDue(start + 111s, true) && !cycle.closeDue(start + 115s, false) &&
          !cycle.closeDue(start + 116s, true) && cycle.closeDue(start + 120s, true),
          "stale observations cancel and restart normal dwell");
    cycle.reset();
    check(!cycle.button(Command::Hold) && !cycle.closeDue(start + 120s, true),
          "new device readiness does not replay previous requests");
    cycle.backendApplied(Hold);
    check(cycle.blocks(Close) && !cycle.closeDue(start + 130s, true), "Backend HOLD blocks timed closing");
    check(!cycle.blocksBackendCommand(Close), "explicit Backend CLOSE can end its own HOLD");
    cycle.observeSafety(true, false);
    check(cycle.blocksBackendCommand(Close), "C HOLD vetoes the explicit Backend CLOSE");
    cycle.observeSafety(false, true);
    cycle.button(Command::Open);
    check(cycle.blocksBackendCommand(Close), "physical OPEN vetoes the explicit Backend CLOSE");
    cycle.remoteApplied(Hold);
    check(cycle.blocksBackendCommand(Close), "remote HOLD vetoes the explicit Backend CLOSE");
}

void exhibitInitialSync()
{
    using Sync = ExhibitInitialSync;
    using R = Sync::RadarState;
    using D = Sync::Door;
    const auto next = [](Sync& sync, D::State state, bool mayClose = true,
                          bool applied = true, bool finished = false) {
        return sync.next(state, true, mayClose, true, applied, finished);
    };
    Sync closed(true);
    closed.observe(R::UNKNOWN);
    closed.observe(R::CLOSED);
    check(!next(closed, D::State::Closed) && closed.phase() == Sync::Phase::Complete,
          "observed CLOSED at the declared endpoint needs no motion");
    closed.observe(R::OPENING);
    check(!next(closed, D::State::Closed), "a completed replay cannot resync");

    Sync managed(true, false, true);
    managed.observe(R::CLOSED);
    managed.observe(R::OPENING);
    check(!next(managed, D::State::Closed), "managed replay ignores an unconfirmed opening");
    managed.observe(R::CLOSING);
    check(!next(managed, D::State::Closed), "managed replay ignores a reversal without an endpoint");
    managed.observe(R::CLOSED);
    check(!next(managed, D::State::Closed) && managed.phase() == Sync::Phase::Complete,
          "return to CLOSED after a provisional movement never actuates");
    Sync confirmed(true, false, true);
    confirmed.observe(R::OPENING);
    confirmed.observe(R::OPEN);
    const auto managedOpen = next(confirmed, D::State::Closed);
    check(managedOpen && managedOpen->command == D::Command::Open && managedOpen->fast,
          "managed replay uses the fast profile for a confirmed endpoint");

    Sync opening(true);
    for (int i = 0; i < 4; ++i) opening.observe(R::OPEN);
    check(!next(opening, D::State::Closed), "a static first OPEN may be a seed");
    opening.observe(R::OPENING);
    auto request = next(opening, D::State::Closed);
    check(request && request->command == D::Command::Open && !request->fast, "motion starts at normal speed");
    opening.submitted(*request, 41);
    check(!next(opening, D::State::Opening), "same direction does not restart");
    opening.observe(R::OPEN);
    check(!next(opening, D::State::Opening, true, false), "wait for output application before profiling");
    request = next(opening, D::State::Opening);
    check(request && request->fast, "observed endpoint requests faster remainder");
    opening.submitted(*request, 42);
    check(!next(opening, D::State::Open) && opening.moving(), "STATUS and an old ticket do not complete sync");
    check(!next(opening, D::State::Open, true, true, true) && opening.phase() == Sync::Phase::Complete,
          "matching estimated endpoint completes sync");

    Sync closing(true);
    closing.observe(R::UNKNOWN);
    check(!next(closing, D::State::Open), "UNKNOWN cannot move");
    closing.observe(R::CLOSING);
    check(!next(closing, D::State::Open, false), "danger blocks closing");
    request = next(closing, D::State::Open);
    check(request && request->command == D::Command::Close && !request->fast, "normal closing starts");
    closing.submitted(*request, 43);
    closing.observe(R::CLOSED);
    check(!closing.next(D::State::Closing, false, true, true, true, false), "stale radar cannot profile");
    check(!next(closing, D::State::Closing, false), "danger blocks even a faster CLOSE");
    request = next(closing, D::State::Closing);
    check(request && request->fast, "confirmed CLOSED profiles the remainder");
    closing.submitted(*request, 44);
    closing.observe(R::OPENING);
    request = next(closing, D::State::Closing);
    check(request && request->command == D::Command::Open && !request->fast, "new motion direction may reverse");
    closing.cancel();
    check(!next(closing, D::State::Closing) && closing.phase() == Sync::Phase::Cancelled,
          "cancel is final for this replay");

    Sync view(true, true);
    view.observe(R::CLOSED);
    check(!next(view, D::State::Closed) && view.phase() == Sync::Phase::Complete,
          "first complete view estimate is real observation rather than a motion seed");

    Sync direct(true), disabled(false);
    for (auto* sync : {&direct, &disabled})
    {
        sync->observe(R::UNKNOWN);
        sync->observe(R::OPEN);
    }
    request = next(direct, D::State::Closed);
    check(request && request->fast && request->command == D::Command::Open, "observed OPEN starts with fast profile");
    check(!next(disabled, D::State::Closed), "plain Exhibit is unchanged");
}

void exhibitPhysicalTakeover()
{
    using Door = elevsafe::DoorSimulation;
    auto transport = std::make_unique<TimedLink>(Settings{
        .integratedDemo = true, .estimatedTravel = 500, .exhibitDemo = true, .estimatedCloseTravel = 400});
    auto& link = *transport;
    HardwareBridge bridge(std::move(transport), HardwareBridge::FeedbackMode::ExhibitVirtual, true);
    FeedbackDoor door(bridge);
    check(bridge.waitReady(std::chrono::seconds(2)), "sync device admission");
    auto poll = [&] { door.poll(Door::Clock::now()); };
    poll();
    check(door.applyInitialSync(Door::Command::Open, false), "initial opening queued");
    const auto sync = *door.ticket();
    check(eventually([&] { poll(); return door.applied(sync); }), "sync opening applied");
    link.closeButton.store(true);
    check(eventually([&] {
        poll();
        const auto buttons = door.takeButtons();
        if (buttons.empty()) return false;
        check(buttons.front() == Command::Close, "physical CLOSE arrived during sync");
        return door.apply(Door::Command::Close, Door::Clock::now());
    }), "physical CLOSE replaces sync");
    const auto manual = *door.ticket();
    check(manual != sync && eventually([&] { poll(); return door.estimated(manual); }),
          "manual replacement gets its own estimate");
    check(!door.estimated(sync) && door.state() == Door::State::Closed,
          "the superseded sync estimate cannot overwrite manual position");
    bridge.disarmInitialSync();
    check(!bridge.submitFeedback(Command::Open, Source::InitialSync, {}), "closed one-shot cannot queue another sync");
}

void exhibitReplayDeclaration()
{
    using Sync = ExhibitInitialSync;
    using Door = Sync::Door;
    auto transport = std::make_unique<TimedLink>(Settings{
        .integratedDemo = true, .estimatedTravel = 500, .exhibitDemo = true, .estimatedCloseTravel = 400});
    auto& link = *transport;
    HardwareBridge bridge(std::move(transport), HardwareBridge::FeedbackMode::ExhibitVirtual, true);
    FeedbackDoor door(bridge);
    check(bridge.waitReady(std::chrono::seconds(2)), "initial device declaration");
    const auto estimate = [&] {
        const auto ticket = *door.ticket();
        return eventually([&] { door.poll(Door::Clock::now()); return door.estimated(ticket); });
    };
    const auto replayCycle = [&] {
        door.poll(Door::Clock::now());
        Sync sync(true);
        sync.observe(Sync::RadarState::UNKNOWN);
        check(!sync.next(door.state(), true, true, false, false, false), "UNKNOWN keeps CLOSED");
        sync.observe(Sync::RadarState::OPEN);
        const auto request = sync.next(door.state(), true, true, false, false, false);
        check(request && door.applyInitialSync(request->command, request->fast), "new observed OPEN accepted");
        sync.submitted(*request, *door.ticket());
        check(estimate(), "sync reached OPEN");
        check(!sync.next(door.state(), true, true, false, true, true) &&
            sync.phase() == Sync::Phase::Complete, "this replay finished");
        check(!bridge.prepareReplayDeclaration(), "OPEN cannot be redeclared CLOSED");
        bridge.disarmInitialSync();
        check(door.apply(Door::Command::Close, Door::Clock::now()) && estimate(),
            "normal close still works after sync");
        check(eventually([&] {
            const auto snapshot = bridge.drainFeedback();
            return snapshot.ready && snapshot.status && !snapshot.status->active &&
                snapshot.status->state == State::Closed;
        }), "wait for confirmed CLOSED status before ending the replay");
    };
    const auto inhibited = [&] {
        return eventually([&] { return bridge.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; });
    };
    replayCycle();
    check(door.endRadar(true) && inhibited(), "replay boundary uses existing INHIBIT");
    check(!bridge.ready() && !bridge.submitFeedback(Command::Open, Source::InitialSync, {}),
          "TCP end alone cannot arm or move a device");
    link.declareClosed = true;
    check(bridge.waitReady(std::chrono::seconds(2)), "local CLOSED declaration restores readiness");
    check(bridge.takeReplayDeclaration() && !bridge.takeReplayDeclaration(),
          "new replay consumes local declaration once");
    replayCycle();
    check(door.endRadar(true) && inhibited(), "next boundary again inhibits output");
    check(!bridge.takeReplayDeclaration(), "a new stream without declaration consumes no permission");
    link.declareClosed = true;
    check(bridge.waitReady(std::chrono::seconds(2)) && !bridge.takeReplayDeclaration() &&
          !bridge.submitFeedback(Command::Open, Source::InitialSync, {}),
          "a late declaration restores normal readiness only");
}

void exhibitSyncProtocol()
{
    using namespace elevsafe::door_timing;
    Rig rig({.integratedDemo = true, .estimatedTravel = openMs, .exhibitDemo = true,
             .estimatedCloseTravel = closeMs, .syncOpenTravel = initialSyncOpenMs,
             .syncCloseTravel = initialSyncCloseMs});
    check(rig.transport.declareInitialPosition(Drive::Close), "closed position declared");
    rig.send(Type::Command, 1, Command::Open, Source::InitialSync);
    check(rig.transport.starts() == 0, "sync requires explicitly armed session");
    Message enable{Type::EnableDemo, rig.boot, rig.session};
    enable.flags = ArmInitialSync;
    const auto arm = encode(enable);
    const auto decoded = decode(arm.view().substr(0, arm.size - 1));
    check(decoded && decoded->flags == ArmInitialSync, "arm flag survives encoding");
    rig.transport.write(arm.view(), rig.now);
    rig.send(Type::Command, 2, Command::Open, Source::InitialSync);
    rig.advance(200);
    rig.send(Type::Command, 3, Command::Open, Source::InitialSyncFast);
    check(rig.transport.starts() == 1, "speed change never starts a second motion");
    rig.advance(initialSyncOpenMs - 10);
    check(!rig.seen(Type::Estimated, 3, State::Open), "not estimated before fast deadline");
    rig.advance(20);
    check(rig.seen(Type::Estimated, 3, State::Open) && !rig.seen(Type::Estimated, 2, State::Open),
          "only the newest sync ID completes");
    rig.send(Type::Command, 4, Command::Open, Source::InitialSyncFast);
    check(rig.seen(Type::Estimated, 4, State::Open) && rig.transport.starts() == 1,
          "prototype handles endpoint arriving concurrently with profile change");
    rig.send(Type::Command, 5, Command::Close, Source::Local);
    rig.advance(initialSyncCloseMs);
    check(!rig.seen(Type::Estimated, 5, State::Closed), "normal CLOSE retains its travel limit");
    rig.advance(closeMs - initialSyncCloseMs + 20);
    check(rig.seen(Type::Estimated, 5, State::Closed), "normal CLOSE reaches target");
    rig.send(Type::Command, 6, Command::Open, Source::InitialSyncFast);
    check(rig.transport.starts() == 2, "manual admission closes the sync window");

    Rig closing({.integratedDemo = true, .estimatedTravel = openMs, .exhibitDemo = true,
                 .estimatedCloseTravel = closeMs, .syncCloseTravel = initialSyncCloseMs});
    check(closing.transport.declareInitialPosition(Drive::Open), "open reference for initial CLOSE test");
    enable.boot = closing.boot;
    enable.session = closing.session;
    closing.transport.write(encode(enable).view(), closing.now);
    closing.send(Type::Command, 1, Command::Close, Source::InitialSyncFast);
    closing.advance(initialSyncCloseMs - 10);
    check(!closing.seen(Type::Estimated, 1, State::Closed), "fast CLOSE respects its travel time");
    closing.advance(20);
    check(closing.seen(Type::Estimated, 1, State::Closed), "fast CLOSE ends within the existing ACK/estimate budget");

    static unsigned position;
    esp32::Servo servo([](unsigned pulse) { position = pulse; return true; },
                      {exhibitOpenUs, exhibitClosedUs, openMs, closeMs});
    servo.reference(Drive::Close);
    servo.service(0, Drive::Open, openMs);
    servo.service(500, Drive::Open, openMs);
    const unsigned last = position;
    check(servo.service(520, Drive::Open, initialSyncOpenMs) && position == last,
          "profile change starts at the applied PWM");
    check(servo.service(520 + initialSyncOpenMs, Drive::Open, initialSyncOpenMs) && position == exhibitOpenUs,
          "faster interpolated ramp reaches the calibrated endpoint");
}

void bridge()
{

    HardwareBridge bridge(std::make_unique<VirtualTransport>());
    for (unsigned i = 0; i < 200 && !bridge.ready(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    check(bridge.ready(), "bridge handshake");
    bool full = false;
    for (unsigned i = 0; i < 100; ++i)
        if (!bridge.submit(Command::Open, Source::Local))
            full = true;
    check(full, "bounded queue");
}
} // namespace
void measuredFollowSerialBridge()
{
    using Mode = HardwareBridge::FeedbackMode;
    using Clock = elevsafe::DoorSimulation::Clock;
    using namespace std::chrono;
    WireCounts oldCounts;
    HardwareBridge incompatible(std::make_unique<CompoundLink>(Scenario::Serial202, oldCounts),
        Mode::ExhibitSerial, true, false, true);
    check(eventually([&] { return incompatible.incompatibleMeasuredFollow(); }), "old Exhibit identity cannot enable follow");
    check(!incompatible.ready() && oldCounts.command == 0 && !oldCounts.armedFollow, "old device stays unarmed");

    const auto authority = std::make_shared<std::atomic_bool>(true);
    for (const auto scenario : {Scenario::Serial202, Scenario::SerialFollow})
    {
        WireCounts counts;
        HardwareBridge baseline(std::make_unique<CompoundLink>(scenario, counts), Mode::ExhibitSerial, true);
        check(baseline.waitReady(seconds(2)) && !counts.armedFollow, "independent mode supports both firmware versions");
        check(!baseline.submitFeedback(Command::Open, Source::MeasuredFollow, {},
            {authority, Clock::now() + seconds(1), true}), "independent mode cannot submit the follow source");
    }

    WireCounts counts;
    HardwareBridge follow(std::make_unique<CompoundLink>(Scenario::SerialFollow, counts),
        Mode::ExhibitSerial, true, false, true);
    check(follow.waitReady(seconds(2)) && counts.armedFollow, "new Serial fixture accepts explicit follow enable");
    check(!follow.submitFeedback(Command::Open, Source::Auto, {}, {authority, Clock::now() + seconds(1), true}),
          "ordinary AUTO cannot borrow follow permission");
    check(!follow.submit(Command::Open, Source::MeasuredFollow), "legacy queue cannot accept a measured command");
    check(!follow.submitFeedback(Command::Open, Source::MeasuredFollow, {},
        {authority, Clock::now(), true}) && counts.command == 0, "invalid lease cannot queue");
    check(follow.submitFeedback(Command::Open, Source::MeasuredFollow, {},
        {authority, Clock::now() + seconds(1), true}).has_value(), "valid lease queues follow");
    check(eventually([&] { return counts.command == 1; }), "follow entered wire");
    authority->store(false);
    check(eventually([&] { return follow.drainFeedback().inhibit == HardwareBridge::InhibitState::Confirmed; }),
          "revoking an in-flight command confirms INHIBIT");
    check(counts.command == 1, "revoked command is not retried");
}

void measuredFollowSerial()
{
    std::vector<Message> rows;
    Controller board(9, {.integratedDemo = true, .estimatedTravel = 300,
        .exhibitDemo = true, .estimatedCloseTravel = 300, .measuredFollow = true},
        [](void* ctx, const Message& m) { static_cast<std::vector<Message>*>(ctx)->push_back(m); },
        &rows, false, Device::Esp32Wroom32E, true);
    const auto roundTrip = [](const Message& m) {
        const auto line = encode(m);
        return decode(line.view().substr(0, line.size - 1));
    };
    const auto send = [&](Millis now, Message m) {
        const auto decoded = roundTrip(m);
        check(decoded.has_value(), "new and legacy Serial frames round trip");
        board.receive(now, *decoded);
    };
    board.sample(0, {});
    board.sample(30, {});
    const auto checkVersionedResponse = [&](Type type, Id id, bool inhibited) {
        const auto reply = roundTrip(rows.back());
        check(reply && reply->type == type && reply->id == id && reply->boot == 9 && reply->session == 1 &&
              reply->device == Device::Esp32Wroom32E && reply->firmware == measuredFollowFirmwareVersion &&
              (reply->flags & CanMeasuredFollow) && bool(reply->flags & InhibitLatched) == inhibited,
              "Exhibit Serial response round trips with the same firmware, capability and session");
    };
    send(31, {Type::Hello, 9, 1});
    checkVersionedResponse(Type::Status, 0, false);
    send(32, {Type::Identify, 9, 1});
    checkVersionedResponse(Type::Identity, 0, false);
    auto identity = roundTrip(rows.back());
    check(identity && identity->firmware == measuredFollowFirmwareVersion &&
          (identity->flags & CanMeasuredFollow) && !(identity->flags & MotionReady), "new capability is not readiness");
    auto wrong = *identity;
    wrong.firmware = exhibitFirmwareVersion;
    check(!roundTrip(wrong), "capability requires matching firmware");
    check(board.declareInitialPosition(Drive::Close), "explicit physical CLOSED");
    send(33, {Type::EnableDemo, 9, 1});
    send(34, {Type::Command, 9, 1, 1, Command::Open, Source::MeasuredFollow});
    check(board.output().drive == Drive::Off && rows.back().reason == Reason::Blocked, "ordinary mode cannot follow");
    send(35, {Type::Inhibit, 9, 1, 2});
    checkVersionedResponse(Type::Inhibited, 2, true);
    send(35, {Type::Ping, 9, 1});
    checkVersionedResponse(Type::Status, 0, true);
    check(board.declareInitialPosition(Drive::Close), "redeclare after INHIBIT");
    Message enable{Type::EnableDemo, 9, 1};
    enable.flags = ArmInitialSync | ArmMeasuredFollow;
    send(36, enable);
    checkVersionedResponse(Type::Status, 0, false);
    send(37, {Type::Command, 9, 2, 3, Command::Open, Source::MeasuredFollow});
    check(board.output().drive == Drive::Off, "wrong Serial session rejected");
    send(38, {Type::Command, 9, 1, 3, Command::Open, Source::Auto});
    check(board.output().drive == Drive::Off && rows.back().reason == Reason::Blocked, "AUTO OPEN remains blocked");
    send(39, {Type::Command, 9, 1, 4, Command::Hold, Source::MeasuredFollow});
    check(board.output().drive == Drive::Off && rows.back().reason == Reason::Blocked, "follow does not accept HOLD");
    send(40, {Type::Command, 9, 1, 5, Command::Open, Source::InitialSync});
    board.timedDriveApplied(40, Drive::Open, false);
    board.timedDriveApplied(340, Drive::Open, true);
    const auto reach = [&](Millis now, Id id, Command cmd, Drive drive, State endpoint) {
        const Message move{Type::Command, 9, 1, id, cmd, Source::MeasuredFollow};
        send(now, move);
        const auto starts = board.starts();
        send(now + 1, move);
        check(board.starts() == starts, "duplicate request cannot restart measured motion");
        board.timedDriveApplied(now + 1, drive, false);
        board.timedDriveApplied(now + 301, drive, true);
        check(std::any_of(rows.begin(), rows.end(), [&](const Message& m) {
            return m.id == id && m.type == Type::Estimated && m.source == Source::MeasuredFollow && m.state == endpoint;
        }), "measured command reaches timed endpoint with matching source and ID");
    };
    reach(350, 6, Command::Close, Drive::Close, State::Closed);
    reach(660, 7, Command::Open, Drive::Open, State::Open);
    send(970, {Type::Command, 9, 1, 8, Command::Close, Source::MeasuredFollow});
    send(971, {Type::Inhibit, 9, 1, 9});
    check(rows.back().type == Type::Inhibited && board.output().drive == Drive::Off, "INHIBIT cuts measured motion");
    check(board.declareInitialPosition(Drive::Close), "new declaration does not grant follow");
    send(972, {Type::EnableDemo, 9, 1});
    send(973, {Type::Command, 9, 1, 10, Command::Open, Source::MeasuredFollow});
    check(board.output().drive == Drive::Off, "previous arm cannot leak across INHIBIT");
}

void measuredFollowLeaseRevocation()
{
    using namespace std::chrono;
    using Follow = ExhibitMeasuredFollow;
    using Clock = Follow::Clock;
    const auto path = std::filesystem::temp_directory_path() /
        ("elevsafe-follow-revocation-" + std::to_string(Clock::now().time_since_epoch().count()));
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code ec; std::filesystem::remove(path, ec); } } cleanup{path};
    Follow follow;
    std::uint64_t lastEpoch{};
    const auto write = [&](unsigned epoch, milliseconds ttl) {
        auto wall = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        std::ofstream(path) << epoch << ' ' << wall << ' ' << wall + ttl.count() << '\n';
    };
    const auto read = [&] {
        auto now = Clock::now();
        return follow.authorization(path, true, lastEpoch, now, now);
    };
    const auto acquire = [&] {
        write(41, 1500ms);
        auto authorization = read();
        check(authorization && authorization->valid(), "valid measured lease");
        return *authorization;
    };

    auto original = acquire();
    write(42, 1500ms);
    check(!read() && !original.current->load(), "epoch change revokes in-flight authority");
    original = acquire();
    write(41, 0ms);
    check(!read() && !original.current->load(), "expired lease revokes in-flight authority");
    original = acquire();
    std::filesystem::remove(path);
    check(!read() && !original.current->load(), "explicit removal revokes immediately");
    original = acquire();
    std::ofstream(path) << "41 invalid\n";
    check(!read() && !original.current->load(), "malformed lease revokes immediately");
#ifdef _WIN32
    const auto lock = [&] {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        check(h != INVALID_HANDLE_VALUE, "test sharing violation");
        return h;
    };
    original = acquire();
    std::jthread unlock([h = lock()] { std::this_thread::sleep_for(5ms); CloseHandle(h); });
    auto recovered = read();
    check(recovered && recovered->valid() && recovered->current == original.current,
          "brief sharing violation preserves active command after a verified reread");
    unlock.join();
    auto h = lock();
    auto denied = read();
    CloseHandle(h);
    check(!denied && !original.current->load(), "persistent sharing violation fails closed");
    original = acquire();
    h = lock();
    std::this_thread::sleep_for(1510ms);
    auto expired = read();
    CloseHandle(h);
    check(!expired && !original.current->load(), "sharing failure cannot carry expired authority");
#endif
}

void measuredFollowVirtual()
{
    using Follow = ExhibitMeasuredFollow;
    using Door = Follow::Door;
    using Mode = HardwareBridge::FeedbackMode;
    using namespace std::chrono;
    auto link = [] { return std::make_unique<VirtualTransport>(Settings{
        .integratedDemo = true, .estimatedTravel = 300, .exhibitDemo = true,
        .estimatedCloseTravel = 300}, true); };
    HardwareBridge baseline(link(), Mode::ExhibitVirtual, false, true);
    HardwareBridge bridge(link(), Mode::ExhibitVirtual, false, true, true);
    check(baseline.waitReady(seconds(2)) && bridge.waitReady(seconds(2)), "virtual device readiness");
    auto current = std::make_shared<std::atomic_bool>(true);
    HardwareBridge::Authorization explicitFollow{current, Door::Clock::now() + seconds(2), true};
    check(!baseline.submitFeedback(Command::Open, Source::Auto, {}, explicitFollow),
          "baseline blocks experimental authorization");
    check(!bridge.submitFeedback(Command::Open, Source::Auto, {}), "experimental bridge still blocks ordinary AUTO OPEN");
    FeedbackDoor door(bridge);
    const auto path = std::filesystem::temp_directory_path() /
        ("elevsafe-follow-" + std::to_string(Door::Clock::now().time_since_epoch().count()));
    struct Remove { std::filesystem::path path; ~Remove() { std::error_code e; std::filesystem::remove(path, e); } } remove{path};
    std::uint64_t epoch = 0;
    Follow follow;
    auto read = [&](Follow& receiver, bool replay = true) {
        const auto now = Door::Clock::now();
        return receiver.authorization(path, replay, epoch, now, now);
    };
    check(!read(follow), "missing lease blocks follow");
    const auto renew = [&] {
        const auto issued = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        std::ofstream(path) << "32 " << issued << ' ' << issued + 1500 << '\n';
    };
    renew();
    check(!read(follow, false), "unapproved Radar session cannot claim epoch");
    auto permission = read(follow);
    check(permission && permission->valid(), "approved Radar session claims epoch");
    Follow subsequent;
    check(!read(subsequent), "previous epoch cannot authorize another connection");
    follow.observe(Follow::RadarState::OPENING);
    check(!follow.target(Door::State::Closed), "direction is display only");
    for (int i = 0; i < 2; ++i) follow.observe(Follow::RadarState::OPEN);
    check(!follow.target(Door::State::Closed), "wait for consecutive observed endpoint");
    follow.observe(Follow::RadarState::OPEN);
    check(follow.target(Door::State::Closed) == Door::Command::Open &&
          !follow.target(Door::State::Closing), "OPEN target but no automatic reversal");
    follow.systemClosed();
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
    check(!follow.target(Door::State::Closed), "automatic close survives old OPEN");
    for (auto intermediate : {Follow::RadarState::OPENING, Follow::RadarState::CLOSING, Follow::RadarState::UNKNOWN})
    {
        follow.observe(Follow::RadarState::CLOSED);
        follow.observe(intermediate);
        for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
        check(!follow.target(Door::State::Closed), "single CLOSED and direction cannot release automatic close");
    }
    follow.revoke();
    renew();
    check(read(follow).has_value(), "recover same epoch");
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
    check(!follow.target(Door::State::Closed), "lease interruption preserves automatic close");
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::CLOSED);
    check(follow.target(Door::State::Open) == Door::Command::Close, "stable CLOSED permits normal close");
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
    check(follow.target(Door::State::Closed) == Door::Command::Open, "new cycle can open");
    const auto reach = [&](Door::Command command, Door::State target) {
        door.poll(Door::Clock::now());
        renew();
        auto authorization = read(follow);
        check(authorization && door.applyMeasuredFollow(command, *authorization), "measured command queued");
        const auto ticket = *door.ticket();
        check(eventually([&] { door.poll(Door::Clock::now()); return door.estimated(ticket); }),
              "VirtualTransport returned TARGET_ESTIMATED");
        check(door.state() == target, "virtual controller reached target");
    };
    reach(Door::Command::Open, Door::State::Open);
    reach(Door::Command::Close, Door::State::Closed);
    reach(Door::Command::Open, Door::State::Open);
    follow.observe(Follow::RadarState::UNKNOWN);
    check(!follow.target(Door::State::Closed), "UNKNOWN discards candidate");
    follow.revoke();
    check(!permission->valid(), "revocation invalidates queued authority");

    ExhibitDoorCycle cycle;
    const auto now = Door::Clock::now();
    cycle.remoteApplied(Door::Command::Hold);
    check(cycle.blocksMeasuredFollow(Door::Command::Open) && cycle.blocksMeasuredFollow(Door::Command::Close),
          "remote HOLD survives owner release for both directions");
    cycle.remoteApplied(Door::Command::Open);
    check(!cycle.closeDue(now, true, true, false) &&
          !cycle.closeDue(now + Door::openHoldDuration + seconds(1), true, true, false),
          "measured mode disables normal dwell");
    cycle.observeSafety(true, false);
    cycle.observeSafety(false, false);
    check(cycle.safetyHold() && !cycle.blocksMeasuredFollow(Door::Command::Open) &&
          cycle.blocksMeasuredFollow(Door::Command::Close) &&
          !cycle.closeDue(now, true, true, false), "C NONE cannot clear safety HOLD");
    follow.pause();
    for (int i = 1; i <= 3; ++i)
    {
        follow.observe(Follow::RadarState::OPEN);
        check((follow.target(Door::State::Closed) == Door::Command::Open) == (i == 3),
              "safety HOLD permits opening only after three B OPEN frames");
    }
    cycle.backendApplied(Door::Command::Hold);
    check(cycle.blocksMeasuredFollow(Door::Command::Open), "manual HOLD still prevents measured OPEN");
    cycle.backendApplied(Door::Command::Open);
    cycle.observeSafety(false, true);
    check(cycle.closeDue(now, true, true, false) && cycle.blocksMeasuredFollow(Door::Command::Open),
          "C CLOSE stays active with measured policy enabled");
    check(!cycle.finishSafetyCloseAtEndpoint(Door::State::Open, true) &&
          !cycle.finishSafetyCloseAtEndpoint(Door::State::Closed, false),
          "an open model or an outstanding ticket cannot satisfy C CLOSE");
    check(cycle.finishSafetyCloseAtEndpoint(Door::State::Closed, true) &&
          !cycle.finishSafetyCloseAtEndpoint(Door::State::Closed, true) &&
          !cycle.blocksMeasuredFollow(Door::Command::Open), "confirmed CLOSED consumes safety CLOSE once");
    follow.systemClosed();
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
    check(!follow.target(Door::State::Closed), "old OPEN cannot reopen after a satisfied safety CLOSE");
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::CLOSED);
    check(!follow.target(Door::State::Closed), "observed CLOSED rearms without motion");
    for (int i = 0; i < 3; ++i) follow.observe(Follow::RadarState::OPEN);
    check(follow.target(Door::State::Closed) == Door::Command::Open, "a new OPEN can follow");
}

int main()
{
    try
    {
        protocol();
        esp32OutputGate();
        timedDemo();
        timedBridgeIsolation();
        esp32ReplyBurst();
        integratedController();
        exhibitButtons();
        exhibitVersion();
        exhibitRamp();
        exhibitInitialSync();
        exhibitSyncProtocol();
        exhibitPhysicalTakeover();
        exhibitReplayDeclaration();
        measuredFollowLeaseRevocation();
        measuredFollowVirtual();
        measuredFollowSerial();
        measuredFollowSerialBridge();
        exhibitDwell();
        stageCheckpointFences();
        serialPreplay();
        integratedBridge();
        timedBenchDiagnostic();
        esp32TimedInputs();
        startup();
        motion();
        holdMotion();
        interlocks();
        bounce();
        bridge();
        recoveryBridge();
        feedbackMotion();
        feedbackSafety();
        protocolProtection();
        bridgeProtection();
        unconfirmedProtection();
        compoundProtection();
        diagnostic();
        check(validComPort("COM3") && !validComPort("C:/temp"), "COM name");
        std::cout << "model device tests passed\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
