#pragma once
// Guest locks seen by the kernel (critical sections, spin locks) - for rollback (branch rollback2):
// a rewind of guest memory keeps these bytes live, since the threads that hold or wait on them are not
// rewound.

#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

namespace rex::system {
// Registration costs a global mutex + a hash lookup on EVERY critical section / spin lock entry: off until a
// rollback engine needs the registry (SetGuestLockRegistry(true)) - with rollback off the game paid ~15 % CPU.
void SetGuestLockRegistry(bool on);
void RegisterGuestLock(uint32_t guest_address, uint32_t size);
void GetGuestLocks(std::vector<std::pair<uint32_t, uint32_t>>& out);

// Host writes into guest memory (rollback3): file reads land in guest buffers through host code, which
// the game's store marks never see. The game sets a hook; the kernel calls it after such writes, on the
// guest thread that made the call.
// flags: 1 = lock bytes (critical section / spin lock state: belongs to every thread's timeline),
//        2 = a guest thread was created (address = its start routine, length 1; nothing written),
//        4 = file data read into a guest buffer (written once; the reader may not be the thread that owns it later).
using HostWriteHook = void (*)(uint32_t guest_address, uint32_t length, uint32_t flags);
void SetHostWriteHook(HostWriteHook hook);
void NotifyHostWrite(uint32_t guest_address, uint32_t length, uint32_t flags = 0);

// Guest kernel objects the XDK initializes inline (events, semaphores, mutants: no KeInitialize call) get their
// host object on first use, its handle stashed in the guest header. A rollback rewind can bring back the header
// as the guest wrote it (no handle) while a live thread still waits on the host object: the next use would make a
// SECOND host object and the waiter never wakes (rollback3: the render hand-off froze the screen). With reuse on,
// a header without a handle at an address that already has a live host object of that kind gets that object back.
void SetNativeObjectReuse(bool on);
bool NativeObjectReuse();

// rollback3: the GPU's interrupt callbacks run guest code on their own (vblank, swap done); while a rollback rewind
// restores guest memory they must not run (they read half-restored state: a NULL function pointer crashed the GPU
// worker). With the gate on, the dispatch holds InterruptGate() around the callback; the rewind holds it while it
// restores.
void SetInterruptGate(bool on);
bool InterruptGateOn();
std::recursive_mutex& InterruptGate();
}  // namespace rex::system
