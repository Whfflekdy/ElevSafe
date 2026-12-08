#include "device_protocol.h"
#include <charconv>
#include <cstdio>

namespace elevsafe::model
{
namespace
{
constexpr const char *types[]{"HELLO", "COMMAND", "ACK", "DONE", "STATUS", "EVENT", "FAULT", "PING", "RECOVER", "IDENTIFY", "IDENTITY", "INHIBIT", "INHIBITED", "ENABLE_DEMO", "APPLIED", "ESTIMATED", "BUTTON", "STAGE_RESUME", "STAGE_ARM", "STAGE_START", "STAGE_HANDOFF"};
constexpr const char *commands[]{"NONE", "OPEN", "CLOSE", "HOLD"};
constexpr const char *sources[]{"NONE", "LOCAL", "REMOTE", "AUTO", "INIT_SYNC", "INIT_SYNC_FAST", "MEASURED_FOLLOW"};
constexpr const char *states[]{"UNKNOWN", "OPEN", "CLOSED", "OPENING", "CLOSING", "HELD", "STOPPED", "FAULT"};
constexpr const char *reasons[]{"NONE",    "INVALID",   "UNSYNCED", "STALE",   "CONFLICT", "LIMIT_CONFLICT",
                                "TIMEOUT", "LINK_LOST", "STOP",     "BLOCKED", "CANCELLED"};
template <class E, std::size_t N> bool lookup(std::string_view value, const char *const (&table)[N], E &out)
{
    for (std::size_t i = 0; i < N; ++i)
        if (value == table[i])
        {
            out = static_cast<E>(i);
            return true;
        }
    return false;
}
// The wire vocabulary contains only ASCII identifiers. Escaped strings, nested
// values and unrecognized fields are outside the version-one grammar.
struct Cursor
{
    std::string_view input;
    void space()
    {
        while (!input.empty() && (input.front() == ' ' || input.front() == '\t' || input.front() == '\r'))
            input.remove_prefix(1);
    }
    bool take(char ch)
    {
        space();
        if (input.empty() || input.front() != ch)
            return false;
        input.remove_prefix(1);
        return true;
    }
    bool word(std::string_view &out)
    {
        if (!take('"'))
            return false;
        auto end = input.find('"');
        if (end == input.npos)
            return false;
        out = input.substr(0, end);
        input.remove_prefix(end + 1);
        return true;
    }
    bool number(Id &out)
    {
        space();
        if (input.empty() || (input.size() > 1 && input[0] == '0' && input[1] >= '0' && input[1] <= '9'))
            return false;
        auto r = std::from_chars(input.data(), input.data() + input.size(), out);
        if (r.ec != std::errc{})
            return false;
        input.remove_prefix(static_cast<std::size_t>(r.ptr - input.data()));
        return true;
    }
    bool flag(bool &out)
    {
        space();
        if (input.starts_with("true"))
        {
            input.remove_prefix(4);
            out = true;
            return true;
        }
        if (input.starts_with("false"))
        {
            input.remove_prefix(5);
            out = false;
            return true;
        }
        return false;
    }
    template <class E, std::size_t N> bool symbol(const char *const (&table)[N], E &out)
    {
        std::string_view value;
        return word(value) && lookup(value, table, out);
    }
};
} // namespace
std::string_view name(State v)
{
    return states[static_cast<unsigned>(v)];
}
std::string_view name(Command v)
{
    return commands[static_cast<unsigned>(v)];
}
std::string_view name(Type v)
{
    return types[static_cast<unsigned>(v)];
}
std::string_view name(Reason v)
{
    return reasons[static_cast<unsigned>(v)];
}
Line encode(const Message &m)
{
    const bool extended = m.type >= Type::Identify || (m.type == Type::Status && (m.flags & TimedEstimate));
    Line result;
    auto flag = [](bool b) { return b ? "true" : "false"; };
    int n = std::snprintf(
        result.data.data(), result.data.size(),
        "{\"v\":%u,\"type\":\"%s\",\"boot\":%u,\"session\":%u,\"id\":%u,\"cmd\":\"%s\",\"source\":\"%s\",\"state\":\"%"
        "s\",\"opened\":%s,\"closed\":%s,\"stop\":%s,\"fault\":%s,\"active\":%u,\"reason\":\"%s\"}\n",
        extended ? 2u : 1u, name(m.type).data(), unsigned(m.boot), unsigned(m.session), unsigned(m.id), name(m.command).data(),
        sources[unsigned(m.source)], name(m.state).data(), flag(m.opened), flag(m.closed), flag(m.stopped),
        flag(m.fault), unsigned(m.active), name(m.reason).data());
    if (extended && n >= 2 && std::size_t(n) < result.data.size())
    {
        const auto extra = std::snprintf(result.data.data() + n - 2, result.data.size() - n + 2,
            ",\"device\":%u,\"fw\":%u,\"flags\":%u}\n",
            unsigned(m.device), unsigned(m.firmware), unsigned(m.flags));
        if (extra <= 0 || std::size_t(extra) >= result.data.size() - n + 2) return {};
        n += extra - 2;
    }
    if (n > 0 && std::size_t(n) <= maxLine + 1)
        result.size = std::size_t(n);
    return result;
}
std::optional<Message> decode(std::string_view input)
{
    if (input.size() > maxLine)
        return {};
    constexpr const char *fields[]{"v",     "type",   "boot",   "session", "id",    "cmd",    "source",
                                   "state", "opened", "closed", "stop",    "fault", "active", "reason", "device", "fw", "flags"};
    Message m;
    Cursor c{input};
    unsigned seen = 0;
    Id version = 0;
    if (!c.take('{'))
        return {};
    do
    {
        std::string_view key;
        if (!c.word(key) || !c.take(':'))
            return {};
        unsigned i = 0;
        while (i < 17 && key != fields[i])
            ++i;
        if (i == 17 || (seen & (1u << i)))
            return {};
        seen |= 1u << i;
        bool ok = false;
        switch (i)
        {
        case 0:
            ok = c.number(version) && (version == 1 || version == 2);
            break;
        case 1:
            ok = c.symbol(types, m.type);
            break;
        case 2:
            ok = c.number(m.boot);
            break;
        case 3:
            ok = c.number(m.session);
            break;
        case 4:
            ok = c.number(m.id);
            break;
        case 5:
            ok = c.symbol(commands, m.command);
            break;
        case 6:
            ok = c.symbol(sources, m.source);
            break;
        case 7:
            ok = c.symbol(states, m.state);
            break;
        case 8:
            ok = c.flag(m.opened);
            break;
        case 9:
            ok = c.flag(m.closed);
            break;
        case 10:
            ok = c.flag(m.stopped);
            break;
        case 11:
            ok = c.flag(m.fault);
            break;
        case 12:
            ok = c.number(m.active);
            break;
        case 13:
            ok = c.symbol(reasons, m.reason);
            break;
        case 14: {
            Id value{};
            ok = c.number(value) && value <= Id(Device::Esp32Wroom32E);
            m.device = static_cast<Device>(value);
            break;
        }
        case 15: ok = c.number(m.firmware) && m.firmware <= 0xffffff; break;
        case 16: ok = c.number(m.flags) && (m.flags & ~(CanStageStart | ArmStageStart | ArmMeasuredFollow | CanMeasuredFollow | ArmInitialSync | ExhibitDemo | IntegratedDemo | TimedEstimate | 63u)) == 0; break;
        }
        if (!ok)
            return {};
    } while (c.take(','));
    if (!c.take('}'))
        return {};
    c.space();
    const bool timed = (m.flags & TimedEstimate) != 0;
    if (!c.input.empty() || seen != (version == 2 ? 0x1ffffu : 0x3fffu) ||
        (m.type >= Type::Identify || (m.type == Type::Status && timed)) != (version == 2))
        return {};
    constexpr Id armFlags = ArmInitialSync | ArmMeasuredFollow | ArmStageStart;
    if ((m.flags & armFlags) && (m.type != Type::EnableDemo || (m.flags & ~armFlags))) return {};
    if ((m.flags & CanMeasuredFollow) && (!(m.flags & ExhibitDemo) || m.device != Device::Esp32Wroom32E ||
        (m.firmware != measuredFollowFirmwareVersion && m.firmware != stageFirmwareVersion))) return {};
    if ((m.flags & CanStageStart) && (!(m.flags & CanMeasuredFollow) || m.firmware != stageFirmwareVersion)) return {};
    if (m.firmware == stageFirmwareVersion && !(m.flags & CanStageStart) &&
        !(m.type == Type::Identity && !m.session && m.id && !m.flags)) return {};
    if (m.type >= Type::StageResume &&
        (!m.boot || !m.session || !m.id || m.flags || m.device != Device::Unknown || m.firmware ||
         m.opened || m.closed || m.fault || m.stopped || m.reason != Reason::None ||
         m.command != Command::None || m.source != Source::None ||
         (m.type != Type::StageHandoff && m.state != State::Open && m.state != State::Closed) ||
         (m.type == Type::StageHandoff && m.state != State::Unknown) ||
         ((m.type == Type::StageResume || m.type == Type::StageHandoff) != bool(m.active)))) return {};
    if ((m.flags & IntegratedDemo) && !timed) return {};
    if ((m.flags & ExhibitDemo) && !(m.flags & IntegratedDemo)) return {};
    if (timed && ((m.type != Type::Status && m.type != Type::Identity && m.type != Type::Inhibited) ||
                  (m.device != Device::Esp32Wroom32E && m.device != Device::Virtual) ||
                  !m.firmware || m.opened || m.closed || (m.type == Type::Status &&
                  (m.id || m.command != Command::None || m.source != Source::None))))
        return {};
    return m;
}
} // namespace elevsafe::model
