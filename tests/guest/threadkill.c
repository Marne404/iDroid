// SPDX-License-Identifier: GPL-3.0-or-later

// pthread_kill sends its signal to the one thread it names: the handler runs on that
// thread, a signal the thread blocks waits for it alone, and a call it sleeps in comes
// back with EINTR. A signal nobody catches does to the process what it does by default,
// whichever thread was named, and once the thread opens its mask if it blocked it.
// raise() is pthread_kill(pthread_self()) in Apple's libc and abort() ends through it,
// so a raised signal that is caught runs its handler before raise returns, and an abort
// ends the process with SIGABRT. A signal that waits is the thread's own affair until its
// mask opens: an ignoring action set meanwhile forgets it, a handler set meanwhile takes
// it, and the mask a pselect waits with is the one that counts while it waits. A handler
// is told this process as the sender of a signal that was open when it was sent, and no
// sender of one that waited. A thread that makes no call takes its signal all the same:
// when it is resumed if it was suspended, and as the call it was sent in comes back. A
// handler runs under the mask of the wait its signal ended, and a call that a handler
// interrupted on its way in is made as it was begun. A thread in sigwait takes a signal of
// its set that is sent to it, the first of two and whatever its action, and any other
// signal waits until that wait is over.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static _Atomic(pthread_t) ran_on;
static atomic_int runs;
static int failures;

static void on_signal(int sig) {
  (void)sig;
  atomic_store(&ran_on, pthread_self());
  atomic_fetch_add(&runs, 1);
}

static void fail(const char* what, long got) {
  printf("FAIL %s (%ld)\n", what, got);
  ++failures;
}

static void catch(int sig) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;  // no SA_RESTART: a call it interrupts returns EINTR
  sigaction(sig, &sa, NULL);
}

// Until the handler has run `want` times, for two seconds at most.
static int wait_runs(int want) {
  for (int i = 0; i < 2000 && atomic_load(&runs) < want; ++i) usleep(1000);
  return atomic_load(&runs);
}

struct Worker {
  atomic_int ready, go, pending, interrupted, returned;
  int pipe[2];
};

static void* idle(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->go)) usleep(1000);
  return NULL;
}

static void* blocked(void* arg) {
  struct Worker* w = arg;
  sigset_t set, pending;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->go)) usleep(1000);
  sigemptyset(&pending);
  sigpending(&pending);
  atomic_store(&w->pending, sigismember(&pending, SIGUSR1));
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  return NULL;
}

static void* reading(void* arg) {
  struct Worker* w = arg;
  char byte;
  atomic_store(&w->ready, 1);
  ssize_t n = read(w->pipe[0], &byte, 1);
  atomic_store(&w->interrupted, n == -1 && errno == EINTR);
  atomic_store(&w->returned, 1);
  return NULL;
}

// Reads on, whatever interrupts it, until it gets its byte.
static void* reading_on(void* arg) {
  struct Worker* w = arg;
  char byte;
  atomic_store(&w->ready, 1);
  while (read(w->pipe[0], &byte, 1) == -1 && errno == EINTR) {}
  return NULL;
}

static void start(pthread_t* t, void* (*run)(void*), struct Worker* w) {
  memset(w, 0, sizeof *w);
  if ((run == reading || run == reading_on) && pipe(w->pipe)) fail("pipe", errno);
  if (pthread_create(t, NULL, run, w)) {
    fail("pthread_create", 0);
    exit(1);
  }
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  if (!atomic_load(&w->ready)) fail("worker starts", 0);
}

// What a child that runs `body` ends with, as waitpid tells it, and in `notes` what it
// noted on the way (note()).
static int note_fd = -1;
static char notes[8];
static void note(char c) {
  if (write(note_fd, &c, 1) != 1) _exit(8);
}
static int child_status(void (*body)(void)) {
  int status = -1, p[2];
  memset(notes, 0, sizeof notes);
  if (pipe(p)) return -1;
  pid_t pid = fork();
  if (pid == 0) {
    close(p[0]);
    note_fd = p[1];
    body();
    _exit(3);  // the signal did not end it
  }
  close(p[1]);
  if (pid < 0 || waitpid(pid, &status, 0) != pid) status = -1;
  else if (read(p[0], notes, sizeof notes - 1) < 0) status = -1;  // the child is gone: no wait
  close(p[0]);
  return status;
}
// For a case that notes: all of the status, and all it noted.
static void fail_noted(const char* what, int status) {
  printf("FAIL %s (status %#x, noted \"%s\")\n", what, status, notes);
  ++failures;
}
// To a thread that has to be there still: a signal that no thread was left for proves nothing.
static void send_alive(pthread_t t, int sig) {
  if (pthread_kill(t, sig)) {
    note('x');
    _exit(14);
  }
}

