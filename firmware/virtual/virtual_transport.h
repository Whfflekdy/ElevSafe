#pragma once
#include "door_controller.h"
#include "model_transport.h"
#include <deque>

namespace elevsafe::model
{
struct Injection
{
    bool dropAck{}, duplicate{}, stall{}, stickOpen{}, stickClosed{}, both{}, stop{}, linkDown{};
    Millis delay{};
};
class VirtualTransport final : public Transport
{
  public:
    explicit VirtualTransport(Settings settings = {}, bool declareDemoClosed = false, Drive endpoint = Drive::Close);
    bool declareInitialPosition(Drive endpoint) { return core_->declareInitialPosition(endpoint); }
    void open(Millis) override;
    void write(std::string_view, Millis) override;
    std::size_t read(std::span<char>, Millis) override;
    void close() noexcept override;
    void redeclareVirtualClosed() override { declareDemoClosed_ = true; declaration_ = Drive::Close; }
    void redeclareVirtualOpen() override { declareDemoClosed_ = true; declaration_ = Drive::Open; }
    int positionPermille() const override
    {
        return settings_.estimatedTravel ? -1 : position_;
    }
    Injection injection;
    void reboot(Millis now);
    void advance(Millis now);
    void buttons(bool open, bool close, bool recovery = false)
    {
        openButton_ = open;
        closeButton_ = close;
        recoveryButton_ = recovery;
    }
    unsigned starts() const
    {
        return core_->starts();
    }

  private:
    static void emit(void *, const Message &);
    struct Packet
    {
        Millis at;
        Line line;
        std::size_t consumed{};
    };
    std::deque<Packet> replies_;
    std::optional<Controller> core_;
    Decoder decoder_;
    Settings settings_;
    bool declareDemoClosed_;
    Drive declaration_;
    Id boot_{1};
    int position_{};
    Millis now_{};
    bool connected_{}, openButton_{}, closeButton_{}, recoveryButton_{};
};
} // namespace elevsafe::model
