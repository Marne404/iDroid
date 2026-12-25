// SPDX-License-Identifier: GPL-3.0-or-later

// What __pthread_kill does with a signal for one thread of the calling process. XNU
// (kern_sig.c) posts it to that thread alone, psignal_uthread: a handler runs on the
// thread, a signal the thread blocks waits for it, and one that is neither caught nor
// ignored does to the process what the signal does by default. libc builds on it:
// raise(sig) is pthread_kill(pthread_self(), sig), and abort() sends itself SIGABRT so.
//
// Here a signal the thread blocks stays with ikernel, among the thread's pending signals,
// and what is done about it is what holds when the thread opens its mask: a handler set
// meanwhile takes it, an ignoring action set meanwhile discards it (discards_pending), and
// otherwise its default is taken. The mask is the one the thread waits with while it is in
// sigsuspend or pselect; asleep in __sigwait it blocks every signal, and that wait is given
// the first of its set (kernel/sigwait.h). A signal the thread leaves open is acted on at
// once: a caught one is left pending in the same way and the thread is made to look (a host
// signal of ikernel's own, kPostSignal, which carries nothing: the signal is where ikernel
// put it, and gone from there once an action that ignores is set); one that ends the process
// ends it from ikernel (the host's default would end it without ikernel's leave, and without
// the log saying who asked).
//
// The wake-up is only of use where the thread looks afterwards (wake below). In its own
// code its handler takes what is pending; in a call the call's leave does. Anywhere else
// it is handed on to where the thread is back in its own code: the handler of another host
// signal returns there with the mask of that place, so the wake-up waits with the host
// until then; a call that came by a branch has a last look of its own, which is run again.
//
// Not as in XNU: a default of stopping (SIGTSTP, SIGTTIN, SIGTTOU) and SIGEMT's are not
// taken; a caught SIGEMT, SIGINFO or signal of a fault (SIGILL, SIGTRAP, SIGFPE, SIGBUS,
// SIGSEGV, SIGSYS, which are ikernel's own on the host) is not sent to a thread that has it
// open; a stop and a SIGCONT that wait do not take each other back; and a workqueue thread
// takes a signal like any other, where XNU answers ENOTSUP until the thread allows it.
// libc's raise() goes on to kill(getpid()) after ENOTSUP, which ikernel does not deliver
// without a handler, so that answer would lose the signal.
#pragma once
#include <cstdint>

#include "sigwait.h"