static void raise_term(void) { raise(SIGTERM); }
static void call_abort(void) { abort(); }
static void leave(int sig) { _exit(40 + sig); }
static void abort_caught(void) {
  signal(SIGABRT, leave);
  abort();
}
// What a crash reporter does: its handler puts the default back and raises again, with
// the signal still blocked for the handler's time. The process ends on it as the handler
// returns.
static void raise_again(int sig) {
  signal(sig, SIG_DFL);
  raise(sig);
}
static void abort_reraised(void) {
  signal(SIGABRT, raise_again);
  abort();
}
// Blocked and not caught: pending, the process lives; it ends when the mask opens.
static void raise_term_blocked(void) {
  sigset_t set, pending;
  sigemptyset(&set);
  sigaddset(&set, SIGTERM);
  pthread_sigmask(SIG_BLOCK, &set, NULL);
  raise(SIGTERM);
  sigemptyset(&pending);
  sigpending(&pending);
  if (!sigismember(&pending, SIGTERM)) _exit(4);
  pthread_sigmask(SIG_UNBLOCK, &set, NULL);
  _exit(5);
}
// To another thread, not caught: the whole process ends.
static void term_to_worker(void) {
  struct Worker w;
  pthread_t t;
  start(&t, idle, &w);
  pthread_kill(t, SIGTERM);
  usleep(2000000);
}
static void block(int sig, int how) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, sig);
  pthread_sigmask(how, &set, NULL);
}
static int is_pending(int sig) {
  sigset_t pending;
  sigemptyset(&pending);
  sigpending(&pending);
  return sigismember(&pending, sig);
}
// Pending, then ignored: forgotten, and the default set again does not bring it back.
static void ignore_forgets_pending(void) {
  block(SIGTERM, SIG_BLOCK);
  raise(SIGTERM);
  if (!is_pending(SIGTERM)) _exit(4);
  signal(SIGTERM, SIG_IGN);
  if (is_pending(SIGTERM)) _exit(6);
  signal(SIGTERM, SIG_DFL);
  block(SIGTERM, SIG_UNBLOCK);
  _exit(0);
}
// Caught and blocked, then its default set again before the mask opens: the default is
// Darwin's. SIGIO is ignored by default (the host would end the process on it), and
// setting that default forgets the pending one; SIGABRT ends the process.
static void caught_io_to_default(void) {
  const int before = atomic_load(&runs);
  catch(SIGIO);
  block(SIGIO, SIG_BLOCK);
  pthread_kill(pthread_self(), SIGIO);
  if (!is_pending(SIGIO)) _exit(4);
  signal(SIGIO, SIG_DFL);
  if (is_pending(SIGIO)) _exit(6);
  block(SIGIO, SIG_UNBLOCK);
  _exit(atomic_load(&runs) != before ? 7 : 0);
}
// The same for a SIGIO from kill(), which waits with the host: no default of the host's
// ends the process, and the default set is still the default when asked again.
static void killed_io_to_default(void) {
  const int before = atomic_load(&runs);
  catch(SIGIO);
  block(SIGIO, SIG_BLOCK);
  kill(getpid(), SIGIO);
  signal(SIGIO, SIG_DFL);
  if (signal(SIGIO, SIG_DFL) != SIG_DFL) _exit(9);
  block(SIGIO, SIG_UNBLOCK);
  _exit(atomic_load(&runs) != before ? 7 : 0);
}
// And one that another process sends, with the default there from the beginning, does
// nothing either.
static void killed_io_by_default(void) {
  int status;
  const pid_t other = fork();
  if (other == 0) {
    kill(getppid(), SIGIO);
    _exit(0);
  }
  if (other < 0) _exit(9);
  while (waitpid(other, &status, 0) < 0 && errno == EINTR) {}
  raise(SIGIO);
  _exit(0);
}
// A SIGCONT that waited with its default does nothing when a pselect opens the mask: the
// wait runs its time.
static void cont_leaves_pselect(void) {
  sigset_t open;
  struct timespec limit = {0, 300000000};
  sigemptyset(&open);
  block(SIGCONT, SIG_BLOCK);
  raise(SIGCONT);
  if (!is_pending(SIGCONT)) _exit(4);
  _exit(pselect(0, NULL, NULL, NULL, &limit, &open) == 0 ? 0 : 6);
}
// A worker sends itself a caught SIGUSR2 it blocks and then opens its mask, 3000 times,
// while this thread sets the action to ignore, to the default and back to the handler
// after each send. The signal is always sent under the handler, so it is either taken by
// the handler or forgotten by the ignoring action: the default never ends the process.
static atomic_int action_lock, sends, sender_done;
static void* sending_blocked(void* arg) {
  (void)arg;
  for (int i = 0; i < 3000; ++i) {
    while (atomic_exchange(&action_lock, 1)) {}
    block(SIGUSR2, SIG_BLOCK);
    pthread_kill(pthread_self(), SIGUSR2);
    atomic_fetch_add(&sends, 1);
    atomic_store(&action_lock, 0);
    block(SIGUSR2, SIG_UNBLOCK);
  }
  atomic_store(&sender_done, 1);
  return NULL;
}
static void action_changes_under_pending(void) {
  pthread_t t;
  int seen = 0;
  catch(SIGUSR2);
  if (pthread_create(&t, NULL, sending_blocked, NULL)) _exit(9);
  while (!atomic_load(&sender_done)) {
    if (atomic_load(&sends) == seen) continue;  // the worker's turn
    while (atomic_exchange(&action_lock, 1)) {}
    seen = atomic_load(&sends);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGUSR2, SIG_DFL);
    catch(SIGUSR2);
    atomic_store(&action_lock, 0);
  }
  pthread_join(t, NULL);
  _exit(0);
}
// A caught signal sent to a worker that is blocked in read, and then the action set to
// ignore and to the default: the worker's handler has run by then or the signal is gone,
// and in neither case does the default end the process. (The worker may be on its way to
// its handler when the action changes; what it has been handed is discarded with the rest.)
static void sent_then_ignored(void) {
  struct Worker w;
  pthread_t t;
  start(&t, reading_on, &w);
  for (int i = 0; i < 3000; ++i) {
    catch(SIGUSR2);
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    for (volatile int spin = 0; spin < (i & 63) * 8; ++spin) {}
    signal(SIGUSR2, SIG_IGN);
    signal(SIGUSR2, SIG_DFL);
  }
  if (write(w.pipe[1], "x", 1) != 1) _exit(8);
  pthread_join(t, NULL);
  _exit(0);
}

// The same of a signal from kill(), which the host hands to the worker (the sender blocks
// it): what the worker has been handed when the action changes is nothing the default
// could end the process on.
static void killed_then_ignored(void) {
  struct Worker w;
  pthread_t t;
  start(&t, reading_on, &w);
  block(SIGUSR2, SIG_BLOCK);
  for (int i = 0; i < 3000; ++i) {
    catch(SIGUSR2);
    if (kill(getpid(), SIGUSR2)) _exit(9);
    for (volatile int spin = 0; spin < (i & 63) * 8; ++spin) {}
    signal(SIGUSR2, SIG_IGN);
    signal(SIGUSR2, SIG_DFL);
  }
  if (write(w.pipe[1], "x", 1) != 1) _exit(8);
  pthread_join(t, NULL);
  _exit(0);
}

// In its own code all the while, in no call.
static void* spinning(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->go)) {}
  return NULL;
}

static atomic_int one_shots;
static void on_one_shot(int sig) {
  (void)sig;
  atomic_fetch_add(&one_shots, 1);
}

// A signal sent to a worker, the action then set to ignore, and a handler for one run put
// in its place: the signal that was ignored is gone, wherever it was on its way to the
// worker. It does not run the new handler, so that the one signal sent after that finds
// it, and not the default, which would end the process.
static void old_signal_spares_new_action(void* (*run)(void*)) {
  struct Worker w;
  pthread_t t;
  struct sigaction once, now;
  memset(&once, 0, sizeof once);
  once.sa_handler = on_one_shot;
  once.sa_flags = SA_RESETHAND;
  start(&t, run, &w);
  for (int i = 0; i < 2000; ++i) {
    catch(SIGUSR2);
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    for (volatile int spin = 0; spin < (i & 63) * 8; ++spin) {}
    signal(SIGUSR2, SIG_IGN);
    const int before = atomic_load(&one_shots);
    sigaction(SIGUSR2, &once, NULL);
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    for (int n = 0; n < 20000 && atomic_load(&one_shots) == before; ++n) usleep(100);
    if (atomic_load(&one_shots) != before + 1) _exit(10);
    if (sigaction(SIGUSR2, NULL, &now) || now.sa_handler != SIG_DFL) _exit(11);
  }
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);
  _exit(0);
}
static void old_signal_spares_spinner(void) { old_signal_spares_new_action(spinning); }

