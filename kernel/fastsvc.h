// SPDX-License-Identifier: GPL-3.0-or-later

// The trampoline a rewritten `svc #0x80` branches to (kernel/loader.cpp emits them,
// emit_svc_trampoline), and what undoes the part of it a thread has run.
//
// A trampoline is guest code, and it leaves what the entry in entry.S needs in the
// thread's block before it goes there: the call's number (x16), x15, and where the call
// returns to. A handler of the guest's that ran in the middle of that would make calls of
// its own through the same block, and the interrupted one would go on with the handler's
// number, or back to the handler's site. So a signal whose handler is to run finds no
// thread in a trampoline: the thread is first set back to the site it came from, with x15
// and x16 as the site left them, and makes its call from the start once the handler is
// done. Nothing a trampoline does is lost by that. x17 is the trampoline's own, as it is
// the whole call's.
#pragma once
#include <cstdint>

namespace idroid::fastsvc {

// At 0: the six instructions every site's call ends in (the dispatcher); at 0x18: the
// entry's address; at kThunks: four instructions for each site (its thunk); after the
// thunks: each site's return address, the site's own plus 4.
inline constexpr uint64_t kDispatcherBytes = 0x18;
inline constexpr uint64_t kThunks = 0x20;
inline constexpr uint64_t kThunkBytes = 16;
constexpr uint64_t returns_at(uint64_t sites) { return kThunks + sites * kThunkBytes; }

// The registers of a thread that a trampoline changes, but for x17.
struct Regs {
  uint64_t pc, x15, x16;
};

// What the thread's block holds for the entry: ThreadHost's tmp_x15 and tmp_x16, and the
// pc of its fast_uc.
struct Saved {
  uint64_t x15, x16, pc;
};

// A thread that stands `off` bytes into a trampoline of `sites` sites, about to run the
// instruction there, is set back to its site. `returns` is the trampoline's table of
// return addresses. False where `off` is no instruction of the trampoline's, or what the
// thread has there cannot be what a site left (it came some other way): nothing is
// changed then.
//
//   thunk i:     mrs x17, tpidr_el0         dispatcher:  str x15, [x17, #tmp_x15]
//                str x16, [x17, #tmp_x16]                adr x15, returns
//                movz x16, #i                            ldr x16, [x15, x16, lsl #3]
//                b   dispatcher                          str x16, [x17, #fast_uc.pc]
//                                                        ldr x16, entry
//                                                        br  x16
constexpr bool undo(uint64_t off, uint64_t sites, const uint64_t* returns, const Saved& saved, Regs* r) {
  if (off & 3) return false;
  uint64_t back = 0;
  bool x15 = false, x16 = false;
  if (off < kDispatcherBytes) {
    const uint64_t done = off / 4;  // instructions of the dispatcher that have run
    x16 = true;
    x15 = done >= 2;
    if (done <= 2) {
      if (r->x16 >= sites) return false;
      back = returns[r->x16];
    } else {
      back = done == 5 ? saved.pc : r->x16;
    }
  } else if (off >= kThunks && off < returns_at(sites)) {
    back = returns[(off - kThunks) / kThunkBytes];
    x16 = (off - kThunks) % kThunkBytes == 12;
  } else {
    return false;
  }
  if (back < 4) return false;
  if (x15) r->x15 = saved.x15;
  if (x16) r->x16 = saved.x16;
  r->pc = back - 4;
  return true;
}

}  // namespace idroid::fastsvc
