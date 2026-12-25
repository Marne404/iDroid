// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of what __pthread_kill does with a signal, and its thread with the wake-up
// (kernel/threadkill.h), and of what puts a thread that a handler finds in the trampoline
// of a system call back in front of the call (kernel/fastsvc.h). Not covered: the delivery
// itself, which is the host's and needs a guest program (tests/guest/threadkill.c).
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "../../kernel/fastsvc.h"
#include "../../kernel/threadkill.h"

namespace fastsvc = idroid::fastsvc;
using idroid::threadkill::Act;
using idroid::threadkill::decide;
using idroid::threadkill::discards_pending;
using idroid::threadkill::does_nothing;
using idroid::threadkill::Default;
using idroid::threadkill::default_of;
using idroid::threadkill::handler_mask;
using idroid::threadkill::Open;
using idroid::threadkill::open_in_guest;
using idroid::threadkill::Wake;
using idroid::threadkill::wake;
using idroid::threadkill::wakes;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

constexpr uint64_t kDefault = 0, kIgnored = 1, kCaught = 0x100004000;

// A thread on its way through a trampoline of three sites, as the instructions
// loader.cpp emits leave it: `steps` of the ten between site `i` and the entry have run.
// (x17 is the trampoline's own and not followed.)
constexpr uint64_t kSites = 3;
constexpr uint64_t kReturns[kSites] = {0x180001004, 0x180002008, 0x18000300c};
constexpr uint64_t kTrampoline = 0x1a0000000, kEntry = 0x7000001000;
struct InCall {
  fastsvc::Regs regs;
  fastsvc::Saved saved;
};
static InCall run_trampoline(uint64_t i, int steps, const fastsvc::Regs& at_site, const fastsvc::Saved& stale) {
  InCall c{at_site, stale};
  const uint64_t thunk = kTrampoline + fastsvc::kThunks + i * fastsvc::kThunkBytes;
  c.regs.pc = thunk;
  for (int step = 0; step < steps; ++step) {
    switch (step) {
      case 0: break;                                // mrs x17, tpidr_el0
      case 1: c.saved.x16 = c.regs.x16; break;      // str x16, [x17, #tmp_x16]
      case 2: c.regs.x16 = i; break;                // movz x16, #i
      case 3: break;                                // b dispatcher
      case 4: c.saved.x15 = c.regs.x15; break;      // str x15, [x17, #tmp_x15]
      case 5: c.regs.x15 = kTrampoline + fastsvc::returns_at(kSites); break;  // adr x15, returns
      case 6: c.regs.x16 = kReturns[c.regs.x16]; break;                        // ldr x16, [x15, x16, lsl #3]
      case 7: c.saved.pc = c.regs.x16; break;       // str x16, [x17, #fast_uc.pc]
      case 8: c.regs.x16 = kEntry; break;           // ldr x16, entry
    }
    c.regs.pc = step < 3 ? thunk + 4 * (step + 1) : kTrampoline + 4 * (step - 3);
  }
  return c;
}

