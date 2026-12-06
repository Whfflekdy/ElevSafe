#pragma once

namespace elevsafe::door_timing
{
inline constexpr unsigned openMs = 2680;
inline constexpr unsigned closeMs = 2350;
// Explicit initial synchronization only, for the Exhibit profile.
inline constexpr unsigned initialSyncOpenMs = 1300;
inline constexpr unsigned initialSyncCloseMs = 1150;
inline constexpr unsigned normalDwellMs = 4000;
inline constexpr unsigned exhibitClosedUs = 1000;
inline constexpr unsigned exhibitOpenUs = 2500;
} // namespace elevsafe::door_timing
