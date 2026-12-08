#include "virtual_transport.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace elevsafe::model
{
VirtualTransport::VirtualTransport(Settings settings, bool declareDemoClosed, Drive endpoint)
    : settings_(settings), declareDemoClosed_(declareDemoClosed), declaration_(endpoint)
{
    core_.emplace(boot_, settings_, emit, this);
}
void VirtualTransport::emit(void *ctx, const Message &m)
{
    auto &v = *static_cast<VirtualTransport *>(ctx);
    if (!v.connected_ || (m.type == Type::Ack && v.injection.dropAck))
        return;
    if (v.replies_.size() >= 62)
        throw std::runtime_error("virtual receive queue full");
    Packet p{v.now_ + v.injection.delay, encode(m)};
    v.replies_.push_back(p);
    if (v.injection.duplicate)
        v.replies_.push_back(p);
}
void VirtualTransport::open(Millis now)
{
    if (injection.linkDown)
        throw std::runtime_error("virtual link unavailable");
    now_ = now;
    connected_ = true;
    decoder_ = {};
    replies_.clear();
    emit(this, core_->status(Type::Hello));
}
void VirtualTransport::close() noexcept
{
    connected_ = false;
    core_->disconnect();
    replies_.clear();
    decoder_ = {};
}
void VirtualTransport::reboot(Millis now)
{
    replies_.clear();
    decoder_ = {};
    ++boot_;
    now_ = now;
    core_.emplace(boot_, settings_, emit, this, true); // Watchdog reset requires explicit recovery.
    emit(this, core_->status(Type::Hello));
}
void VirtualTransport::advance(Millis now)
{
    if (injection.linkDown)
        throw std::runtime_error("virtual link lost");
    const auto delta = std::min<Millis>(now - now_, 1000);
    now_ = now;
    if (settings_.estimatedTravel)
    {
        core_->sample(now, {.stop = injection.stop, .openButton = openButton_, .closeButton = closeButton_,
                           .suppressButtons = recoveryButton_});
        if (declareDemoClosed_ && core_->declareInitialPosition(declaration_)) declareDemoClosed_ = false;
        if (!injection.stall) core_->timedDriveApplied(now, core_->output().drive, true);
        return;
    }
    if (!injection.stall)
    {
        auto drive = core_->output().drive;
        if (drive == Drive::Open)
            position_ = std::min(1000, position_ + int(delta));
        if (drive == Drive::Close)
            position_ = std::max(0, position_ - int(delta));
    }
    core_->sample(now, {position_ == 1000 || injection.stickOpen || injection.both,
                        position_ == 0 || injection.stickClosed || injection.both, injection.stop, openButton_,
                        closeButton_});
}
void VirtualTransport::write(std::string_view bytes, Millis now)
{
    advance(now);
    decoder_.feed(bytes, [&](auto m) {
        if (!m)
            return;
        if (m->type == Type::Recover && m->boot == boot_ && m->session && m->session == core_->status().session)
            core_->recover(); // Virtual service input only.
        else
            core_->receive(now, *m);
    });
    if (settings_.estimatedTravel && !injection.stall)
        core_->timedDriveApplied(now, core_->output().drive, true);
}
std::size_t VirtualTransport::read(std::span<char> dst, Millis now)
{
    advance(now);
    if (replies_.empty() || replies_.front().at > now)
        return 0;
    auto &p = replies_.front();
    auto n = std::min(dst.size(), p.line.size - p.consumed);
    std::memcpy(dst.data(), p.line.data.data() + p.consumed, n);
    p.consumed += n;
    if (p.consumed == p.line.size)
        replies_.pop_front();
    return n;
}
} // namespace elevsafe::model
