#include "exhibit_measured_follow.h"

#include <cerrno>
#include <fstream>
#include <sstream>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <thread>
#endif

namespace elevsafe::model
{
    namespace
    {
        struct Lease
        {
            std::uint64_t epoch{};
            std::int64_t issued{}, expires{};
        };

        struct ReadResult
        {
            std::string_view error;
            int osError{};
        };

        ReadResult parseLease(std::istream& input, Lease& lease)
        {
            char trailing{};
            if (!(input >> lease.epoch >> lease.issued >> lease.expires) || input >> trailing)
                return {"malformed"};
            return input.bad() ? ReadResult{"read-error"} : ReadResult{};
        }

        ReadResult readLease(const std::filesystem::path& file, Lease& lease)
        {
#ifdef _WIN32
            // The launcher atomically replaces this file. Keep reading our snapshot during rename.
            const HANDLE raw = CreateFileW(file.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            if (raw == INVALID_HANDLE_VALUE)
            {
                const auto error = static_cast<int>(GetLastError());
                if (error == ERROR_SHARING_VIOLATION) return {"sharing-violation", error};
                if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return {"missing", error};
                return {"open-error", error};
            }
            std::unique_ptr<void, decltype(&CloseHandle)> handle(raw, &CloseHandle);
            std::string contents;
            char buffer[256];
            DWORD size{};
            do
            {
                if (!ReadFile(raw, buffer, sizeof(buffer), &size, nullptr))
                    return {"read-error", static_cast<int>(GetLastError())};
                contents.append(buffer, size);
            } while (size == sizeof(buffer));
            std::istringstream input(std::move(contents));
#else
            std::ifstream input(file);
            if (!input)
            {
                const int error = errno;
                return {error == ENOENT ? "missing" : "open-error", error};
            }
#endif
            return parseLease(input, lease);
        }

        std::int64_t wallMs()
        {
            using namespace std::chrono;
            return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        }
    }

    std::optional<HardwareBridge::Authorization> ExhibitMeasuredFollow::authorization(
        const std::filesystem::path& file, bool approvedReplay, std::uint64_t& lastEpoch,
        Clock::time_point now, Clock::time_point observation, bool sameDeviceSession)
    {
        using namespace std::chrono;
        Lease lease;
        unsigned retries = 0;
        const auto reject = [&](std::string_view reason, int osError = 0) -> std::optional<HardwareBridge::Authorization>
        {
            const auto remaining = lastExpiresMs_ ? lastExpiresMs_ - wallMs() : 0;
            revoke();
            if (lastFailure_ != reason)
                std::osyncstream(std::cerr) << "[measured-follow] authority rejected reason=" << reason
                    << " os_error=" << osError << " retries=" << retries << " bound_epoch=" << epoch_
                    << " read_epoch=" << lease.epoch << " issued_ms=" << lease.issued
                    << " expires_ms=" << lease.expires << " previous_remaining_ms=" << remaining
                    << " observation_age_ms=" << duration_cast<milliseconds>(Clock::now() - observation).count() << '\n';
            lastFailure_ = reason;
            return {};
        };

        if (!approvedReplay) return reject("replay-not-approved");
        if (!sameDeviceSession) return reject("device-session-changed");
        const auto observationDeadline = observation + seconds(1);
        auto result = readLease(file, lease);
#ifdef _WIN32
        // A retry may only read a new snapshot. It never returns a cached permit.
        for (auto delay : {milliseconds(3), milliseconds(6), milliseconds(12)})
        {
            if (result.error != "sharing-violation" || !permit_) break;
            const auto check = Clock::now();
            if (check >= leaseDeadline_ || wallMs() >= lastExpiresMs_) return reject("expired", result.osError);
            if (check >= observationDeadline) return reject("radar-stale", result.osError);
            if (check + delay >= std::min(leaseDeadline_, observationDeadline) ||
                wallMs() + delay.count() >= lastExpiresMs_) break;
            ++retries;
            std::this_thread::sleep_for(delay);
            if (Clock::now() >= leaseDeadline_ || wallMs() >= lastExpiresMs_) return reject("expired", result.osError);
            if (Clock::now() >= observationDeadline) return reject("radar-stale", result.osError);
            result = readLease(file, lease);
        }
#endif
        if (!result.error.empty()) return reject(result.error, result.osError);
        const auto checkedAt = Clock::now();
        const auto wall = wallMs();
        if (retries && (checkedAt >= leaseDeadline_ || wall >= lastExpiresMs_)) return reject("expired");
        if (retries && checkedAt >= observationDeadline) return reject("radar-stale");
        if (!lease.epoch || (epoch_ ? lease.epoch != epoch_ : lease.epoch <= lastEpoch))
            return reject("epoch-mismatch");
        if (lease.issued > wall) return reject("issued-in-future");
        if (lease.issued < wall - 1500 || lease.expires <= wall) return reject("expired");
        if (lease.expires > lease.issued + 1500) return reject("invalid-duration");
        if (!epoch_)
        {
            epoch_ = lastEpoch = lease.epoch;
            pause();
            std::osyncstream(std::cerr) << "[measured-follow] replay epoch=" << lease.epoch << '\n';
        }
        if (retries)
            std::osyncstream(std::cerr) << "[measured-follow] lease read recovered epoch=" << epoch_
                << " retries=" << retries << " remaining_ms=" << lease.expires - wall << '\n';
        lastFailure_ = {};
        if (!permit_) permit_ = std::make_shared<std::atomic_bool>(true);
        lastExpiresMs_ = lease.expires;
        leaseDeadline_ = now + milliseconds(lease.expires - wall);
        return HardwareBridge::Authorization{permit_, std::min(leaseDeadline_, observationDeadline)};
    }
}
