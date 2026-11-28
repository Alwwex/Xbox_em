#pragma once

#include <cstdint>

#include "platform/crash.h"

namespace xbem::platform {

// XBEM_PROFILE=<seconds>: a CPU profile without perf. SIGPROF (process CPU
// time, so busy threads are sampled in proportion to their CPU use) records
// the interrupted instruction and thread; every <seconds> the hottest
// places - guest code as module+offset, host code as library+offset, which
// `addr2line -fCe` names - and the busiest threads are logged, and the
// counts start over. The handler only stores two words.
void start_profiler(AddressDescriber describer);

}  // namespace xbem::platform
