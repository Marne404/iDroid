// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the rules of pthread cancellation as the kernel keeps it (kernel/cancel.h):
// what __pthread_markcancel, __pthread_canceled and __disable_threadsignal do to a thread's
// state and what they answer, and which calls are cancellation points. Not covered: the
// interruption of a blocked call and libpthread's side, which need a guest program
// (tests/guest/threadcancel.c).
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../../kernel/cancel.h"

namespace c = idroid::cancel;
namespace gen = idroid::gen;
using Point = c::Point;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static int number_of(const char* name) {
  for (int n = 0; n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]); ++n)
    if (gen::kBsd[n].name && strcmp(gen::kBsd[n].name, name) == 0) return n;
  return -1;
}

int main() {
  // When a cancellation point ends with EINTR.
  check(!c::due(0), "a thread nobody marked is not due");
  check(c::due(c::kPending), "marked: due");
  check(!c::due(c::kPending | c::kDisabled), "marked but disabled: not due");
  check(!c::due(c::kCanceled), "told already: not due again");
  check(!c::due(c::kDisabled), "disabled only: not due");

  // __pthread_markcancel.
  check(c::mark(0) == c::kPending, "mark: pending");
  check(c::interrupts(0), "the first mark interrupts the thread's cancellation point");
  check(c::mark(c::kDisabled) == (c::kDisabled | c::kPending), "mark while disabled: pending");
  check(!c::interrupts(c::kDisabled), "but it interrupts nothing");
  check(c::mark(c::kPending) == c::kPending, "a second mark changes nothing");
  check(!c::interrupts(c::kPending), "and does not interrupt again");
  check(c::mark(c::kCanceled) == c::kCanceled, "mark of a thread that was told already changes nothing");
  check(!c::interrupts(c::kCanceled), "nor interrupts it");

  // __pthread_canceled(0): yes once, for a thread whose cancellation is due.
  {
    const c::Asked none = c::canceled(0, 0);
    check(!none.ok && none.next == 0, "canceled(0), not marked: EINVAL, nothing changes");
    const c::Asked first = c::canceled(c::kPending, 0);
    check(first.ok && first.next == c::kCanceled, "canceled(0), marked: yes, and told");
    const c::Asked again = c::canceled(first.next, 0);
    check(!again.ok && again.next == first.next, "canceled(0) a second time: EINVAL");
    const c::Asked off = c::canceled(c::kPending | c::kDisabled, 0);
    check(!off.ok && off.next == (c::kPending | c::kDisabled),
          "canceled(0), marked but disabled: EINVAL, and it stays pending");
    const c::Asked other = c::canceled(c::kPending, 7);
    check(other.ok && other.next == c::kCanceled, "any other action asks, as 0 does");
  }

  // __pthread_canceled(1) and (2): cancellation taken or not; never an error.
  {
    const c::Asked off = c::canceled(0, 2);
    check(off.ok && off.next == c::kDisabled, "canceled(2): disabled");
    const c::Asked on = c::canceled(off.next, 1);
    check(on.ok && on.next == 0, "canceled(1): enabled again");
    const c::Asked keep = c::canceled(c::kPending, 2);
    check(keep.ok && keep.next == (c::kPending | c::kDisabled) && !c::due(keep.next),
          "canceled(2) keeps a mark, which is no longer due");
    const c::Asked back = c::canceled(keep.next, 1);
    check(back.ok && c::due(back.next), "enabled again: the mark is due");
    check(c::canceled(c::kCanceled, 1).ok && c::canceled(c::kCanceled, 2).ok,
          "enable and disable succeed whatever the state");
  }

  // A thread's way out.
  {
    // pthread_cancel, then a cancellation point's EINTR, libsystem's question, pthread_exit.
    const c::Asked told = c::canceled(c::mark(0), 0);
    const uint32_t s = c::disable(told.next);
    check(told.ok && !c::due(told.next), "way out: told once, not due any more");
    check(!c::due(s) && !c::canceled(s, 0).ok,
          "way out: ending, its cleanup handlers' calls are not interrupted");
    // pthread_testcancel ends a thread without asking the kernel: the mark is still pending
    // when the thread ends, and only __disable_threadsignal keeps its last calls whole.
    const uint32_t t = c::disable(c::mark(0));
    check((t & c::kPending) && !c::due(t), "way out by pthread_testcancel: still marked, not due");
    check(!c::due(c::mark(c::disable(0))) && !c::interrupts(c::disable(0)),
          "mark of a thread that is ending: nothing to interrupt");
  }

  // The cancellation points: the calls that have a _nocancel twin, of which __semwait_signal
  // tests where it would wait, as psynch_cvwait does, and never the twins themselves. Four
  // more test in XNU and have no twin.
  {
    bool twins_ok = true;
    int points = 0;
    for (int n = 0; n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]); ++n) {
      const char* name = gen::kBsd[n].name;
      if (!name) continue;
      if (n == gen::B_ulock_wait || n == gen::B_ulock_wait2 || n == gen::B_psynch_cvwait) continue;
      const bool alone = n == gen::B_connectx || n == gen::B_disconnectx || n == gen::B_peeloff ||
                         n == gen::B_fdatasync;
      char twin[80];
      snprintf(twin, sizeof twin, "%s_nocancel", name);
      const Point want = alone ? Point::kEntry
                         : number_of(twin) < 0 ? Point::kNone
                         : n == gen::B___semwait_signal ? Point::kWait : Point::kEntry;
      if (c::point(n, 0) != want || c::point(n, ~0ull) != want) {
        fprintf(stderr, "  %s (%d): point %d, twin %d\n", name, n, static_cast<int>(c::point(n, 0)),
                number_of(twin));
        twins_ok = false;
      }
      points += want != Point::kNone;
    }
    check(twins_ok, "a call is a cancellation point if it has a _nocancel twin, or is one of the four without");
    check(points == 36, "36 such calls");
  }
  check(c::point(gen::B_read, 0) == Point::kEntry && c::point(gen::B_read_nocancel, 0) == Point::kNone,
        "read is one, read_nocancel is not");
  check(c::point(gen::B___semwait_signal, 0) == Point::kWait && c::point(gen::B_psynch_cvwait, 0) == Point::kWait,
        "__semwait_signal and psynch_cvwait test where they wait, not before they begin");
  check(c::point(gen::B___semwait_signal_nocancel, 0) == Point::kNone, "__semwait_signal_nocancel is none");
  {
    bool none = true;
    for (int n : {gen::B___pthread_canceled, gen::B___disable_threadsignal, gen::B_bsdthread_terminate,
                  gen::B_kevent, gen::B_psynch_mutexwait})
      none = none && c::point(n, 0) == Point::kNone;
    check(none, "the calls a canceled thread ends with are not cancellation points, nor is a mutex's wait");
  }
  check(c::point(gen::B_ulock_wait, 2) == Point::kNone && c::point(gen::B_ulock_wait2, 2 | 0x01000000) == Point::kNone,
        "a ulock wait is not one");
  check(c::point(gen::B_ulock_wait, 2 | c::kUlfWaitCancelPoint) == Point::kEntry &&
            c::point(gen::B_ulock_wait2, 2 | 0x01000000 | c::kUlfWaitCancelPoint) == Point::kEntry,
        "a ulock wait with ULF_WAIT_CANCEL_POINT is (pthread_join)");

  if (failures) {
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  puts("PASS");
  return 0;
}
