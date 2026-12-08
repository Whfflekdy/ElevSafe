#pragma once
#include "device_protocol.h"
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace elevsafe::model
{
// All I/O belongs to the bridge worker. Each call must return within a bounded
// interval; close cancels/drains outstanding operations before releasing handles.
class Transport
{
  public:
    virtual ~Transport() = default;
    virtual void open(Millis now) = 0;
    virtual void write(std::string_view bytes, Millis now) = 0;
    virtual std::size_t read(std::span<char> dst, Millis now) = 0;
    virtual void close() noexcept = 0;
    virtual void redeclareVirtualClosed() {}
    virtual void redeclareVirtualOpen() {}
    virtual int positionPermille() const
    {
        return -1;
    }
};
std::unique_ptr<Transport> serialTransport(std::string port);
bool validComPort(std::string_view port);
} // namespace elevsafe::model
