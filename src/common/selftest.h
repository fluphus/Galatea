// Pure-CPU self tests for wlp_common + pure desktop planning logic.
//
// These tests MUST NOT create windows, touch the desktop, or call any Win32
// API that mutates state. They only exercise deterministic functions:
//   * config text parsing (src/common/config.cpp)
//   * raised-desktop planning (src/desktop/topology.cpp, MakeHostPlan)
//   * z-order correction decisions (src/desktop/topology.cpp, DecideZOrder)
#pragma once

namespace wlp {

// Returns the number of failed checks (0 == success).
int RunSelfTests();

}  // namespace wlp
