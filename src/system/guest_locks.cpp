// Guest lock registry (see rex/system/guest_locks.h).

#include <mutex>
#include <unordered_map>

#include <rex/system/guest_locks.h>

namespace rex::system {
namespace {
std::mutex g_mutex;
std::unordered_map<uint32_t, uint32_t> g_locks;
}  // namespace

void RegisterGuestLock(uint32_t guest_address, uint32_t size) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_locks.try_emplace(guest_address, size);
}

void GetGuestLocks(std::vector<std::pair<uint32_t, uint32_t>>& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  out.assign(g_locks.begin(), g_locks.end());
}
}  // namespace rex::system
