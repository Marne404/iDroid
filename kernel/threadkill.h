// SPDX-License-Identifier: GPL-3.0-or-later

// What __pthread_kill does with a signal for one thread of the calling process. XNU
// (kern_sig.c) posts it to that thread alone, psignal_uthread: a handler runs on the
// thread, a signal the thread blocks waits for it, and one that is neither caught nor
// ignored does to the process what the signal does by default. libc builds on it:
// raise(sig) is pthread_kill(pthread_self(), sig), and abort() sends itself SIGABRT so.
//
// A caught signal goes to the thread's host thread, where ikernel's handler takes it as it
// takes one from kill(): the host's mask for the thread mirrors the guest's. One nobody
// catches stays with ikernel, which ends the process itself (the host's default would
// end it without ikernel's leave, and without the log saying who asked): at once where
// the thread leaves the signal open, and when the thread opens its mask otherwise.
//
// Not as in XNU: a signal whose default is to stop (SIGTSTP, SIGTTIN, SIGTTOU) and a
// caught signal of a fault (SIGILL, SIGTRAP, SIGFPE, SIGBUS, SIGSEGV, SIGSYS, which are
// ikernel's own on the host) are not sent; and a workqueue thread takes a signal like
// any other, where XNU answers ENOTSUP until the thread allows it. libc's raise() goes on
// to kill(getpid()) after ENOTSUP, which ikernel does not deliver without a handler, so
// that answer would lose the signal. And a thread asleep in sigsuspend with a mask that
// opens a signal nobody catches is not woken for it: the signal waits until it wakes.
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
  kDrop,     // nothing to do: ignored, or a default that is to ignore
  kSend,     // caught: to the thread's host thread
  kEnd,      // nobody catches it and the thread leaves it open: the process ends on it
  kPend,     // nobody catches it and the thread blocks it: pending for the thread
  kProcess,  // SIGKILL and SIGSTOP: nothing of a thread's, as kill() on the process
  kLeft,     // not sent (see above)
};

// `handler` is the guest's sigaction for dsig (0 default, 1 ignored, else caught);
// `deliverable` whether ikernel hands dsig to the host at all, and `blocked` whether the
// thread named blocks dsig now.
constexpr Act decide(int dsig, uint64_t handler, bool deliverable, bool blocked) {
  if (dsig == 9 /*SIGKILL*/ || dsig == 17 /*SIGSTOP*/) return Act::kProcess;
  if (handler == 1) return Act::kDrop;
  if (handler > 1) return deliverable ? Act::kSend : Act::kLeft;
  switch (default_of(dsig)) {
    case Default::kIgnore:
      return Act::kDrop;
    case Default::kStop:
      return Act::kLeft;
    case Default::kEnd:
      return blocked ? Act::kPend : Act::kEnd;
  }
  return Act::kLeft;
}

}  // namespace idroid::threadkill
