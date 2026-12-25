// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the rules of pthread cancellation as the kernel keeps it (kernel/cancel.h):
// what __pthread_markcancel, __pthread_canceled and __disable_threadsignal do to a thread's
// state and what they answer, and which calls are cancellation points. Not covered: the
// interruption of a blocked call, the signal mask, and libpthread's side; those need a guest
// program (tests/guest/threadcancel.c).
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
  check(c::due(c::kPending | c::kNoSignals), "marked, taking no signals: due");
  check(!c::due(c::kPending | c::kDisabled), "marked but disabled: not due");
  check(!c::due(c::kCanceled), "told already: not due again");
  check(!c::due(c::kDisabled), "disabled only: not due");

  // __pthread_markcancel.
  check(c::mark(0) == (c::kPending | c::kNoSignals), "mark: pending, and no more signals");
  check(c::interrupts(0), "the first mark interrupts the thread's cancellation point");
  check(c::mark(c::kDisabled) == (c::kDisabled | c::kPending | c::kNoSignals),
        "mark while disabled: pending");
  check(!c::interrupts(c::kDisabled), "but it interrupts nothing");
  check(c::mark(c::mark(0)) == c::mark(0), "a second mark changes nothing");
  check(!c::interrupts(c::mark(0)), "and does not interrupt again");
  check(c::mark(c::kCanceled | c::kNoSignals) == (c::kCanceled | c::kNoSignals),
        "mark of a thread that was told already changes nothing");
  check(!c::interrupts(c::kCanceled | c::kNoSignals), "nor interrupts it");
  check(c::interrupts(c::kNoSignals), "what signals the thread takes does not matter to it");

  // __pthread_canceled(0): yes once, for a thread whose cancellation is due.
  {
    const c::Asked none = c::canceled(0, 0);
    check(!none.ok && none.next == 0, "canceled(0), not marked: EINVAL, nothing changes");
    const c::Asked first = c::canceled(c::kPending | c::kNoSignals, 0);
    check(first.ok && first.next == (c::kCanceled | c::kNoSignals), "canceled(0), marked: yes, and told");
    const c::Asked again = c::canceled(first.next, 0);
    check(!again.ok && again.next == first.next, "canceled(0) a second time: EINVAL");
    const c::Asked off = c::canceled(c::kPending | c::kDisabled, 0);
    check(!off.ok && off.next == (c::kPending | c::kDisabled),
          "canceled(0), marked but disabled: EINVAL, and it stays pending");
    const c::Asked sig = c::canceled(c::kPending, 0);
    check(sig.ok && (sig.next & c::kNoSignals), "canceled(0) that says yes: no more signals");
    const c::Asked other = c::canceled(c::kPending, 7);
    check(other.ok && other.next == (c::kCanceled | c::kNoSignals), "any other action asks, as 0 does");
  }

  // __pthread_canceled(1) and (2): cancellation taken or not; never an error.
  {
    const c::Asked off = c::canceled(0, 2);
    check(off.ok && off.next == c::kDisabled, "canceled(2): disabled");
    const c::Asked on = c::canceled(off.next, 1);
    check(on.ok && on.next == 0, "canceled(1): enabled again");
    const c::Asked keep = c::canceled(c::kPending | c::kNoSignals, 2);
    check(keep.ok && keep.next == (c::kPending | c::kNoSignals | c::kDisabled),
          "canceled(2) keeps a mark, which is no longer due");
    check(!c::due(keep.next), "disabled after the mark: not due");
    const c::Asked back = c::canceled(keep.next, 1);
    check(back.ok && c::due(back.next), "enabled again: the mark is due");
    check(c::canceled(c::kCanceled, 1).ok && c::canceled(c::kCanceled, 2).ok,
          "enable and disable succeed whatever the state");
  }

  // __disable_threadsignal, and a thread's way out.
  check(c::disable_signals(0) == (c::kNoSignals | c::kDisabled),
        "disable_threadsignal: no signals, no cancellation");
  // A thread blocks its signals on the host itself, for good once: one another thread marked
  // has that still to do, whether or not it takes cancellation, and so has one that says so.
  check(!c::unmasked(0), "takes signals: nothing to block");
  check(c::unmasked(c::mark(0)), "marked: its signals are still to block");
  check(c::unmasked(c::mark(c::kDisabled)), "marked while disabled: still to block as well");
  check(c::unmasked(c::disable_signals(0)), "disable_threadsignal: still to block");
  check(!c::unmasked(c::mark(0) | c::kMasked), "blocked: nothing more to do");
  check(c::due(c::mark(0) | c::kMasked), "blocking them does not touch a cancellation that is due");
  check(c::mark(c::mark(0) | c::kMasked) == (c::mark(0) | c::kMasked), "a second mark leaves them blocked");
  check(!c::unmasked(c::canceled(c::mark(0) | c::kMasked, 0).next), "told after that: still nothing to do");
  // The thread that marks it interrupts it for that until it was reached once.
  check(!c::unreached(0), "takes signals: no reason to interrupt it");
  check(c::unreached(c::mark(0)) && c::unreached(c::mark(c::kDisabled)),
        "marked, taking cancellation or not: to be interrupted for its signals");
  check(!c::unreached(c::mark(0) | c::kReached) && c::unmasked(c::mark(0) | c::kReached),
        "reached: not interrupted again, and its next call still blocks them for good");
  check(!c::unreached(c::mark(0) | c::kMasked) && !c::unreached(c::disable_signals(0) | c::kMasked),
        "blocked for good: not interrupted any more");
  check(c::due(c::mark(0) | c::kReached) && c::canceled(c::mark(0) | c::kReached, 0).ok,
        "being reached does not touch a cancellation that is due");
  {
    // pthread_cancel, then a cancellation point's EINTR, libsystem's question, pthread_exit.
    uint32_t s = c::mark(0);
    check(c::due(s), "way out: marked, due");
    const c::Asked told = c::canceled(s, 0);
    s = told.next;
    check(told.ok && !c::due(s), "way out: told once, not due any more");
    s = c::disable_signals(s);
    check(!c::due(s) && !c::canceled(s, 0).ok,
          "way out: ending, its cleanup handlers' calls are not interrupted");
    // pthread_testcancel ends a thread without asking the kernel: the mark is still pending
    // when the thread ends, and only __disable_threadsignal keeps its last calls whole.
    uint32_t t = c::disable_signals(c::mark(0));
    check((t & c::kPending) && !c::due(t), "way out by pthread_testcancel: still marked, not due");
    check(c::mark(c::disable_signals(0)) == (c::kNoSignals | c::kDisabled | c::kPending) &&
              !c::interrupts(c::disable_signals(0)),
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