// getppid by the instruction itself, not through libsystem: a call ikernel takes by the
// trap whose host handler is its own.
static long trapped_getppid(void) {
  register long number __asm__("x16") = SYS_getppid;
  register long result __asm__("x0");
  __asm__ volatile("svc #0x80" : "=r"(result) : "r"(number) : "x1", "cc", "memory");
  return result;
}

// A SIGSYS that waited is taken by a handler that is set for one signal only: the action
// is the default again afterwards, and system calls go on as before.
static void one_shot_takes_sigsys(void) {
  struct sigaction sa, now;
  atomic_store(&runs, 0);
  block(SIGSYS, SIG_BLOCK);
  if (pthread_kill(pthread_self(), SIGSYS)) _exit(9);
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sa.sa_flags = SA_RESETHAND;
  sigemptyset(&sa.sa_mask);
  if (sigaction(SIGSYS, &sa, NULL)) _exit(9);
  block(SIGSYS, SIG_UNBLOCK);
  if (atomic_load(&runs) != 1) _exit(4);
  if (sigaction(SIGSYS, NULL, &now) || now.sa_handler != SIG_DFL) _exit(5);
  if (trapped_getppid() != getppid()) _exit(6);
  _exit(0);
}
static void caught_abort_to_default(void) {
  catch(SIGABRT);
  block(SIGABRT, SIG_BLOCK);
  pthread_kill(pthread_self(), SIGABRT);
  signal(SIGABRT, SIG_DFL);
  block(SIGABRT, SIG_UNBLOCK);
  _exit(5);
}
// pselect by the instruction itself, as trapped_getppid.
static long trapped_pselect(const struct timespec* limit, const sigset_t* mask) {
  register long number __asm__("x16") = SYS_pselect;
  register long x0 __asm__("x0") = 0;
  register long x1 __asm__("x1") = 0;
  register long x2 __asm__("x2") = 0;
  register long x3 __asm__("x3") = 0;
  register long x4 __asm__("x4") = (long)limit;
  register long x5 __asm__("x5") = (long)mask;
  __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1) : "r"(number), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "cc", "memory");
  return x0;
}
// In pselect with `arg`'s mask for three seconds at most. The thread does not end after it:
// a signal may still be on its way to it.
static void* selecting(void* arg) {
  struct Worker* w = arg;
  sigset_t mask;
  struct timespec limit = {3, 0};
  sigemptyset(&mask);
  if (w->pipe[0]) sigaddset(&mask, SIGTERM);  // pipe[0] says which mask here
  else block(SIGTERM, SIG_BLOCK);
  atomic_store(&w->ready, 1);
  if (w->pipe[0] == 2) trapped_pselect(&limit, &mask);
  else pselect(0, NULL, NULL, NULL, &limit, &mask);
  atomic_store(&w->returned, 1);
  while (!atomic_load(&w->go)) usleep(1000);
  return NULL;
}
static void start_selecting(pthread_t* t, struct Worker* w, int block_in_wait) {
  memset(w, 0, sizeof *w);
  w->pipe[0] = block_in_wait;
  if (pthread_create(t, NULL, selecting, w)) _exit(9);
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  usleep(200000);  // from `ready` into pselect
}
// The handler of the signal that ends such a pselect: notes that it runs ('u'), that it
// runs with SIGTERM blocked ('m': the mask of the wait it ended, not the worker's own),
// and that it is done ('e'), which it is once the main thread says so.
static atomic_int wait_ended, handler_may_end;
static void on_wait_ended(int sig) {
  sigset_t now;
  (void)sig;
  note('u');
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  if (sigismember(&now, SIGTERM)) note('m');
  atomic_store(&wait_ended, 1);
  for (int i = 0; i < 2000 && !atomic_load(&handler_may_end); ++i) usleep(1000);
  note('e');
}
static void catch_wait_ended(int may_end) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_wait_ended;
  sigaction(SIGUSR1, &sa, NULL);
  atomic_store(&handler_may_end, may_end);
}
// A worker that leaves SIGTERM open, in a pselect whose mask blocks it: the signal waits
// for the pselect to end (pthread_kill comes back, noted), and for the handler of the
// caught signal that ends the wait, which runs under the wait's mask. The process ends on
// it once that handler is done and the worker's own mask is back (XNU: sigsuspend and
// pselect leave their mask in force for postsig, which hands sigreturn the old one).
static void term_blocked_by(int how) {
  struct Worker w;
  pthread_t t;
  catch_wait_ended(1);
  start_selecting(&t, &w, how);
  send_alive(t, SIGTERM);
  note('k');
  if (atomic_load(&w.returned)) note('r');  // the wait was over before the signal: no test
  send_alive(t, SIGUSR1);
  usleep(2000000);
}
static void term_blocked_by_pselect(void) { term_blocked_by(1); }
static void term_blocked_by_trapped_pselect(void) { term_blocked_by(2); }
// The same with the SIGTERM sent while that handler runs: it waits for the handler too.
static void term_blocked_for_handler(void) {
  struct Worker w;
  pthread_t t;
  catch_wait_ended(0);
  start_selecting(&t, &w, 1);
  send_alive(t, SIGUSR1);
  for (int i = 0; i < 2000 && !atomic_load(&wait_ended); ++i) usleep(1000);
  if (!atomic_load(&wait_ended)) _exit(10);
  send_alive(t, SIGTERM);
  note('k');
  atomic_store(&handler_may_end, 1);
  usleep(2000000);
}
// Has a worker that waits each time `go` goes on, and sleeps nowhere else, wait once more,
// and comes back when it sleeps in there.
static void asleep_again(pthread_t t, struct Worker* w) {
  atomic_fetch_add(&w->go, 1);
  for (int i = 0; i < 20000; ++i) {
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(t), THREAD_BASIC_INFO, (thread_info_t)&info, &count)) break;
    if (info.run_state == TH_STATE_WAITING) return;
    usleep(100);
  }
  _exit(9);
}
// And with the SIGTERM sent at every distance from the signal that ends the wait and from
// its handler: while the worker still waits, on its way out, in the handler, as that ends,
// and after it. It is caught here, so that one process does for all the rounds: each time
// both handlers run once, and SIGTERM's when the other is done.
enum { kEndings = 3000 };
static atomic_int inside, ended, terms, early, unmasked;
static void on_ending(int sig) {
  sigset_t now;
  (void)sig;
  atomic_store(&inside, 1);  // (until the next round)
  sigemptyset(&now);
  pthread_sigmask(SIG_BLOCK, NULL, &now);
  if (!sigismember(&now, SIGTERM)) atomic_store(&unmasked, 1);
  atomic_fetch_add(&ended, 1);
}
static void on_term(int sig) {
  (void)sig;
  if (atomic_load(&ended) != atomic_fetch_add(&terms, 1) + 1) atomic_store(&early, 1);
}
static void* selecting_again(void* arg) {
  struct Worker* w = arg;
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGTERM);
  atomic_store(&w->ready, 1);
  for (int n = 0;; ++n) {
    struct timespec limit = {10, 0};
    while (atomic_load(&w->go) == n) {}
    pselect(0, NULL, NULL, NULL, &limit, &mask);
    atomic_store(&w->returned, n + 1);
  }
}
static void term_around_handler(void) {
  struct Worker w;
  pthread_t t;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_ending;
  sigaction(SIGUSR1, &sa, NULL);
  sa.sa_handler = on_term;
  sigaction(SIGTERM, &sa, NULL);
  start(&t, selecting_again, &w);
  for (int round = 1; round <= kEndings; ++round) {
    asleep_again(t, &w);
    atomic_store(&inside, 0);
    send_alive(t, SIGUSR1);
    for (long i = 0; (round & 1) && i < 100000000 && !atomic_load(&inside); ++i) {}
    for (volatile int i = 0; i < (round % 200) * 25; ++i) {}
    send_alive(t, SIGTERM);
    for (int i = 0; i < 20000 && (atomic_load(&terms) < round || atomic_load(&w.returned) < round); ++i) usleep(100);
    if (atomic_load(&terms) != round) _exit(10);  // SIGTERM lost
    if (atomic_load(&ended) != round || atomic_load(&w.returned) != round) _exit(11);
    if (atomic_load(&early)) _exit(12);
    if (atomic_load(&unmasked)) _exit(13);
  }
  _exit(0);
}
// The other way round: the worker blocks SIGTERM, and its pselect waits with it open.
static void term_opened_by_pselect(void) {
  struct Worker w;
  pthread_t t;
  start_selecting(&t, &w, 0);
  send_alive(t, SIGTERM);
  usleep(1500000);
}
static void raise_segv(void) { raise(SIGSEGV); }
static void kill_self_thread(void) { pthread_kill(pthread_self(), SIGKILL); }
static void raise_ignored_by_default(void) {
  raise(SIGURG);
  raise(SIGCHLD);
  raise(SIGIO);
  raise(SIGWINCH);
  _exit(0);
}

