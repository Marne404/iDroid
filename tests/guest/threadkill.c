// SPDX-License-Identifier: GPL-3.0-or-later

// pthread_kill sends its signal to the one thread it names: the handler runs on that
// thread, a signal the thread blocks waits for it alone, and a call it sleeps in comes
// back with EINTR. A signal nobody catches does to the process what it does by default,
// whichever thread was named, and once the thread opens its mask if it blocked it.
// raise() is pthread_kill(pthread_self()) in Apple's libc and abort() ends through it,
// so a raised signal that is caught runs its handler before raise returns, and an abort
// ends the process with SIGABRT.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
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

static void start(pthread_t* t, void* (*run)(void*), struct Worker* w) {
  memset(w, 0, sizeof *w);
  if (run == reading && pipe(w->pipe)) fail("pipe", errno);
  if (pthread_create(t, NULL, run, w)) {
    fail("pthread_create", 0);
    exit(1);
  }
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  if (!atomic_load(&w->ready)) fail("worker starts", 0);
}

// What a child that runs `body` ends with, as waitpid tells it.
static int child_status(void (*body)(void)) {
  int status = -1;
  pid_t pid = fork();
  if (pid == 0) {
    body();
    _exit(3);  // the signal did not end it
  }
  if (pid < 0 || waitpid(pid, &status, 0) != pid) return -1;
  return status;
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
static void raise_segv(void) { raise(SIGSEGV); }
static void kill_self_thread(void) { pthread_kill(pthread_self(), SIGKILL); }
static void raise_ignored_by_default(void) {
  raise(SIGURG);
  raise(SIGCHLD);
  raise(SIGIO);
  raise(SIGWINCH);
  _exit(0);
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

  if (failures) return 1;
  puts("done");
  return 0;
}
