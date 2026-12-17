// Run-time switches for diagnostics and tests: the test host reads its environment; both read <user>/botw360.ini
// (one NAME=value per line, # comments), so a console run can be switched without a rebuild.
#pragma once

namespace switches {
// The value of NAME, or nullptr: the environment first, then botw360.ini (read once, after --user is known).
const char* get(const char* name);
bool on(const char* name);  // set and not "0"
}  // namespace switches