// A worker in its own code is suspended, sent a caught signal, and resumed: the handler
// runs once it is resumed and not before, though the worker never makes a call.
static void suspended_worker_takes_signal(void) {
  struct Worker w;
  pthread_t t;
  atomic_store(&runs, 0);
  catch(SIGUSR2);
  start(&t, spinning, &w);
  const mach_port_t port = pthread_mach_thread_np(t);
  if (thread_suspend(port) != KERN_SUCCESS) _exit(9);
  if (pthread_kill(t, SIGUSR2)) _exit(9);
  usleep(50000);
  if (atomic_load(&runs) != 0) _exit(4);
  if (thread_resume(port) != KERN_SUCCESS) _exit(9);
  if (wait_runs(1) != 1) _exit(10);
  if (!pthread_equal(atomic_load(&ran_on), t)) _exit(11);
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);
  _exit(0);
}

// Makes one call a round and then none until the handler has run, while the main thread
// sends the round's signal at about the time the call comes back: one that finds the
// worker between the call's last look at what is pending and its own code is not left
// for a call that does not come.
enum { kReturns = 3000 };
static long (*the_call)(void);
static long plain_getppid(void) { return getppid(); }
static void* returning(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  for (int round = 1; round <= kReturns; ++round) {
    const int before = atomic_load(&runs);
    atomic_store(&w->go, round);  // the main thread sends now
    for (volatile int i = 0; i < (round % 200) * 30; ++i) {}
    the_call();
    // (Where none arrives at all, three rounds of waiting say so: the rest do not wait.)
    const long patience = atomic_load(&w->pending) < 3 ? 300000000 : 1000;
    for (volatile long spin = 0; spin < patience && atomic_load(&runs) == before; ++spin) {}
    if (atomic_load(&runs) == before) atomic_fetch_add(&w->pending, 1);  // left behind
    atomic_store(&w->returned, round);
    while (atomic_load(&w->interrupted) < round) {}  // until the main thread has seen it
  }
  return NULL;
}
static void sent_as_call_returns(long (*call)(void)) {
  struct Worker w;
  pthread_t t;
  the_call = call;
  catch(SIGUSR1);
  start(&t, returning, &w);
  for (int round = 1; round <= kReturns; ++round) {
    for (long i = 0; i < 2000000000 && atomic_load(&w.go) < round; ++i) {}
    if (pthread_kill(t, SIGUSR1)) _exit(9);
    for (long i = 0; i < 2000000000 && atomic_load(&w.returned) < round; ++i) {}
    if (atomic_load(&w.returned) < round) _exit(11);
    atomic_store(&w.interrupted, round);
  }
  pthread_join(t, NULL);
  _exit(atomic_load(&w.pending) ? 10 : 0);
}
static void sent_as_branch_call_returns(void) { sent_as_call_returns(plain_getppid); }
static void sent_as_trapped_call_returns(void) { sent_as_call_returns(trapped_getppid); }

// A caught signal is sent to a worker in its own code and its action set back to the
// default right after. Where the worker was the faster its handler has run; where the
// default was, the process ends on the signal, as it does on XNU, which finds a pending
// signal's default when the thread takes it. The signal is never left for a call the
// worker does not make. With the worker suspended over the send the default is certain
// to be first, so the process always ends here.
static void sent_then_default(void) {
  struct Worker w;
  pthread_t t;
  start(&t, spinning, &w);
  for (int i = 0; i < 1000; ++i) {
    const int before = atomic_load(&runs);
    catch(SIGUSR2);
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    signal(SIGUSR2, SIG_DFL);
    for (int n = 0; n < 20000 && atomic_load(&runs) == before; ++n) usleep(100);
    if (atomic_load(&runs) == before) _exit(10);  // neither
  }
  const mach_port_t port = pthread_mach_thread_np(t);
  catch(SIGUSR2);
  if (thread_suspend(port) != KERN_SUCCESS) _exit(9);
  if (pthread_kill(t, SIGUSR2)) _exit(9);
  signal(SIGUSR2, SIG_DFL);
  if (thread_resume(port) != KERN_SUCCESS) _exit(9);
  usleep(2000000);
  _exit(12);
}

