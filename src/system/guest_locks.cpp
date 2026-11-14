// Guest lock registry (see rex/system/guest_locks.h).

#include <atomic>
#include <mutex>
#include <unordered_map>

#include <rex/system/guest_locks.h>

namespace rex::system {
namespace {
std::mutex g_mutex;
std::unordered_map<uint32_t, uint32_t> g_locks;
std::atomic<HostWriteHook> g_host_write_hook{nullptr};
}  // namespace

void SetHostWriteHook(HostWriteHook hook) { g_host_write_hook.store(hook); }

void NotifyHostWrite(uint32_t guest_address, uint32_t length, uint32_t flags) {
  if (auto hook = g_host_write_hook.load(std::memory_order_relaxed)) {
    if (length) hook(guest_address, length, flags);
  }
}

std::atomic<bool> g_registry_on{false};
void SetGuestLockRegistry(bool on) { g_registry_on.store(on); }

void RegisterGuestLock(uint32_t guest_address, uint32_t size) {
  if (!g_registry_on.load(std::memory_order_relaxed)) return;
  std::lock_guard<std::mutex> lock(g_mutex);
  g_locks.try_emplace(guest_address, size);
}

std::atomic<bool> g_native_reuse{false};
void SetNativeObjectReuse(bool on) { g_native_reuse.store(on); }
bool NativeObjectReuse() { return g_native_reuse.load(std::memory_order_relaxed); }

std::atomic<bool> g_interrupt_gate_on{false};
void SetInterruptGate(bool on) { g_interrupt_gate_on.store(on); }
bool InterruptGateOn() { return g_interrupt_gate_on.load(std::memory_order_relaxed); }
std::recursive_mutex& InterruptGate() {
  static std::recursive_mutex gate;
  return gate;
}

void GetGuestLocks(std::vector<std::pair<uint32_t, uint32_t>>& out) {
  std::lock_guard<std::mutex> lock(g_mutex);
  out.assign(g_locks.begin(), g_locks.end());
}
}  // namespace rex::system
