#pragma once
// Guest locks seen by the kernel (critical sections, spin locks) - for rollback (branch rollback2):
// a rewind of guest memory keeps these bytes live, since the threads that hold or wait on them are not
// rewound.

#include <cstdint>
#include <utility>
#include <vector>

namespace rex::system {
void RegisterGuestLock(uint32_t guest_address, uint32_t size);
void GetGuestLocks(std::vector<std::pair<uint32_t, uint32_t>>& out);
}  // namespace rex::system
