#include "model_diagnostics.h"

#include <chrono>
#include <ostream>
#include <stdexcept>
#include <thread>

namespace elevsafe::model
{
void diagnoseDevice(Transport& transport, Id session, std::ostream& out, bool observe, Command bench)
{
    using namespace std::chrono;
    const auto now = [] { return Millis(duration_cast<milliseconds>(
        steady_clock::now().time_since_epoch()).count()); };
    if (!session) throw std::invalid_argument("diagnostic session must be nonzero");
    struct Link {
        Transport& port;
        ~Link() { port.close(); }
    } link{transport};
    transport.open(now());

    Decoder decoder;
    Id boot{};
    std::optional<Message> status, identity;
    bool requested{}, confirmed{};
    Millis inhibitAt{}, observeUntil{}, lastQuery{}, statusAt{}, identityAt{};
    bool fresh{};
    bool benchSent{}, benchAck{}, benchRejected{}, benchFailed{};
    Millis armDeadline{}, commandDeadline{}, holdUntil{};
    const Id inhibitId = bench == Command::None ? 1 : 2;
    const auto send = [&](Type type, Id id = 0, Command command = Command::None) {
        transport.write(encode({type, boot, session, id, command,
            command == Command::None ? Source::None : Source::Local}).view(), now());
    };
    const auto handshakeDeadline = now() + 2500;
    while (!confirmed)
    {
        std::array<char, 512> buffer;
        const auto n = transport.read(buffer, now());
        decoder.feed({buffer.data(), n}, [&](const auto& record) {
            if (!record) return;
            const auto& m = *record;
            if (m.type == Type::Hello && m.boot && !m.session)
            {
                if (boot && m.boot != boot) throw std::runtime_error("device reboot during diagnosis");
                if (boot) return;
                boot = m.boot;
                out << "HELLO boot=" << boot << " session=" << session << '\n';
                send(Type::Hello);
                send(Type::Identify);
                return;
            }
            if (!boot || m.boot != boot || m.session != session) return;
            if (m.type == Type::Status && !m.id)
            {
                status = m;
                statusAt = now();
            }
            if (m.type == Type::Identity && !m.id && m.device != Device::Unknown &&
                m.firmware && (m.flags & CanInhibit))
            {
                identity = m;
                identityAt = now();
            }
            if (benchSent && m.id == 1 && m.command == bench && m.source == Source::Local)
            {
                if (m.type == Type::Ack && !m.fault && !m.stopped) benchAck = true;
                if (m.type == Type::Fault) benchRejected = true;
            }
            if (requested && m.type == Type::Inhibited && m.id == inhibitId &&
                m.device == identity->device && m.firmware == identity->firmware &&
                !m.active && (m.flags & InhibitLatched) && !(m.flags & (OutputAllowed | MotionReady)) &&
                bool(m.flags & TimedEstimate) == bool(identity->flags & TimedEstimate))
                confirmed = true;
        });
        if (status && identity && !requested)
        {
            if (bench != Command::None && !benchFailed)
            {
                if (identity->device != Device::Esp32Wroom32E || !(identity->flags & TimedEstimate) ||
                    !(identity->flags & PwmBuild) || !(status->flags & TimedEstimate))
                    throw std::runtime_error("timed bench requires ESP32 timed PWM ON firmware");
                if (!armDeadline)
                {
                    armDeadline = now() + 30000;
                    out << "Waiting for local endpoint declaration (30 s)\n" << std::flush;
                }
                const bool current = now() - statusAt <= 750 && now() - identityAt <= 750;
                const bool ready = current && (status->flags & Recovered) && !status->fault && !status->stopped;
                if (!benchSent && ready && !status->active &&
                    (status->state == State::Open || status->state == State::Closed))
                {
                    benchSent = true;
                    commandDeadline = now() + 6500;
                    send(Type::Command, 1, bench);
                    out << "LOCAL " << name(bench) << " sent\n";
                }
                const auto target = bench == Command::Hold ? State::Held :
                                    bench == Command::Open ? State::Open : State::Closed;
                benchFailed = benchSent ?
                    (benchRejected || (current && (status->stopped || status->fault)) || now() >= commandDeadline) :
                    now() >= armDeadline;
                bool completed = benchSent && benchAck && ready && !status->active && status->state == target;
                if (completed && bench == Command::Hold)
                {
                    if (!holdUntil) holdUntil = now() + 2000;
                    completed = now() >= holdUntil;
                }
                if (!benchFailed && !completed)
                {
                    if (now() - lastQuery >= 200)
                    {
                        send(Type::Ping);
                        send(Type::Identify);
                        lastQuery = now();
                    }
                    std::this_thread::sleep_for(milliseconds(5));
                    continue;
                }
                if (!benchFailed) out << "Bench estimate reached " << name(target) << '\n';
            }
            if (observe && !observeUntil)
            {
                out << "Observing inputs for 10 s with actuator unpowered\n" << std::flush;
                observeUntil = now() + 10000;
            }
            if (now() < observeUntil)
            {
                if (now() - lastQuery >= 200)
                {
                    send(Type::Ping);
                    send(Type::Identify);
                    lastQuery = now();
                }
                std::this_thread::sleep_for(milliseconds(5));
                continue;
            }
            const auto& m = *identity;
            fresh = now() - statusAt <= 750 && now() - identityAt <= 750;
            if (!fresh) out << "WARNING STATUS or IDENTITY is stale\n";
            out << ((status->flags & TimedEstimate) ? "STATUS estimated_state=" : "STATUS state=") << name(status->state) << " open_limit=" << status->opened
                << " closed_limit=" << status->closed << " STOP=" << status->stopped
                << " FAULT=" << status->fault << " reason=" << name(status->reason) << '\n'
                << "IDENTITY protocol=2 device=" << static_cast<unsigned>(m.device)
                << " firmware=" << (m.firmware >> 16) << '.' << ((m.firmware >> 8) & 255)
                << '.' << (m.firmware & 255) << " pwm_build=" << bool(m.flags & PwmBuild)
                << " pwm_allowed=" << bool(m.flags & OutputAllowed)
                << " motion_ready=" << bool(m.flags & MotionReady)
                << " recovered=" << bool(m.flags & Recovered)
                << (m.device == Device::Esp32Wroom32E ? " model=ESP32-WROOM-32E" : "")
                << ((m.flags & TimedEstimate) ? " mode=timed-estimate" : "") << '\n';
            if (m.flags & PwmBuild) out << "WARNING PWM ON bench image detected\n";
            inhibitAt = now();
            requested = true;
            out << "INHIBIT pending id=" << inhibitId << '\n';
            send(Type::Inhibit, inhibitId);
        }
        if (!requested && now() >= handshakeDeadline) break;
        if (requested && now() - inhibitAt >= 600) break;
        if (!confirmed) std::this_thread::sleep_for(milliseconds(5));
    }
    if (!confirmed)
        throw std::runtime_error(requested ? "INHIBIT unconfirmed" : "HELLO/STATUS/IDENTITY incomplete");
    out << "INHIBITED confirmed id=" << inhibitId << " output_gate=off; closing transport\n";
    if (benchFailed) throw std::runtime_error("timed bench command not completed");
    if (!fresh) throw std::runtime_error("diagnostic observation stale");
}
}