// Two workers in their own code are sent the same signal under a handler for one run.
// The first to take it runs the handler, and the default is back; the second finds the
// default and the process ends on the signal. (XNU: postsig puts SIG_DFL back as it
// starts the first one's handler, and the second's pending signal then has its default.)
// The second worker is suspended until the first has run the handler, so that both
// signals are sent under the handler and the order they are taken in is certain.
static void one_shot_for_two(void) {
  struct Worker first, second;
  pthread_t t1, t2;
  struct sigaction once;
  memset(&once, 0, sizeof once);
  once.sa_handler = on_one_shot;
  once.sa_flags = SA_RESETHAND;
  start(&t1, spinning, &first);
  start(&t2, spinning, &second);
  const mach_port_t held = pthread_mach_thread_np(t2);
  if (thread_suspend(held) != KERN_SUCCESS) _exit(9);
  sigaction(SIGUSR2, &once, NULL);
  if (pthread_kill(t2, SIGUSR2) || pthread_kill(t1, SIGUSR2)) _exit(9);
  for (int n = 0; n < 20000 && atomic_load(&one_shots) == 0; ++n) usleep(100);
  if (atomic_load(&one_shots) != 1) _exit(10);
  note('h');
  if (thread_resume(held) != KERN_SUCCESS) _exit(9);
  usleep(2000000);
  _exit(atomic_load(&one_shots) == 1 ? 12 : 13);
}

// In a pselect whose mask blocks SIGUSR1, round after round, with the round's signal sent
// at about the time the wait begins. A signal the wait's mask blocks does not end the
// wait, whenever it comes: the wait runs its time, and the handler has run once by the
// time the worker looks after it. (One that comes before the wait is taken before it.)
enum { kWaits = 300 };
static void* selecting_on(void* arg) {
  struct Worker* w = arg;
  sigset_t mask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGUSR1);
  atomic_store(&w->ready, 1);
  for (int round = 1; round <= kWaits; ++round) {
    struct timespec limit = {0, 3000000};
    const int before = atomic_load(&runs);
    atomic_store(&w->go, round);  // the main thread sends now
    for (volatile int i = 0; i < (round % 100) * 20; ++i) {}
    if (pselect(0, NULL, NULL, NULL, &limit, &mask) != 0) atomic_fetch_add(&w->interrupted, 1);
    for (int i = 0; i < 20000 && atomic_load(&runs) == before; ++i) usleep(100);
    if (atomic_load(&runs) != before + 1) atomic_fetch_add(&w->pending, 1);
    atomic_store(&w->returned, round);
  }
  return NULL;
}
static void sent_as_pselect_begins(void) {
  struct Worker w;
  pthread_t t;
  catch(SIGUSR1);
  start(&t, selecting_on, &w);
  for (int round = 1; round <= kWaits; ++round) {
    for (long i = 0; i < 2000000000 && atomic_load(&w.go) < round; ++i) {}
    if (pthread_kill(t, SIGUSR1)) _exit(9);
    for (int i = 0; i < 50000 && atomic_load(&w.returned) < round; ++i) usleep(100);
    if (atomic_load(&w.returned) < round) _exit(12);
  }
  pthread_join(t, NULL);
  _exit(atomic_load(&w.interrupted) ? 10 : atomic_load(&w.pending) ? 11 : 0);
}

// A worker makes one call after another while it is sent a signal whose handler makes a
// different one. Where the handler finds the worker on its way into its call (ikernel has
// it go through code of its own there), the call the worker makes afterwards is still its
// own: it answers with the parent's pid every time. 20000 signals, of which a few find it
// there.
enum { kCallers = 20000 };
static void on_calling(int sig) {
  (void)sig;
  if (getuid() == (uid_t)-1) _exit(7);
  atomic_fetch_add(&runs, 1);
}
static void* calling(void* arg) {
  struct Worker* w = arg;
  const pid_t parent = getppid();
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->go)) {
    if (getppid() != parent) atomic_fetch_add(&w->interrupted, 1);
  }
  return NULL;
}
static void handler_calls_in_call(void) {
  struct Worker w;
  pthread_t t;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_calling;
  sigaction(SIGUSR1, &sa, NULL);
  atomic_store(&runs, 0);
  start(&t, calling, &w);
  for (int i = 0; i < kCallers; ++i) {
    const int before = atomic_load(&runs);
    if (pthread_kill(t, SIGUSR1)) _exit(9);
    for (long n = 0; n < 2000000000 && atomic_load(&runs) == before; ++n) {}
    if (atomic_load(&runs) == before) _exit(11);
  }
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);
  _exit(atomic_load(&w.interrupted) ? 10 : 0);
}

// A handler for one run that sets itself again, on a worker in its own code, and two
// signals sent one right behind the other, 20000 times at changing distances. As the
// first is taken the action is the default and the signal blocked for its handler, both
// at once (XNU's postsig), so the second waits for the handler, which has set itself
// again by then. It never meets the default with the signal open, which would end the
// process.
enum { kPairs = 20000 };
static void on_rearming(int sig) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_rearming;
  sa.sa_flags = SA_RESETHAND;
  sigaction(sig, &sa, NULL);
  atomic_fetch_add(&runs, 1);
}
static void second_signal_meets_one_shot(void) {
  struct Worker w;
  pthread_t t;
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_rearming;
  sa.sa_flags = SA_RESETHAND;
  sigaction(SIGUSR2, &sa, NULL);
  atomic_store(&runs, 0);
  start(&t, spinning, &w);
  for (int round = 0; round < kPairs; ++round) {
    const int before = atomic_load(&runs);
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    for (volatile int i = 0; i < (round % 500) * 20; ++i) {}
    if (pthread_kill(t, SIGUSR2)) _exit(9);
    for (long n = 0; n < 2000000000 && atomic_load(&runs) == before; ++n) {}
    if (atomic_load(&runs) == before) _exit(11);
  }
  usleep(50000);  // (the last round's second handler)
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);
  _exit(0);
}

