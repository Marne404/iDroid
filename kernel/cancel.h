// SPDX-License-Identifier: GPL-3.0-or-later

// pthread cancellation as the kernel sees it. libpthread keeps its own record of a thread's
// cancel state and asks the kernel for three things: __pthread_markcancel(thread port) from
// pthread_cancel, __pthread_canceled(action) from pthread_setcancelstate and from libsystem's
// error path after a cancellable call fails with EINTR, and __disable_threadsignal from
// pthread_exit. XNU keeps the answers in flags of the thread (UT_CANCEL, UT_CANCELED,
// UT_CANCELDISABLE; bsd/kern/kern_sig.c); they are the bits here, in one word of the thread's
// (ThreadHost::cancel), and the functions are their rules.
#pragma once
#include <cstdint>

#include "gen/trap_names.inc"

namespace idroid::cancel {

inline constexpr uint32_t kPending = 1;   // marked, and not acted on yet
inline constexpr uint32_t kCanceled = 2;  // the thread was told so, and is ending for it
inline constexpr uint32_t kDisabled = 4;  // the thread does not take cancellation now

// Whether a cancellation point ends with EINTR instead of doing its work: marked, not
// disabled, and not told yet.
constexpr bool due(uint32_t s) { return s == kPending; }

// __pthread_markcancel on a thread in state `s`. Only the first mark counts.
constexpr uint32_t mark(uint32_t s) { return s & (kPending | kCanceled) ? s : s | kPending; }

// Whether that mark also interrupts the cancellation point the thread is waiting in: the
// first one, of a thread that takes cancellation.
constexpr bool interrupts(uint32_t s) { return s == 0; }

// __pthread_canceled(action) by the thread itself. 1 takes cancellation again, 2 stops taking
// it, and any other action (libsystem passes 0) asks "am I canceled?": yes, once, for a
// thread whose cancellation is due, which is told with it; `ok` false is EINVAL.
struct Asked {
  uint32_t next;
  bool ok;
};
constexpr Asked canceled(uint32_t s, int action) {
  if (action == 1) return {s & ~kDisabled, true};
  if (action == 2) return {s | kDisabled, true};
  if (!due(s)) return {s, false};
  return {kCanceled, true};
}

// __disable_threadsignal by the thread itself, as it begins to end: no cancellation from here
// on. In XNU that is half of it. The other half is UT_NO_SIGMASK, which a mark sets as well:
// a signal that is sent to the process from then on goes to another thread. ikernel does not
// do that: the host hands a signal of the process's to a thread that is ending, or marked, as
// to any other, and its handler runs there.
constexpr uint32_t disable(uint32_t s) { return s | kDisabled; }

inline constexpr uint64_t kUlfWaitCancelPoint = 0x00020000;  // bsd/sys/ulock.h

// The cancellation points among the BSD calls; `a0` is a call's first argument. Most test for
// cancellation before they begin (XNU's __pthread_testcancel(1) first thing): every call that
// has a _nocancel twin, which is the same call without the test, four that have none
// (connectx, disconnectx, peeloff and fdatasync), and a ulock wait that asks for it
// (pthread_join's, and a condition wait over a ulock mutex). Two test only where they
// would wait, after what they do first (__pthread_testcancel(0)): __semwait_signal, and
// psynch_cvwait, which has no twin. A mark interrupts a thread in any of them, and in no
// other call: XNU keeps UT_NOTCANCELPT set through a call until it tests.
//
// A call that ends at entry fails with EINTR as any call fails, the carry set. That holds
// for a ulock wait with ULF_NO_ERRNO too: XNU's test leaves through unix_syscall_return
// before sys_ulock_wait2 has begun, and so never reaches the place where that flag turns
// an error into a negative result. A ulock wait interrupted later, while it sleeps, does
// answer -EINTR there (bsd.cpp's ulock_result).
enum class Point : uint8_t { kNone, kEntry, kWait };
constexpr Point point(int n, uint64_t a0) {
  switch (n) {
    case gen::B_read: case gen::B_write: case gen::B_open: case gen::B_close:
    case gen::B_wait4: case gen::B_recvmsg: case gen::B_sendmsg: case gen::B_recvfrom:
    case gen::B_accept: case gen::B_msync: case gen::B_fcntl: case gen::B_select:
    case gen::B_fsync: case gen::B_connect: case gen::B_sigsuspend: case gen::B_readv:
    case gen::B_writev: case gen::B_sendto: case gen::B_pread: case gen::B_pwrite:
    case gen::B_waitid: case gen::B_poll: case gen::B_msgsnd: case gen::B_msgrcv:
    case gen::B_sem_wait: case gen::B_aio_suspend: case gen::B___sigwait: case gen::B_pselect:
    case gen::B_openat: case gen::B_preadv: case gen::B_pwritev:
    case gen::B_connectx: case gen::B_disconnectx: case gen::B_peeloff: case gen::B_fdatasync:
      return Point::kEntry;
    case gen::B_ulock_wait: case gen::B_ulock_wait2:
      return a0 & kUlfWaitCancelPoint ? Point::kEntry : Point::kNone;
    case gen::B___semwait_signal: case gen::B_psynch_cvwait:
      return Point::kWait;
    default:
      return Point::kNone;
  }
}

}  // namespace idroid::cancel
