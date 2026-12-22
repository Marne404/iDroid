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
// sigsuspend or pselect. A signal the thread leaves open is acted on at once: a caught one
// goes to the thread's host thread, where ikernel's handler takes it as it takes one from
// kill(); one that ends the process ends it from ikernel (the host's default would end it
// without ikernel's leave, and without the log saying who asked).
//
// Not as in XNU: a signal whose default is to stop (SIGTSTP, SIGTTIN, SIGTTOU), SIGEMT
// and a caught signal of a fault (SIGILL, SIGTRAP, SIGFPE, SIGBUS, SIGSEGV, SIGSYS, which
// are ikernel's own on the host) are not sent; and a workqueue thread takes a signal like
// any other, where XNU answers ENOTSUP until the thread allows it. libc's raise() goes on
// to kill(getpid()) after ENOTSUP, which ikernel does not deliver without a handler, so
// that answer would lose the signal.
#pragma once
#include <cstdint>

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

enum class Act {
  kDrop,     // nothing to do: ignored, or open with a default of ignoring
  kSend,     // caught and open: to the thread's host thread
  kEnd,      // open, and nobody catches it: the process ends on it
  kPend,     // blocked by the thread: pending for it
  kProcess,  // SIGKILL and SIGSTOP: nothing of a thread's, as kill() on the process
  kLeft,     // not sent (see above)
};

// `handler` is the guest's sigaction for dsig (0 default, 1 ignored, else caught);
// `deliverable` whether ikernel hands dsig to the host at all, and `blocked` whether the
// thread named blocks dsig now.
constexpr Act decide(int dsig, uint64_t handler, bool deliverable, bool blocked) {
  if (dsig == 9 /*SIGKILL*/ || dsig == 17 /*SIGSTOP*/) return Act::kProcess;
  if (handler == 1) return Act::kDrop;
  if (handler > 1) return !deliverable ? Act::kLeft : blocked ? Act::kPend : Act::kSend;
  switch (default_of(dsig)) {
    case Default::kIgnore:
      // Forgotten at once, blocked or not; only SIGCONT is held like another signal.
      return blocked && dsig == 19 /*SIGCONT*/ ? Act::kPend : Act::kDrop;
    case Default::kStop:
      return Act::kLeft;
    case Default::kEnd:
      return blocked ? Act::kPend : Act::kEnd;
  }
  return Act::kLeft;
}

// Whether setting `handler` for dsig discards what is pending of it: an ignoring action
// does, and so does the default where that is to ignore.
constexpr bool discards_pending(int dsig, uint64_t handler) {
  return handler == 1 || (handler == 0 && default_of(dsig) == Default::kIgnore);
}

// A signal is pending while it has been posted since the last time an action that ignores
// was set for it. Each such action is counted (`discards`), and where a signal is left
// pending, the count at the time is noted with it (`posted_at`). Clearing the pending bit
// alone would not do: ikernel's handler of a host signal sets the bit some time after the
// host gave it the signal, and an action set in between has found nothing to clear.
//
// The note only grows: of two posts the later one decides, whichever is noted last.
inline void note_posted(uint32_t* posted_at, uint32_t discards) {
  uint32_t was = __atomic_load_n(posted_at, __ATOMIC_ACQUIRE);
  while (static_cast<int32_t>(discards - was) > 0 &&
         !__atomic_compare_exchange_n(posted_at, &was, discards, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
  }
}
constexpr bool posted_since(uint32_t posted_at, uint32_t discards) { return posted_at == discards; }

}  // namespace idroid::threadkill
