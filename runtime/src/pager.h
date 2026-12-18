// Guest memory paging (docs/ARCHITECTURE.md, "Memory paging"): the game's heaps are sized for the Wii U's 1 GB and it
// touches about that much by the time it is playing; the console has 512 MB for everything. The pager keeps the guest
// memory it manages within a budget by taking away 64 KB chunks the game has not used for a while: compressed in a RAM
// ring first, then in a swap file, and all-zero chunks not at all. The next access to such a chunk faults, and the
// fault brings it back. The runtime's own guest range (0x08000000-0x0A000000), MEM1 and the bucket are not managed.
//
// How a chunk goes out (the pager thread, when memory is short): a clock sweep makes chunks that weren't used since its
// last pass inaccessible (probation); one nobody touched for a while after that is copied out with every registered
// thread stopped (the console has no other way to read a chunk no one else can write to: read-only pages don't fault
// on writes there), then decommitted and compressed.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pager {
// After mem::init. Managed: MEM2 from 0x10000000, the overlay arena and layout B's heap (mem.h). Budget: the host's
// BOTW360_PAGER_MB (0, the default there: off; every chunk is still tracked), the console's free memory less a reserve
// (BOTW360_PAGER=0: off).
void init();
bool enabled();
// From the platform's fault handler: true when addr is in a managed chunk and the access can run again.
bool fault(uint32_t addr);
// A kernel or C library call is about to read or write [addr, addr+bytes) (file I/O into guest memory): its chunks
// come in now and stay for a few seconds, since such a call fails instead of faulting.
void kernel_access(uint32_t addr, size_t bytes);
// The fatal path: what the test switches (BOTW360_PAGER_VERIFY, BOTW360_PAGER_WATCH) saw.
void fatal_report();
// Every thread that may touch guest memory, at its start (world_stop).
void thread_attach();
// The console's status screen: counters read without any lock.
struct Snapshot {
    bool on, locked, evicting;
    uint32_t resident_mb, probation_mb, ring_mb, swap_mb, out, back, reclaims, reclaim_fails;
};
void snapshot(Snapshot* s);
}  // namespace pager
