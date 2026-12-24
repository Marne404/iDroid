// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of what __pthread_kill does with a signal, and its thread with the wake-up
// (kernel/threadkill.h). Not covered: the delivery itself, which is the host's and needs a
// guest program (tests/guest/threadkill.c).
//   scripts/test-host.sh
#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "../../kernel/threadkill.h"

using idroid::threadkill::Act;
using idroid::threadkill::decide;
using idroid::threadkill::discards_pending;
using idroid::threadkill::Default;
using idroid::threadkill::default_of;
using idroid::threadkill::Open;
using idroid::threadkill::open_in_guest;
using idroid::threadkill::Wake;
using idroid::threadkill::wake;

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
  // Ignored: dropped, whatever the signal's default and the thread's mask.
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
  // A default of stopping is not sent.
  for (int dsig : {18, 21, 22})
    check(decide(dsig, kDefault, true, false) == Act::kLeft, "a stop is not sent");

  // SIGKILL and SIGSTOP have no handler and no mask: the process's, whatever is recorded.
  for (uint64_t handler : {kDefault, kIgnored, kCaught}) {
    check(decide(9, handler, false, false) == Act::kProcess, "SIGKILL is the process's");
    check(decide(17, handler, false, true) == Act::kProcess, "SIGSTOP is the process's");
  }
  // The signals of faults are ikernel's own on the host: a caught one is not sent, one
  // nobody catches ends the process like any other.
  for (int dsig : {4, 5, 8, 10, 11, 12}) {
    check(decide(dsig, kCaught, false, false) == Act::kLeft, "a caught fault signal is not sent");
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

  if (failures) {
    fprintf(stderr, "threadkilltest: %d failed\n", failures);
    return 1;
  }
  printf("threadkilltest: all ok\n");
  return 0;
}
