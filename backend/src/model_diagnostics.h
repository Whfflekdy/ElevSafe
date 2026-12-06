#pragma once

#include "model_transport.h"

#include <iosfwd>

namespace elevsafe::model
{
// Diagnostics are read-only until INHIBIT unless one local timed bench command is requested.
void diagnoseDevice(Transport&, Id session, std::ostream&, bool observe = false, Command bench = Command::None);
}