namespace idroid::threadkill {

// A signal's default action in XNU (sigprop in bsd/sys/signalvar.h).
enum class Default { kEnd, kIgnore, kStop };

constexpr Default default_of(int dsig) {
  switch (dsig) {
    case 16 /*SIGURG*/: case 19 /*SIGCONT*/: case 20 /*SIGCHLD*/: case 23 /*SIGIO*/:
    case 28 /*SIGWINCH*/: case 29 /*SIGINFO*/:
      return Default::kIgnore;
    case 17 /*SIGSTOP*/: case 18 /*SIGTSTP*/: case 21 /*SIGTTIN*/: case 22 /*SIGTTOU*/:
      return Default::kStop;
    default:
      return Default::kEnd;
  }
}

// A default that ikernel does not take: a stop, and the end on SIGEMT, for which the host
// has no signal.
constexpr bool not_taken(int dsig) {
  return default_of(dsig) == Default::kStop || dsig == 7 /*SIGEMT*/;
}

enum class Act {
  kDrop,     // nothing to do: ignored, or open with a default of ignoring
  kSend,     // caught and open: pending for the thread, which is made to look
  kEnd,      // open, and nobody catches it: the process ends on it
  kPend,     // blocked by the thread: pending for it
  kProcess,  // SIGKILL and SIGSTOP: nothing of a thread's, as kill() on the process
  kLeft,     // not sent (see above)
};

// `handler` is the guest's sigaction for dsig (0 default, 1 ignored, else caught);
// `deliverable` whether ikernel hands dsig to the host at all, and `blocked` whether the
// thread named blocks dsig now. In XNU's order (psignal_internal): what the process ignores
// is forgotten at once, blocked or not, but never SIGCONT, not even set to SIG_IGN; a
// signal the thread blocks is held whatever its action, since a __sigwait may take it; and
// only one that is open is asked for its action.
constexpr Act decide(int dsig, uint64_t handler, bool deliverable, bool blocked) {
  if (dsig == 9 /*SIGKILL*/ || dsig == 17 /*SIGSTOP*/) return Act::kProcess;
  if (sigwait::ignores(dsig, handler, false)) return Act::kDrop;
  if (blocked) return Act::kPend;
  if (handler > 1) return deliverable ? Act::kSend : Act::kLeft;
  if (dsig == 19 /*SIGCONT*/) return Act::kDrop;  // its default, and SIG_IGN
  return not_taken(dsig) ? Act::kLeft : Act::kEnd;
}

// Whether the thread named is made to look at what was left pending for it: one that has
// the signal open, and one asleep in __sigwait whose signal it is (`given`, sigwait::takes).
constexpr bool wakes(Act act, bool given) {
  return act == Act::kSend || (act == Act::kPend && given);
}

// What the handler of the wake-up does about a pending signal the thread has open, with
// the action that holds then. `sent` says the signal is one __pthread_kill left.
enum class Open {
  kRun,    // caught: its handler runs
  kEnd,    // __pthread_kill's, and nobody catches it any more: the process ends on it
  kLeave,  // neither: left for the thread's next call
};

constexpr Open open_in_guest(int dsig, uint64_t handler, bool sent) {
  if (handler > 1) return Open::kRun;
  return sent && handler == 0 && default_of(dsig) == Default::kEnd ? Open::kEnd : Open::kLeave;
}

// Where the wake-up finds the thread it was sent to.
enum class Wake {
  kTake,   // in its own code: the handler takes what is pending and open
  kLeave,  // in a call, or on the way into one: the call's leave looks
  kAgain,  // past the last look of a call that came by a branch: that look is run again
  kHold,   // in the handler of another host signal, outside a call: kept with the host
};

// `past_look` and `handler` say where the thread is while it is neither in its own code
// nor in a call: past that last look, or in a handler of ikernel's.
constexpr Wake wake(bool guest, bool call, bool past_look, bool handler) {
  if (guest) return Wake::kTake;
  if (call) return Wake::kLeave;
  if (past_look) return Wake::kAgain;
  return handler ? Wake::kHold : Wake::kLeave;
}

// What a thread blocks while a handler for dsig runs: what it blocked where the signal
// was taken, what the action blocks, and the signal itself unless the action says not
// (SA_NODEFER). Where the signal ended a sigsuspend or pselect, `blocked` is the mask of
// that wait and not the thread's own from before it, which is the one the handler returns
// to: XNU's sigsuspend leaves its mask in force and postsig adds to it, so a signal the
// wait held back stays held back until the handler is done. SIGKILL and SIGSTOP are never
// blocked.
constexpr uint32_t handler_mask(uint32_t blocked, uint32_t action_mask, bool nodefer, int dsig) {
  const uint32_t mask = blocked | action_mask | (nodefer ? 0 : 1u << (dsig - 1));
  return mask & ~((1u << (9 - 1)) | (1u << (17 - 1)));
}

// Whether setting `handler` for dsig discards what is pending of it: an ignoring action
// does, and so does the default where that is to ignore.
constexpr bool discards_pending(int dsig, uint64_t handler) {
  return handler == 1 || (handler == 0 && default_of(dsig) == Default::kIgnore);
}

// Whether nothing is done with this action when a mask opens on a pending signal, which
// therefore ends no wait.
constexpr bool does_nothing(int dsig, uint64_t handler) {
  return discards_pending(dsig, handler) || (handler == 0 && not_taken(dsig));
}

}  // namespace idroid::threadkill