// In sigwait for SIGUSR1, which the worker blocks first, as a program does that waits for
// a signal; pipe[0] says to wait with it open instead.
static void* sigwaiting(void* arg) {
  struct Worker* w = arg;
  sigset_t set;
  int got = 0;
  sigemptyset(&set);
  sigaddset(&set, SIGUSR1);
  if (!w->pipe[0]) pthread_sigmask(SIG_BLOCK, &set, NULL);
  atomic_store(&w->ready, 1);
  if (sigwait(&set, &got)) got = -1;
  atomic_store(&w->pending, got);  // (the number it was told)
  atomic_store(&w->returned, 1);
  while (!atomic_load(&w->go)) usleep(1000);
  return NULL;
}
static void start_sigwaiting(pthread_t* t, struct Worker* w, int open) {
  memset(w, 0, sizeof *w);
  w->pipe[0] = open;
  if (pthread_create(t, NULL, sigwaiting, w)) _exit(9);
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  usleep(200000);  // from `ready` into sigwait
}
// Whether the worker's sigwait has come back with SIGUSR1, two seconds on at most.
static int sigwait_took(struct Worker* w) {
  for (int i = 0; i < 2000 && !atomic_load(&w->returned); ++i) usleep(1000);
  if (!atomic_load(&w->returned)) return 10;
  return atomic_load(&w->pending) == SIGUSR1 ? 0 : 11;
}
// A signal sent to a thread that waits for it in sigwait is taken by the wait, whether the
// thread blocks it or has it open: its default, which is to end the process, is not taken.
static int sigwait_open;
static void sigwait_takes_sent(void) {
  struct Worker w;
  pthread_t t;
  signal(SIGUSR1, SIG_DFL);
  start_sigwaiting(&t, &w, sigwait_open);
  pthread_kill(t, SIGUSR1);
  _exit(sigwait_took(&w));
}
// Nor does its handler run, where it has one.
static void sigwait_takes_caught(void) {
  struct Worker w;
  pthread_t t;
  catch(SIGUSR1);
  const int before = atomic_load(&runs);
  start_sigwaiting(&t, &w, 1);
  pthread_kill(t, SIGUSR1);
  const int took = sigwait_took(&w);
  usleep(100000);
  _exit(took ? took : atomic_load(&runs) != before ? 12 : 0);
}
// A signal outside the set waits until the sigwait is over, though the thread has it open
// (XNU blocks all but the set for a thread that waits so): a caught one runs its handler
// then, on that thread.
static void sigwait_holds_caught(void) {
  struct Worker w;
  pthread_t t;
  signal(SIGUSR1, SIG_DFL);
  catch(SIGUSR2);
  const int before = atomic_load(&runs);
  start_sigwaiting(&t, &w, 0);
  pthread_kill(t, SIGUSR2);
  usleep(300000);
  if (atomic_load(&runs) != before || atomic_load(&w.returned)) _exit(12);
  pthread_kill(t, SIGUSR1);
  const int took = sigwait_took(&w);
  if (took) _exit(took);
  _exit(wait_runs(before + 1) == before + 1 && pthread_equal(atomic_load(&ran_on), t) ? 0 : 13);
}
// And one that ends the process ends it then, not while the thread waits: pthread_kill
// comes back ('k') and the process is still there 300 ms on ('w').
static void sigwait_holds_term(void) {
  struct Worker w;
  pthread_t t;
  signal(SIGUSR1, SIG_DFL);
  start_sigwaiting(&t, &w, 0);
  pthread_kill(t, SIGTERM);
  note('k');
  usleep(300000);
  note('w');
  pthread_kill(t, SIGUSR1);
  usleep(2000000);
}

// In sigwait for sigwait_set once each time `go` goes on: `pending` is the number it was told,
// `returned` how often it was. The thread blocks the set, but for a signal it is to leave
// open, and sleeps nowhere else.
static sigset_t sigwait_set;
static int sigwait_left_open;
static void* sigwaiting_on(void* arg) {
  struct Worker* w = arg;
  pthread_sigmask(SIG_BLOCK, &sigwait_set, NULL);
  if (sigwait_left_open) block(sigwait_left_open, SIG_UNBLOCK);
  atomic_store(&w->ready, 1);
  for (int n = 0;; ++n) {
    int got = 0;
    while (atomic_load(&w->go) == n) {}
    if (sigwait(&sigwait_set, &got)) got = -1;
    atomic_store(&w->pending, got);
    atomic_store(&w->returned, n + 1);
  }
}
// The number it was told, 0 if it was told none within a few seconds.
static int sigwait_told(struct Worker* w) {
  const int waits = atomic_load(&w->go);
  for (int i = 0; i < 20000 && atomic_load(&w->returned) < waits; ++i) usleep(100);
  return atomic_load(&w->returned) < waits ? 0 : atomic_load(&w->pending);
}
static void sigwait_for(int sig, int other) {
  sigemptyset(&sigwait_set);
  sigaddset(&sigwait_set, sig);
  if (other) sigaddset(&sigwait_set, other);
}
// With SA_RESTART: without it XNU may end a wait that has its signal with EINTR for another.
static void catch_restarting(int sig) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal;
  sa.sa_flags = SA_RESTART;
  sigaction(sig, &sa, NULL);
}

// Two signals of the set right after each other: the first ends the wait, though the second
// has the lower number and is there before the thread has run, and that one is the next
// wait's. Where the thread has the first open, whose default ends the process, the wait it
// ended has taken it.
static void sigwait_takes_first(void) {
  struct Worker w;
  pthread_t t;
  const int before = atomic_load(&runs);
  signal(SIGUSR2, SIG_DFL);
  catch_restarting(SIGUSR1);
  sigwait_for(SIGUSR1, SIGUSR2);
  sigwait_left_open = sigwait_open ? SIGUSR2 : 0;
  start(&t, sigwaiting_on, &w);
  for (int round = 0; round < 500; ++round) {
    asleep_again(t, &w);
    pthread_kill(t, SIGUSR2);
    pthread_kill(t, SIGUSR1);
    if (sigwait_told(&w) != SIGUSR2) _exit(11);
    atomic_fetch_add(&w.go, 1);
    if (sigwait_told(&w) != SIGUSR1) _exit(12);
  }
  _exit(atomic_load(&runs) == before ? 0 : 13);
}
// One to the process and one to the thread, at varying distances: one wait takes the one,
// and the next the other.
static void sigwait_takes_both(void) {
  struct Worker w;
  pthread_t t;
  catch_restarting(SIGUSR1);
  catch_restarting(SIGUSR2);
  sigwait_for(SIGUSR1, SIGUSR2);
  sigwait_left_open = 0;
  pthread_sigmask(SIG_BLOCK, &sigwait_set, NULL);  // (the process's is for the worker alone)
  start(&t, sigwaiting_on, &w);
  for (int round = 0; round < 500; ++round) {
    asleep_again(t, &w);
    if (round & 1) kill(getpid(), SIGUSR1);
    else pthread_kill(t, SIGUSR2);
    for (volatile int i = 0; i < (round % 50) * 100; ++i) {}
    if (round & 1) pthread_kill(t, SIGUSR2);
    else kill(getpid(), SIGUSR1);
    const int first = sigwait_told(&w);
    atomic_fetch_add(&w.go, 1);
    const int second = sigwait_told(&w);
    if (first == second || first + second != SIGUSR1 + SIGUSR2) _exit(first ? 12 : 11);
  }
  _exit(0);
}
// A signal is the wait's whatever would be done with it otherwise, unless it is ignored:
// sent before the wait to a thread that blocks it, or while the wait lasts, and though it is
// ignored right after that. SIGCONT is never ignored so, not even with SIG_IGN.
static const struct { int sig; void (*action)(int); } kWaited[] = {
    {SIGCONT, SIG_IGN}, {SIGTSTP, SIG_DFL}, {SIGEMT, SIG_DFL}, {SIGSEGV, on_signal}, {SIGUSR1, SIG_DFL}};
