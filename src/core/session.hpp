#pragma once

#include "core/terminal.hpp"
#include "emboss/backend.hpp"

namespace emboss {

// Runs one app session until the app closes, the user quits, or an error occurs.
// The terminal is left in whatever state it was in; this function restores it.
int run_session(Terminal& terminal, const TerminalProbe& probe, Geometry geometry,
                IBackend& backend, const AppSpec& spec);

}  // namespace emboss
