#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

namespace elevsafe::model
{
using Id = std::uint32_t;
using Millis = std::uint64_t;
enum class Type
{
    Hello,
    Command,
    Ack,
    Done,
    Status,
    Event,
    Fault,
    Ping,
    Recover,
    Identify,
    Identity,
    Inhibit,
    Inhibited,
    EnableDemo,
    Applied,
    Estimated,
    Button,
    StageResume,
    StageArm,
    StageStart,
    StageHandoff
};
enum class Command
{
    None,
    Open,
    Close,
    Hold
};
enum class Source
{
    None,
    Local,
    Remote,
    Auto,
    InitialSync,
    InitialSyncFast,
    MeasuredFollow
};
enum class State
{
    Unknown,
    Open,
    Closed,
    Opening,
    Closing,
    Held,
    Stopped,
    Fault
};
enum class Reason
{
    None,
    Invalid,
    Unsynced,
    Stale,
    Conflict,
    LimitConflict,
    Timeout,
    LinkLost,
    Stop,
    Blocked,
    Cancelled
};
enum class Device : Id { Unknown = 0, Virtual = 1, NucleoG474RE = 2, Esp32Wroom32E = 3 };
enum Capability : Id { CanInhibit = 1, PwmBuild = 2, Recovered = 4, OutputAllowed = 8, MotionReady = 16, InhibitLatched = 32, TimedEstimate = 64, IntegratedDemo = 128, ExhibitDemo = 256, ArmInitialSync = 512, CanMeasuredFollow = 1024, ArmMeasuredFollow = 2048, CanStageStart = 4096, ArmStageStart = 8192 };
constexpr Id firmwareVersion = 0x000200; // Virtual and board format is major.minor.patch packed in bytes.
// Exhibit contract with opt-in initial synchronization.
constexpr Id exhibitFirmwareVersion = 0x000202;
constexpr Id measuredFollowFirmwareVersion = 0x000203;
constexpr Id stageFirmwareVersion = 0x000204;
constexpr bool initialSyncSource(Source source)
{
    return source == Source::InitialSync || source == Source::InitialSyncFast;
}

struct Message
{
    Type type{};
    Id boot{}, session{}, id{};
    Command command{};
    Source source{};
    State state{};
    bool opened{}, closed{}, stopped{}, fault{};
    Id active{};
    Reason reason{};
    Device device{};
    Id firmware{}, flags{};
};
constexpr std::size_t maxLine = 384;
struct Line
{
    std::array<char, maxLine + 2> data{};
    std::size_t size{};
    std::string_view view() const
    {
        return {data.data(), size};
    }
};
Line encode(const Message &);
std::optional<Message> decode(std::string_view);
std::string_view name(State);
std::string_view name(Command);
std::string_view name(Type);
std::string_view name(Reason);

class Decoder
{
  public:
    template <class Consumer> void feed(std::string_view bytes, Consumer consume)
    {
        for (char ch : bytes)
        {
            if (ch == '\n')
            {
                auto msg = dropping_ ? std::nullopt : decode({line_.data(), size_});
                size_ = 0;
                dropping_ = false;
                consume(msg);
            }
            else if (size_ < line_.size())
            {
                line_[size_++] = ch;
            }
            else
            {
                dropping_ = true;
            }
        }
    }

  private:
    std::array<char, maxLine> line_{};
    std::size_t size_{};
    bool dropping_{};
};
} // namespace elevsafe::model