static unsigned waited;
static void sigwait_takes_any(void) {
  struct Worker w;
  pthread_t t;
  const int before = atomic_load(&runs), sig = kWaited[waited].sig;
  sigwait_for(sig, 0);
  sigwait_left_open = 0;
  start(&t, sigwaiting_on, &w);
  for (int round = 0; round < 60; ++round) {
    signal(sig, kWaited[waited].action);
    if (round % 3 == 0) {
      pthread_kill(t, sig);
      atomic_fetch_add(&w.go, 1);
    } else {
      asleep_again(t, &w);
      pthread_kill(t, sig);
      if (round % 3 == 2) signal(sig, SIG_IGN);
    }
    if (sigwait_told(&w) != sig) _exit(20 + round % 3);
  }
  _exit(atomic_load(&runs) == before ? 0 : 13);
}

// Who a handler is told sent the signal.
static atomic_int told_signo, told_code, told_pid;
static void on_info(int sig, siginfo_t* si, void* uc) {
  (void)uc;
  atomic_store(&told_signo, si->si_signo);
  atomic_store(&told_code, si->si_code);
  atomic_store(&told_pid, si->si_pid);
  on_signal(sig);
}
static void catch_info(int sig) {
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_sigaction = on_info;
  sa.sa_flags = SA_SIGINFO;
  sigaction(sig, &sa, NULL);
}
static void check_told(const char* what, int sig, int ran_before, pid_t sender) {
  if (atomic_load(&runs) != ran_before + 1) fail(what, atomic_load(&runs));
  else if (atomic_load(&told_signo) != sig || atomic_load(&told_code) != 0 ||
           atomic_load(&told_pid) != sender)
    fail(what, atomic_load(&told_pid) * 100 + atomic_load(&told_code));
  atomic_store(&told_pid, -1);
}

// Blocks and opens SIGUSR1 over and over while the main thread sends it, once a round,
// and after opening makes no system call until the handler has run: a signal that was
// left pending just as the mask opened would have nothing to bring it out.
enum { kRounds = 400 };
static void* toggling(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  for (int round = 1; round <= kRounds; ++round) {
    const int before = atomic_load(&runs);
    block(SIGUSR1, SIG_BLOCK);
    atomic_store(&w->go, round);  // the main thread sends now
    for (volatile int i = 0; i < (round % 40) * 300; ++i) {}
    block(SIGUSR1, SIG_UNBLOCK);
    // (Where none arrives at all, three rounds of waiting say so: the rest do not wait.)
    const long patience = atomic_load(&w->pending) < 3 ? 300000000 : 1000;
    for (volatile long spin = 0; spin < patience && atomic_load(&runs) == before; ++spin) {}
    if (atomic_load(&runs) == before) atomic_fetch_add(&w->pending, 1);  // lost
    atomic_store(&w->returned, round);
    while (atomic_load(&w->interrupted) < round) {}  // until the main thread has seen it
  }
  return NULL;
}