int main() {
  // XNU's sigprop: what each signal does when nobody catches it.
  for (int dsig : {1, 2, 3, 6, 13, 14, 15, 24, 25, 26, 27, 30, 31})
    check(default_of(dsig) == Default::kEnd, "a signal that ends the process");
  for (int dsig : {16, 19, 20, 23, 28, 29})
    check(default_of(dsig) == Default::kIgnore, "a signal ignored by default");
  for (int dsig : {17, 18, 21, 22}) check(default_of(dsig) == Default::kStop, "a signal that stops");

  // Caught: to the thread that leaves it open. One the thread blocks stays pending with
  // ikernel and not with the host, whose own default would be taken if the handler were
  // gone by the time the mask opens (SIGIO ends a process there, and is ignored here).
  for (int dsig : {6, 15, 23, 30, 31}) {
    check(decide(dsig, kCaught, true, false) == Act::kSend, "caught and open goes to the thread");
    check(decide(dsig, kCaught, true, true) == Act::kPend, "caught and blocked waits");
  }
  // Ignored: dropped, whatever the signal's default and the thread's mask; but for SIGCONT,
  // which XNU never counts among the ignored: a thread that blocks it holds it.
  for (int dsig : {15, 30, 23, 11})
    for (bool blocked : {false, true})
      check(decide(dsig, kIgnored, dsig != 11, blocked) == Act::kDrop, "ignored is dropped");

  // Not caught: SIGTERM and SIGABRT end the process where the thread leaves them open,
  check(decide(15, kDefault, true, false) == Act::kEnd, "raise(SIGTERM) ends the process");
  check(decide(6, kDefault, true, false) == Act::kEnd, "abort's SIGABRT ends the process");
  // and wait for the thread that blocks them: never the host's to end the process on.
  check(decide(15, kDefault, true, true) == Act::kPend, "a blocked SIGTERM waits");
  check(decide(6, kDefault, true, true) == Act::kPend, "a blocked SIGABRT waits");
  for (int dsig : {1, 2, 3, 6, 13, 14, 15, 24, 25, 26, 27, 30, 31})
    for (bool blocked : {false, true})
      check(decide(dsig, kDefault, true, blocked) != Act::kSend, "an uncaught end is not the host's");
  // A default of ignoring sends nothing, to any thread: the host would end the process
  // on SIGIO. It is forgotten at once even where the thread blocks it, so that a handler
  // set afterwards does not see it; only SIGCONT is held like another signal.
  for (int dsig : {16, 19, 20, 23, 28, 29})
    check(decide(dsig, kDefault, dsig != 29, false) == Act::kDrop, "a default of ignoring sends nothing");
  for (int dsig : {16, 20, 23, 28, 29})
    check(decide(dsig, kDefault, dsig != 29, true) == Act::kDrop, "a default of ignoring is not held");
  check(decide(19, kDefault, true, true) == Act::kPend, "a blocked SIGCONT is held");
  check(decide(19, kIgnored, true, true) == Act::kPend, "a blocked SIGCONT is held though it is ignored");
  check(decide(19, kIgnored, true, false) == Act::kDrop, "an open SIGCONT that is ignored does nothing");
  // A default of stopping, and SIGEMT's, is not taken where the thread has the signal open.
  for (int dsig : {18, 21, 22, 7})
    check(decide(dsig, kDefault, dsig != 7, false) == Act::kLeft, "a stop and SIGEMT are not sent");
  // Any signal the process does not ignore is held for a thread that blocks it, whatever
  // would be done with it: a sigwait may take it.
  for (int dsig = 1; dsig <= 31; ++dsig) {
    if (dsig == 9 || dsig == 17) continue;
    for (bool deliverable : {false, true}) {
      check(decide(dsig, kCaught, deliverable, true) == Act::kPend, "caught and blocked is held");
      check(decide(dsig, kDefault, deliverable, true) ==
                (default_of(dsig) == Default::kIgnore && dsig != 19 ? Act::kDrop : Act::kPend),
            "not caught and blocked is held, but for a default of ignoring");
    }
  }

  // SIGKILL and SIGSTOP have no handler and no mask: the process's, whatever is recorded.
  for (uint64_t handler : {kDefault, kIgnored, kCaught}) {
    check(decide(9, handler, false, false) == Act::kProcess, "SIGKILL is the process's");
    check(decide(17, handler, false, true) == Act::kProcess, "SIGSTOP is the process's");
  }
  // The signals of faults are ikernel's own on the host: a caught one is not sent, one
  // nobody catches ends the process like any other.
  for (int dsig : {4, 5, 8, 10, 11, 12}) {
    check(decide(dsig, kCaught, false, false) == Act::kLeft, "a caught fault signal is not sent to a thread that has it open");
    check(decide(dsig, kDefault, false, false) == Act::kEnd, "an uncaught fault signal ends the process");
    check(decide(dsig, kDefault, false, true) == Act::kPend, "a blocked fault signal waits");
  }

  // Setting an action that ignores forgets what is pending of the signal: SIG_IGN for any
  // signal, and the default where that is to ignore. A handler, and a default that ends
  // or stops, keep it.
  for (int dsig = 1; dsig <= 31; ++dsig) {
    check(discards_pending(dsig, kIgnored), "SIG_IGN forgets a pending signal");
    check(!discards_pending(dsig, kCaught), "a handler keeps a pending signal");
    check(discards_pending(dsig, kDefault) == (default_of(dsig) == Default::kIgnore),
          "the default forgets a pending signal where it ignores");
  }
  check(discards_pending(23, kDefault), "SIG_DFL for SIGIO forgets a pending one");
  check(!discards_pending(6, kDefault), "SIG_DFL for SIGABRT keeps a pending one");
  check(!discards_pending(15, kDefault), "SIG_DFL for SIGTERM keeps a pending one");

  // What does nothing as a mask opens on it ends no wait: that, and a default that is not
  // taken.
  for (int dsig = 1; dsig <= 31; ++dsig) {
    check(does_nothing(dsig, kIgnored) && !does_nothing(dsig, kCaught), "an ignored signal ends no wait, a caught one does");
    const bool nothing = dsig == 7 || default_of(dsig) != Default::kEnd;
    check(does_nothing(dsig, kDefault) == nothing, "nor one whose default ignores, stops or is SIGEMT's");
  }

  // The wake-up in the thread's own code: a caught signal runs its handler, whoever left
  // it pending. One __pthread_kill left whose action is the default by now ends the
  // process where that default ends it (the handler was taken away after the send, or a
  // handler for one run has had its run on another thread); where the default ignores or
  // stops it is left, and so is one the host handed over, of which nothing says it is
  // still a signal.
  for (int dsig = 1; dsig <= 31; ++dsig) {
    for (bool sent : {false, true}) {
      check(open_in_guest(dsig, kCaught, sent) == Open::kRun, "a caught signal runs its handler");
      check(open_in_guest(dsig, kIgnored, sent) == Open::kLeave, "an ignored signal ends nothing");
    }
    check(open_in_guest(dsig, kDefault, false) == Open::kLeave, "a host signal without a handler is left");
    check((open_in_guest(dsig, kDefault, true) == Open::kEnd) == (default_of(dsig) == Default::kEnd),
          "a sent signal ends the process where its default does");
  }
  check(open_in_guest(31, kDefault, true) == Open::kEnd, "SIGUSR2 set back to its default ends the process");
  check(open_in_guest(6, kDefault, true) == Open::kEnd, "SIGABRT set back to its default ends the process");
  check(open_in_guest(23, kDefault, true) == Open::kLeave, "SIGIO set back to its default does nothing");
  check(open_in_guest(18, kDefault, true) == Open::kLeave, "SIGTSTP set back to its default is left");

  // Where the wake-up finds its thread. In the thread's own code it is taken, whatever
  // else is said of the place.
  for (bool call : {false, true})
    for (bool past_look : {false, true})
      for (bool handler : {false, true})
        check(wake(true, call, past_look, handler) == Wake::kTake, "in guest code the signal is taken");
  // In a call the leave looks: the wake-up only ends the wait, also where it comes in
  // the handler of a fault the call took.
  for (bool past_look : {false, true})
    for (bool handler : {false, true})
      check(wake(false, true, past_look, handler) == Wake::kLeave, "in a call the leave looks");
  // Outside both nothing ahead is certain to look, but for a call that came by a branch
  // and is on its way in or out, short of its last look.
  check(wake(false, false, false, false) == Wake::kLeave, "short of the last look it is left to that");
  check(wake(false, false, true, false) == Wake::kAgain, "past the last look that is made again");
  // A handler of another host signal (a suspended thread stands in one) goes back by the
  // host's sigreturn: the wake-up is kept for that. A place past the last look is no
  // handler's, and is set back even if the mask said otherwise: there no sigreturn comes.
  check(wake(false, false, false, true) == Wake::kHold, "in another handler it is kept with the host");
  check(wake(false, false, true, true) == Wake::kAgain, "past the last look it is never kept");

  // Who is sent the wake-up: a thread that has the signal open, and one asleep in __sigwait,
  // which blocks every signal for that time, for the one that wait is given.
  check(wakes(Act::kSend, false), "a thread with the signal open is made to look");
  check(!wakes(Act::kPend, false), "one that blocks it is not");
  check(wakes(Act::kPend, true), "unless it waits for the signal in sigwait");
  check(!wakes(Act::kDrop, true) && !wakes(Act::kLeft, true) && !wakes(Act::kProcess, true),
        "a signal that is not left with the thread wakes no wait for it");
  check(wakes(decide(30, 0, true, true), true), "sigwait: a signal that would end the process is left for the wait");
  check(wakes(decide(19, 0, true, true), true), "sigwait: so is a SIGCONT with its default");
  check(!wakes(decide(20, 0, true, true), true) && !wakes(decide(30, 1, true, true), true),
        "sigwait: a signal the process ignores is forgotten, as XNU forgets it when it is sent");

  // The mask a handler runs under: what the thread blocked where the signal was taken,
  // what the action blocks, and the signal itself unless the action says not.
  constexpr uint32_t kUsr1 = 1u << 29, kUsr2 = 1u << 30, kTerm = 1u << 14, kHup = 1u << 0;
  check(handler_mask(0, 0, false, 30) == kUsr1, "a handler's own signal is held back while it runs");
  check(handler_mask(0, 0, true, 30) == 0, "but for SA_NODEFER");
  check(handler_mask(kHup, kUsr2, false, 30) == (kHup | kUsr2 | kUsr1), "with the thread's mask and the action's");
  check(handler_mask(kHup, kUsr2, true, 30) == (kHup | kUsr2), "SA_NODEFER takes none of those away");
  check(handler_mask(kUsr1, 0, true, 30) == kUsr1, "nor a signal the thread blocked itself");
  // A signal that ended a sigsuspend or pselect: its handler runs under the wait's mask,
  // so a SIGTERM the wait held back does not come before the handler, though the thread's
  // own mask from before the wait (0 here, which is what the handler returns to) has it
  // open.
  check(handler_mask(kTerm, 0, false, 30) & kTerm, "a signal the wait held back is held back for the handler");
  check(!(handler_mask(0, 0, false, 30) & kTerm), "which the mask from before the wait would not do");
  check(handler_mask(~0u, ~0u, false, 30) == (~0u & ~((1u << 8) | (1u << 16))), "SIGKILL and SIGSTOP are never blocked");

  // A thread that a handler finds in a trampoline is set back to the site it came from,
  // with the registers the site left: wherever among the ten instructions it stands, for
  // every site, and whatever an earlier call left in the thread's block.
  {
    const fastsvc::Regs at_site{0, 0x1515151515151515, 39 /* the call's number */};
    const fastsvc::Saved stale{0xdead15, 0xdead16, 0xdeadbc};
    bool all = true;
    for (uint64_t i = 0; i < kSites; ++i) {
      for (int steps = 0; steps <= 9; ++steps) {
        InCall c = run_trampoline(i, steps, at_site, stale);
        const bool undone = fastsvc::undo(c.regs.pc - kTrampoline, kSites, kReturns, c.saved, &c.regs);
        all = all && undone && c.regs.pc == kReturns[i] - 4 && c.regs.x15 == at_site.x15 && c.regs.x16 == at_site.x16;
      }
    }
    check(all, "from every instruction of a trampoline the thread is back at its site as it left it");
    // No instruction of the trampoline's, and a thread that cannot have come from a site.
    fastsvc::Regs r{0, 1, 2};
    const fastsvc::Regs same = r;
    auto unchanged = [&] { return r.pc == same.pc && r.x15 == same.x15 && r.x16 == same.x16; };
    check(!fastsvc::undo(fastsvc::kDispatcherBytes, kSites, kReturns, stale, &r) && unchanged(),
          "the entry's address in a trampoline is no instruction");
    check(!fastsvc::undo(fastsvc::kDispatcherBytes + 4, kSites, kReturns, stale, &r) && unchanged(),
          "nor is its second half");
    check(!fastsvc::undo(fastsvc::returns_at(kSites), kSites, kReturns, stale, &r) && unchanged(),
          "nor are the return addresses");
    check(!fastsvc::undo(fastsvc::kThunks + 2, kSites, kReturns, stale, &r) && unchanged(), "nor half an instruction");
    r.x16 = kSites;
    check(!fastsvc::undo(0, kSites, kReturns, stale, &r) && r.x16 == kSites, "a site the trampoline has not is none");
  }

  if (failures) {
    fprintf(stderr, "threadkilltest: %d failed\n", failures);
    return 1;
  }
  printf("threadkilltest: all ok\n");
  return 0;
}