int main(void) {
  struct Worker w;
  pthread_t t;
  const pthread_t self = pthread_self();
  setvbuf(stdout, NULL, _IONBF, 0);  // a child's exit prints nothing of this process's twice
  catch(SIGUSR1);
  catch(SIGUSR2);

  // raise: the handler has run on this thread when raise is back.
  if (raise(SIGUSR1)) fail("raise", errno);
  if (atomic_load(&runs) != 1) fail("raise: handler runs before it returns", atomic_load(&runs));
  if (!pthread_equal(atomic_load(&ran_on), self)) fail("raise: handler on the raising thread", 0);

  // To another thread: the handler runs there, not here.
  start(&t, idle, &w);
  if (pthread_kill(t, SIGUSR2)) fail("pthread_kill to a worker", 0);
  if (wait_runs(2) != 2) fail("worker: handler runs", atomic_load(&runs));
  else if (!pthread_equal(atomic_load(&ran_on), t)) fail("worker: handler on the worker", 0);
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);

  // A signal the thread blocks waits for that thread: this one, where it is open, does
  // not take it, the worker sees it pending, and takes it when it opens its mask.
  start(&t, blocked, &w);
  if (pthread_kill(t, SIGUSR1)) fail("pthread_kill to a blocking worker", 0);
  usleep(50000);
  if (atomic_load(&runs) != 2) fail("blocked: nobody runs it meanwhile", atomic_load(&runs));
  atomic_store(&w.go, 1);
  pthread_join(t, NULL);
  if (!atomic_load(&w.pending)) fail("blocked: pending for the worker", 0);
  if (atomic_load(&runs) != 3) fail("blocked: runs once the mask is open", atomic_load(&runs));
  else if (!pthread_equal(atomic_load(&ran_on), t)) fail("blocked: handler on the worker", 0);

  // A thread asleep in a call: the call comes back with EINTR. The worker may not be in
  // read yet when the first signal comes, so it is sent until read is back; the byte
  // written after is for a read that no signal woke, so that the join always ends.
  start(&t, reading, &w);
  int before = atomic_load(&runs);
  for (int i = 0; i < 200 && !atomic_load(&w.returned); ++i) {
    if (pthread_kill(t, SIGUSR1)) fail("pthread_kill to a reading worker", 0);
    usleep(10000);
  }
  if (atomic_load(&runs) == before) fail("read: handler runs", atomic_load(&runs));
  if (write(w.pipe[1], "x", 1) != 1) fail("write", errno);
  pthread_join(t, NULL);
  if (!atomic_load(&w.interrupted)) fail("read: interrupted with EINTR", 0);
  close(w.pipe[0]);
  close(w.pipe[1]);

  // An ignored signal is dropped, and a number that is no signal is refused.
  before = atomic_load(&runs);
  signal(SIGUSR1, SIG_IGN);
  if (raise(SIGUSR1) || atomic_load(&runs) != before) fail("ignored signal", atomic_load(&runs));
  int e = pthread_kill(self, 32);
  if (e != EINVAL) fail("signal 32 is EINVAL", e);
  e = pthread_kill(self, -1);
  if (e != EINVAL) fail("signal -1 is EINVAL", e);
  if (pthread_kill(self, 0)) fail("signal 0 probes", 0);

  // Not caught: the default action, for the whole process.
  int status = child_status(raise_term);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("raise(SIGTERM) ends the process", status);
  status = child_status(call_abort);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) fail("abort ends with SIGABRT", status);
  status = child_status(abort_caught);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 40 + SIGABRT) fail("abort runs a SIGABRT handler", status);
  status = child_status(abort_reraised);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) fail("a handler that raises again ends on SIGABRT", status);
  status = child_status(raise_term_blocked);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("a blocked SIGTERM ends the process once open", status);
  status = child_status(term_to_worker);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("SIGTERM to a worker ends the process", status);
  status = child_status(raise_segv);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGSEGV) fail("raise(SIGSEGV) ends the process", status);
  status = child_status(kill_self_thread);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGKILL) fail("SIGKILL to a thread ends the process", status);
  status = child_status(raise_ignored_by_default);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("signals ignored by default", status);

  // A pending signal and the action set under it.
  status = child_status(ignore_forgets_pending);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("SIG_IGN forgets a pending SIGTERM", status);
  status = child_status(caught_io_to_default);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a pending SIGIO set to its default is forgotten", status);
  status = child_status(killed_io_to_default);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a SIGIO from kill() set to its default is forgotten", status);
  status = child_status(killed_io_by_default);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a SIGIO from kill() does nothing by default", status);
  status = child_status(action_changes_under_pending);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("the action changes under a pending signal", status);
  status = child_status(cont_leaves_pselect);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("pselect: a default SIGCONT that waited does not end it", status);
  status = child_status(sent_then_ignored);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a signal sent to a reader, then ignored, is gone", status);
  status = child_status(killed_then_ignored);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a signal from kill() handed to a reader, then ignored, is gone", status);
  status = child_status(old_signal_spares_spinner);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("an ignored signal does not run the handler set after it", status);
  status = child_status(one_shot_takes_sigsys);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a one-shot handler takes a SIGSYS that waited", status);
  status = child_status(caught_abort_to_default);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) fail("a pending SIGABRT set to its default ends the process", status);

  // A wake-up that finds its thread neither in its own code nor asleep in a call.
  status = child_status(suspended_worker_takes_signal);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a suspended worker takes its signal when resumed", status);
  status = child_status(sent_as_branch_call_returns);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a signal sent as a call comes back is taken without another", status);
  status = child_status(sent_as_trapped_call_returns);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a signal sent as a trapped call comes back is taken without another", status);
  status = child_status(sent_then_default);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGUSR2) fail("a sent signal set to its default ends the process", status);
  status = child_status(one_shot_for_two);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGUSR2) fail("a one-shot handler's second signal ends the process", status);
  if (strcmp(notes, "h")) fail_noted("a one-shot handler runs once for two workers", status);
  status = child_status(handler_calls_in_call);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a call that a handler's own calls interrupted is made as it was begun", status);
  status = child_status(second_signal_meets_one_shot);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("a second signal waits for a one-shot handler that is being entered", status);

  // The mask a pselect waits with.
  status = child_status(term_blocked_by_pselect);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("pselect: the process ends once the wait is over", status);
  if (notes[0] != 'k') fail("pselect: a signal its mask blocks waits", notes[0] * 256 + notes[1]);
  if (strcmp(notes, "kume")) fail_noted("pselect: the handler that ends it runs first, under its mask", status);
  status = child_status(term_blocked_by_trapped_pselect);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM || strcmp(notes, "kume"))
    fail_noted("pselect by the trap: the handler that ends it runs first, under its mask", status);
  status = child_status(term_blocked_for_handler);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM || strcmp(notes, "umke"))
    fail_noted("pselect: its mask holds for the handler that ended it", status);
  status = child_status(term_around_handler);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
    fail_noted("pselect: a signal sent around the handler that ended it waits for that handler", status);
  status = child_status(term_opened_by_pselect);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM) fail("pselect: a signal its mask opens ends the process", status);
  status = child_status(sent_as_pselect_begins);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("pselect: a signal its mask blocks does not end it", status);

  // A thread in sigwait.
  for (sigwait_open = 0; sigwait_open < 2; ++sigwait_open) {
    status = child_status(sigwait_takes_sent);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
      fail("sigwait takes a signal sent to its thread", sigwait_open * 65536 + status);
  }
  status = child_status(sigwait_takes_caught);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("sigwait takes a caught signal, and no handler runs", status);
  status = child_status(sigwait_holds_caught);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("sigwait: a caught signal outside its set waits for it to end", status);
  status = child_status(sigwait_holds_term);
  if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGTERM || strcmp(notes, "kw"))
    fail_noted("sigwait: a signal outside its set ends the process once the wait is over", status);
  for (sigwait_open = 0; sigwait_open < 2; ++sigwait_open) {
    status = child_status(sigwait_takes_first);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
      fail("sigwait takes the first of two signals sent to its thread", sigwait_open * 65536 + status);
  }
  status = child_status(sigwait_takes_both);
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) fail("sigwait takes a signal of the process's and one of its thread's", status);
  for (waited = 0; waited < sizeof kWaited / sizeof kWaited[0]; ++waited) {
    status = child_status(sigwait_takes_any);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
      fail("sigwait takes a signal whatever its action", kWaited[waited].sig * 65536 + status);
  }

  // The sender a handler is told, with si_code 0: this process for a signal that is open
  // when it is sent, and none for one that waited (XNU notes the sender only of a signal
  // it finds caught and open). Another process sends both signals first, so that what is
  // kept of a signal's last sender is neither.
  catch_info(SIGUSR1);
  catch_info(SIGUSR2);
  before = atomic_load(&runs);
  pid_t other = fork();
  if (other == 0) {
    kill(getppid(), SIGUSR1);
    kill(getppid(), SIGUSR2);
    _exit(0);
  }
  while (waitpid(other, &status, 0) < 0 && errno == EINTR) {}
  if (wait_runs(before + 2) != before + 2) fail("a child's signals", atomic_load(&runs));
  signal(SIGUSR1, SIG_DFL);
  before = atomic_load(&runs);
  if (pthread_kill(self, SIGUSR2)) fail("pthread_kill to itself", 0);
  check_told("sender: open", SIGUSR2, before, getpid());
  before = atomic_load(&runs);
  block(SIGUSR2, SIG_BLOCK);
  pthread_kill(self, SIGUSR2);
  if (atomic_load(&runs) != before) fail("sender: blocked does not run", atomic_load(&runs));
  block(SIGUSR2, SIG_UNBLOCK);
  check_told("sender: caught and blocked", SIGUSR2, before, 0);
  before = atomic_load(&runs);
  block(SIGUSR1, SIG_BLOCK);
  pthread_kill(self, SIGUSR1);  // no handler yet: it waits
  catch_info(SIGUSR1);
  block(SIGUSR1, SIG_UNBLOCK);
  check_told("sender: handler set while it waited", SIGUSR1, before, 0);

  // Sent while the thread opens its mask: none is lost.
  catch(SIGUSR1);
  start(&t, toggling, &w);
  int late = 0;
  for (int round = 1; round <= kRounds; ++round) {
    for (int i = 0; i < 5000 && atomic_load(&w.go) < round; ++i) usleep(100);
    if (pthread_kill(t, SIGUSR1)) fail("pthread_kill to a toggling worker", round);
    for (int i = 0; i < 100000 && atomic_load(&w.returned) < round; ++i) usleep(100);
    if (atomic_load(&w.returned) < round) ++late;
    atomic_store(&w.interrupted, round);
  }
  pthread_join(t, NULL);
  if (late) fail("toggling: rounds that did not end", late);
  if (atomic_load(&w.pending)) fail("toggling: signals lost as the mask opened", atomic_load(&w.pending));

  if (failures) return 1;
  puts("done");
  return 0;
}
