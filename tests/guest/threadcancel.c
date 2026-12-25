// SPDX-License-Identifier: GPL-3.0-or-later

// pthread_cancel ends a thread at a cancellation point: one it is blocked in (a read, a
// sleep, a condition wait) comes back at once, its cleanup handlers run, and pthread_join
// answers PTHREAD_CANCELED. A thread that has disabled cancellation is left alone until it
// enables it again, one that reaches no cancellation point runs on to its own end, and a
// thread that has ended already is not harmed.
//
// libpthread keeps a thread's cancel state itself and asks the kernel for the rest:
// __pthread_markcancel interrupts the thread, __pthread_canceled tells a call that failed
// with EINTR whether that was a cancellation, and a marked thread does not begin another
// cancellation point. Those answers are asked for here directly as well. A call that is no
// cancellation point (read_nocancel) is not interrupted.
//
// A wait that goes on when it is interrupted (sigsuspend, sigwait, sem_wait, wait4) ends for a
// cancellation as well. What interrupts one call does not reach the thread's next. A canceled
// thread, or one that is ending, takes no signal of the process's that is sent from then on,
// whatever it is doing; one that it was handed before is its own, and is dealt with as its
// call ends. And a process that such a thread makes takes signals as any other.
//
// Every wait has a bound and every blocked worker a way out, so that a kernel that cancels
// nothing fails the checks and still reaches the end.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// __ulock_wait's operation, as libpthread and libdispatch use it (XNU bsd/sys/ulock.h).
#define UL_COMPARE_AND_WAIT 1
#define ULF_WAIT_CANCEL_POINT 0x00020000
#define ULF_NO_ERRNO 0x01000000

static int failures;

static void fail(const char* what, long got) {
  printf("FAIL %s (%ld)\n", what, got);
  ++failures;
}

struct Worker {
  atomic_int ready, cleaned, returned, survived, stop, spins;
  int pipe[2], way_out[2];
  int got, err, wrong;
  atomic_int in_cleanup;
  int unlocked, cleanup_got, cleanup_err;
  unsigned word;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  int flag;
  sem_t* sem;
  pid_t child;
  int opens;
  pthread_t joined;
};

// A worker prints nothing: with a cancellation due, its write would be the one to end it.
static void cleaned(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->cleaned, 1);
}

// Until the worker has run its cleanup handler or come back from its call, for `ms` sleeps of
// a millisecond at most (longer on a loaded phone). Whether the handler ran.
static int wait_end(struct Worker* w, int ms) {
  for (int i = 0; i < ms && !atomic_load(&w->cleaned) && !atomic_load(&w->returned); ++i) usleep(1000);
  return atomic_load(&w->cleaned);
}

static void start(pthread_t* t, void* (*run)(void*), struct Worker* w) {
  if (pthread_create(t, NULL, run, w)) {
    printf("FAIL pthread_create\n");
    _exit(1);
  }
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  if (!atomic_load(&w->ready)) fail("worker did not start", 0);
}

// The worker is on its way into the call it blocks in. Canceling is right at any moment (a
// mark that comes first ends the call as it begins), so this is no synchronisation: it only
// makes it likely that the call is the blocked one the case is about.
static void settle(void) { usleep(20000); }

// 0, or the errno a system call failed with.
static int sys(int number, long arg) {
  errno = 0;
  return syscall(number, arg) == -1 ? errno : 0;
}

static void* reads(void* arg) {
  struct Worker* w = arg;
  char b;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = (int)read(w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Waits for another thread's end, in a ulock wait that asks to be a cancellation point.
static void* joins(void* arg) {
  struct Worker* w = arg;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = pthread_join(w->joined, NULL);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* sleeps(void* arg) {
  struct Worker* w = arg;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = (int)sleep(4);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// A canceled condition wait holds the mutex again: the mutex checks its owner, and says so.
static void unlocks(void* arg) {
  struct Worker* w = arg;
  w->unlocked = pthread_mutex_unlock(&w->lock);
  atomic_store(&w->cleaned, 1);
}

static void* waits(void* arg) {
  struct Worker* w = arg;
  pthread_mutex_lock(&w->lock);
  pthread_cleanup_push(unlocks, w);
  atomic_store(&w->ready, 1);
  while (!w->flag) pthread_cond_wait(&w->cond, &w->lock);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  pthread_mutex_unlock(&w->lock);
  return w;
}

// A cleanup handler that blocks in a call of its own, which is whole: the cancellation that
// ended the worker's call is over, and interrupts nothing the thread does after it.
static void cleans_slowly(void* arg) {
  struct Worker* w = arg;
  char b;
  atomic_store(&w->in_cleanup, 1);
  errno = 0;
  w->cleanup_got = (int)read(w->way_out[0], &b, 1);
  w->cleanup_err = errno;
  atomic_store(&w->cleaned, 1);
}

static void* reads_cleans_slowly(void* arg) {
  struct Worker* w = arg;
  char b;
  pthread_cleanup_push(cleans_slowly, w);
  atomic_store(&w->ready, 1);
  w->got = (int)read(w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Reads twice. The first read gets its byte about when the cancellation comes, so the thread
// may be leaving that call by itself while the canceling thread is about to interrupt it;
// the second, or the first, ends it.
static void* reads_on(void* arg) {
  struct Worker* w = arg;
  char b;
  pthread_cleanup_push(cleans_slowly, w);
  atomic_store(&w->ready, 1);
  read(w->pipe[0], &b, 1);
  w->got = (int)read(w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Waits for a signal with every signal open, again after each one it takes.
static void* suspends(void* arg) {
  struct Worker* w = arg;
  sigset_t none;
  sigemptyset(&none);
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) sigsuspend(&none);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Waits in sigwait for the signal `opens`, which the thread that made it has blocked.
static void* sigwaits(void* arg) {
  struct Worker* w = arg;
  sigset_t waited;
  int sig = 0;
  sigemptyset(&waited);
  sigaddset(&waited, w->opens);
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->err = sigwait(&waited, &sig);
  w->got = sig;
  atomic_store(&w->returned, 1);
  pthread_testcancel();
  atomic_store(&w->survived, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* waits_on_semaphore(void* arg) {
  struct Worker* w = arg;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = sem_wait(w->sem);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Opens the signal `opens`, which the thread that made it has blocked, and waits on the
// semaphore through every signal it takes.
static void* waits_open_to(void* arg) {
  struct Worker* w = arg;
  sigset_t open;
  sigemptyset(&open);
  sigaddset(&open, w->opens);
  pthread_cleanup_push(cleaned, w);
  pthread_sigmask(SIG_UNBLOCK, &open, NULL);
  atomic_store(&w->ready, 1);
  do {
    w->got = sem_wait(w->sem);
    w->err = errno;
  } while (w->got < 0 && w->err == EINTR);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* waits_for_child(void* arg) {
  struct Worker* w = arg;
  int status = 0;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = (int)waitpid(w->child, &status, 0);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// A ulock wait that is a cancellation point and answers errors as negative results. One that
// is interrupted while it waits answers -EINTR, which is no error to libsystem. One that
// begins with the cancellation due does not begin, and fails as every call does that ends at
// its entry, with the error EINTR: libsystem's stub asks about that one, and ends the thread
// there. (XNU's sys_ulock_wait2 tests for the cancellation before anything else.)
static void* waits_on_ulock(void* arg) {
  struct Worker* w = arg;
  const int op = UL_COMPARE_AND_WAIT | ULF_WAIT_CANCEL_POINT | ULF_NO_ERRNO;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  errno = 0;
  w->got = syscall(SYS_ulock_wait, op, &w->word, 0, 3000000);  // 3 s at most
  w->err = errno;
  atomic_store(&w->in_cleanup, 1);  // (the first wait is over)
  w->cleanup_got = syscall(SYS_ulock_wait, op, &w->word, 0, 3000000);
  w->cleanup_err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* guarded(void* arg) {
  struct Worker* w = arg;
  char b;
  int old = -1;
  pthread_cleanup_push(cleaned, w);
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
  w->wrong = old != PTHREAD_CANCEL_ENABLE;
  atomic_store(&w->ready, 1);
  w->got = (int)read(w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
  w->wrong |= (old != PTHREAD_CANCEL_DISABLE) << 1;
  pthread_testcancel();
  atomic_store(&w->survived, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* reads_nocancel(void* arg) {
  struct Worker* w = arg;
  char b;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = (int)syscall(SYS_read_nocancel, w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_testcancel();
  atomic_store(&w->survived, 1);
  pthread_cleanup_pop(0);
  return w;
}

static void* spins(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) atomic_fetch_add(&w->spins, 1);
  atomic_store(&w->returned, 1);
  return w;
}

static void* quick(void* arg) { return arg; }

// The kernel's answers to a thread about itself, which libpthread knows nothing of here: a
// mark does not count while cancellation is disabled, and once it is enabled the next
// cancellation point does not begin (the byte it would read stays in the pipe) and ends the
// thread through libsystem's question. Each wrong answer is a bit of `wrong`.
static void* asks(void* arg) {
  struct Worker* w = arg;
  const long self = pthread_mach_thread_np(pthread_self());
  char b;
  pthread_cleanup_push(cleaned, w);
  w->wrong |= (sys(SYS___pthread_canceled, 2) != 0) << 0;
  w->wrong |= (sys(SYS___pthread_markcancel, self) != 0) << 1;
  w->wrong |= (sys(SYS___pthread_canceled, 0) != EINVAL) << 2;
  w->wrong |= (read(w->pipe[0], &b, 1) != 1) << 3;
  w->wrong |= (sys(SYS___pthread_markcancel, self) != 0) << 4;  // a second mark is no error
  w->wrong |= (sys(SYS___pthread_canceled, 1) != 0) << 5;
  w->got = (int)read(w->pipe[0], &b, 1);
  w->err = errno;
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

static atomic_int handled, handled_here;
static _Atomic(pthread_t) ending;
static void on_usr1(int sig) {
  (void)sig;
  if (pthread_equal(pthread_self(), atomic_load(&ending))) atomic_fetch_add(&handled_here, 1);
  atomic_fetch_add(&handled, 1);
}

static atomic_int children, child_told, child_code, child_status;
static void on_chld(int sig, siginfo_t* info, void* context) {
  (void)sig;
  (void)context;
  atomic_store(&child_told, info->si_pid);
  atomic_store(&child_code, info->si_code);
  atomic_store(&child_status, info->si_status);
  atomic_fetch_add(&children, 1);
}

// Takes the process's signals when no other thread does: it runs until told to stop.
static void* takes(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) getppid();
  return w;
}

// Marked for cancellation while it has cancellation disabled: no call of its ends for it, and
// from the mark on it takes no signal of the process's. The kernel is told both directly:
// pthread_cancel does not pass a mark on for a thread that does not take it.
static void* marked_while_disabled(void* arg) {
  struct Worker* w = arg;
  w->wrong |= sys(SYS___pthread_canceled, 2) != 0;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) {
    getppid();  // (a call, and no cancellation point)
    atomic_fetch_add(&w->spins, 1);
  }
  return w;
}

// Ending, and waiting with every signal open (pselect with an empty mask): the mask a thread
// waits with opens nothing for one that takes no signal any more, and the wait runs its time.
static void* ends_waiting(void* arg) {
  struct Worker* w = arg;
  sigset_t none;
  sigemptyset(&none);
  w->wrong |= sys(SYS___disable_threadsignal, 1) != 0;
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) {
    struct timespec ts = {0, 20 * 1000 * 1000};
    if (pselect(0, NULL, NULL, NULL, &ts, &none) != 0) {
      w->wrong |= 2;
      w->err = errno;
    }
    atomic_fetch_add(&w->spins, 1);
  }
  return w;
}

// Sends the process SIGUSR1 twenty times while only `w`'s thread and one other have it open,
// started before or after it (a host that asks threads in turn asks one of them first). Or,
// with `other_first` -1, once while only `w`'s thread has it open: the signal waits until
// the main thread opens it. 0, or what went wrong: 1 a signal nobody took, 2 `w`'s thread
// took one, 8 the signal did not wait.
static int signals_pass_by(void* (*run)(void*), struct Worker* w, pthread_t* t, int mark, int other_first) {
  struct Worker other = {0};
  pthread_t taker;
  sigset_t usr1, old;
  int wrong = 0;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  atomic_store(&handled, 0);
  atomic_store(&handled_here, 0);
  if (other_first > 0) start(&taker, takes, &other);
  start(t, run, w);
  atomic_store(&ending, *t);
  if (other_first == 0) start(&taker, takes, &other);
  pthread_sigmask(SIG_BLOCK, &usr1, &old);
  // (No signal is the worker's once the mark is made, and nothing is waited for after it.)
  if (mark && sys(SYS___pthread_markcancel, pthread_mach_thread_np(*t))) wrong |= 4;
  if (other_first < 0) {
    kill(getpid(), SIGUSR1);
    usleep(100000);
    if (atomic_load(&handled)) wrong |= 8;
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    for (int n = 0; n < 2000 && !atomic_load(&handled); ++n) usleep(1000);
    if (!atomic_load(&handled)) wrong |= 1;
    if (atomic_load(&handled_here)) wrong |= 2;
    return wrong;
  }
  for (int i = 0; i < 20; ++i) {
    const int before = atomic_load(&handled);
    kill(getpid(), SIGUSR1);
    for (int n = 0; n < 2000 && atomic_load(&handled) == before; ++n) usleep(1000);
    if (atomic_load(&handled) == before) wrong |= 1;
  }
  if (atomic_load(&handled_here)) wrong |= 2;
  atomic_store(&other.stop, 1);
  pthread_join(taker, NULL);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  return wrong;
}

// A thread that is ending (__disable_threadsignal is the first thing pthread_exit does) takes
// no cancellation: a mark is accepted, and neither answered nor acted on. Nor does it take a
// signal of the process's any more, which another thread then takes, though the mask it reads
// as its own is as it was.
static void* ends(void* arg) {
  struct Worker* w = arg;
  const long self = pthread_mach_thread_np(pthread_self());
  sigset_t mask;
  char b;
  sigemptyset(&mask);
  atomic_store(&ending, pthread_self());
  w->wrong |= (sys(SYS___disable_threadsignal, 1) != 0) << 0;
  w->wrong |= (sys(SYS___pthread_markcancel, self) != 0) << 1;
  w->wrong |= (sys(SYS___pthread_canceled, 0) != EINVAL) << 2;
  w->wrong |= (read(w->pipe[0], &b, 1) != 1) << 3;
  w->wrong |= (pthread_sigmask(SIG_BLOCK, NULL, &mask) != 0 || sigismember(&mask, SIGUSR1)) << 4;
  for (int i = 0; i < 20; ++i) {
    const int before = atomic_load(&handled);
    kill(getpid(), SIGUSR1);
    for (int n = 0; n < 2000 && atomic_load(&handled) == before; ++n) usleep(1000);
    if (atomic_load(&handled) == before) w->wrong |= 1 << 5;  // nobody took it
  }
  w->wrong |= (atomic_load(&handled_here) != 0) << 6;
  return w;
}

// Sends itself SIGUSR1, for which it has a handler. 0, or 1 if the handler did not run.
static int takes_a_signal(void) {
  atomic_store(&handled, 0);
  signal(SIGUSR1, on_usr1);
  kill(getpid(), SIGUSR1);
  for (int i = 0; i < 2000 && !atomic_load(&handled); ++i) usleep(1000);
  return !atomic_load(&handled);
}

// A thread that is ending makes two children, of which the second goes on to run this program
// anew, from a thread that is ending as well. What they have of the thread is its mask, which
// has every signal open, and not that it takes none any more: each child takes the signal it
// sends itself. What went wrong: 1 __disable_threadsignal, 2 and 4 no child, 8 and 16 the
// child took no signal, by fork and by exec.
static const char* self;
static void* ends_and_forks(void* arg) {
  struct Worker* w = arg;
  char* const again[] = {(char*)self, (char*)"takes-a-signal", NULL};
  w->wrong |= sys(SYS___disable_threadsignal, 1) != 0;
  atomic_store(&w->ready, 1);
  for (int exec = 0; exec < 2; ++exec) {
    int status = 0;
    const pid_t child = fork();
    if (child == 0) {
      if (!exec) _exit(takes_a_signal());
      sys(SYS___disable_threadsignal, 1);
      execv(self, again);
      _exit(2);
    }
    if (child < 0 || waitpid(child, &status, 0) != child) w->wrong |= 2 << exec;
    else if (!WIFEXITED(status) || WEXITSTATUS(status)) w->wrong |= 8 << exec;
  }
  return w;
}

// The way out for a sigsuspend that no cancellation ended: a signal that only its thread has
// open. Whether the thread ended; one that did not takes no signal either, and stays.
static int end_suspended(struct Worker* w) {
  sigset_t usr1, old;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  atomic_store(&w->stop, 1);
  pthread_sigmask(SIG_BLOCK, &usr1, &old);
  kill(getpid(), SIGUSR1);
  for (int i = 0; i < 2000 && !atomic_load(&w->cleaned) && !atomic_load(&w->returned); ++i) usleep(1000);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  return atomic_load(&w->cleaned) || atomic_load(&w->returned);
}

static atomic_int terms;
static void on_term(int sig) {
  (void)sig;
  atomic_fetch_add(&terms, 1);
}

// In a child of its own, for what goes wrong here ends the process: SIGTERM is caught, and the
// process sends itself one while only a worker in sem_wait has it open. Then its action goes
// back to the default, `by_way_of` SIG_IGN or at once, and the worker is canceled. On XNU the
// worker has taken the signal in its wait by then. In ikernel it still holds it, and finds no
// handler for it as its wait ends: the signal is dropped, and does not come back for the
// default to end the process. What went wrong: 1 the setting up, 2 the worker was not handed
// the signal, 4 it was not canceled, 8 the handler ran (and from in_child: 16 no child, 32
// the child was ended by a signal, 64 it did not end).
static int held_then_default(int by_way_of) {
  struct Worker w = {0};
  sigset_t term, old, pending;
  pthread_t t;
  void* result = NULL;
  char name[32];
  int wrong = 0, taken = 0;
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  snprintf(name, sizeof name, "/threadcancel.%d", (int)getpid());
  sem_unlink(name);
  w.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
  if (w.sem == SEM_FAILED) return 1;
  sem_unlink(name);
  pthread_sigmask(SIG_BLOCK, &term, &old);
  if (signal(SIGTERM, on_term) == SIG_ERR) wrong |= 1;
  w.opens = SIGTERM;
  start(&t, waits_open_to, &w);
  settle();
  kill(getpid(), SIGTERM);
  // Pending for this thread, which has it blocked, until the worker is handed it.
  for (int i = 0; i < 5000 && !taken; ++i) {
    sigemptyset(&pending);
    taken = sigpending(&pending) == 0 && !sigismember(&pending, SIGTERM);
    if (!taken) usleep(1000);
  }
  if (!taken) wrong |= 2;
  settle();
  atomic_store(&terms, 0);  // (the worker's own taking of it, on XNU, does not count)
  if (by_way_of && signal(SIGTERM, SIG_IGN) == SIG_ERR) wrong |= 1;
  if (signal(SIGTERM, SIG_DFL) == SIG_ERR) wrong |= 1;
  pthread_sigmask(SIG_SETMASK, &old, NULL);
  if (pthread_cancel(t) || !wait_end(&w, 3000)) wrong |= 4;
  sem_post(w.sem);  // the way out for a wait that nothing ended
  if (pthread_join(t, &result) || result != PTHREAD_CANCELED) wrong |= 4;
  usleep(50000);
  if (atomic_load(&terms)) wrong |= 8;
  sem_close(w.sem);
  return wrong;
}

// Runs `run(a)` in a child and waits for it, ten seconds at most. What the child says went
// wrong, or 16 no child, 32 the child was ended by a signal, 64 it did not end.
static int in_child(int (*run)(int), int a) {
  int status = 0;
  pid_t got = 0;
  const pid_t child = fork();
  if (child == 0) _exit(run(a));
  if (child < 0) return 16;
  for (int i = 0; i < 10000 && (got = waitpid(child, &status, WNOHANG)) == 0; ++i) usleep(1000);
  if (got != child) {
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    return 64;
  }
  return WIFEXITED(status) ? WEXITSTATUS(status) : 32;
}

// The main thread of a process ends, as in a program that calls dispatch_main, and a signal
// the process sends itself then is for the thread that is left. That one has it open, or,
// `blocked`, opens it only a moment later, and until then the signal waits. In a child: 0, or
// 1 no thread, 2 the signal did not wait, 8 the handler did not run.
static void* outlives_main(void* arg) {
  sigset_t usr1;
  usleep(50000);  // (the main thread has ended by then)
  if (!arg) _exit(takes_a_signal() ? 8 : 0);
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  atomic_store(&handled, 0);
  signal(SIGUSR1, on_usr1);
  pthread_sigmask(SIG_BLOCK, &usr1, NULL);
  kill(getpid(), SIGUSR1);
  usleep(50000);
  if (atomic_load(&handled)) _exit(2);
  pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
  for (int i = 0; i < 2000 && !atomic_load(&handled); ++i) usleep(1000);
  _exit(atomic_load(&handled) == 1 ? 0 : 8);
}
static int main_thread_ends(int blocked) {
  static char yes;
  pthread_t t;
  if (pthread_create(&t, NULL, outlives_main, blocked ? &yes : NULL)) return 1;
  pthread_exit(NULL);
}

static void open_pipe(struct Worker* w) {
  if (pipe(w->pipe)) {
    printf("FAIL pipe\n");
    _exit(1);
  }
}

static void close_pipe(struct Worker* w) {
  close(w->pipe[0]);
  close(w->pipe[1]);
}

int main(int argc, char** argv) {
  if (argc > 1 && !strcmp(argv[1], "takes-a-signal")) return takes_a_signal();
  self = argv[0];
  setvbuf(stdout, NULL, _IONBF, 0);
  pthread_t t;
  void* result;
  int rc;

  // The kernel, asked by a thread nobody canceled, and about ports that name no thread.
  if ((rc = sys(SYS___pthread_canceled, 0)) != EINVAL) fail("__pthread_canceled(0), not canceled", rc);
  if ((rc = sys(SYS___pthread_markcancel, 0)) != ESRCH) fail("__pthread_markcancel(no port)", rc);
  if ((rc = sys(SYS___pthread_markcancel, mach_task_self())) != ESRCH)
    fail("__pthread_markcancel(the task's port)", rc);
  if ((rc = sys(SYS___pthread_canceled, 2)) != 0) fail("__pthread_canceled(2)", rc);
  if ((rc = sys(SYS___pthread_canceled, 1)) != 0) fail("__pthread_canceled(1)", rc);

  // Blocked in read on an empty pipe.
  {
    struct Worker w = {0};
    open_pipe(&w);
    start(&t, reads, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("read: pthread_cancel", rc);
    if (!wait_end(&w, 3000)) fail("read: not canceled while blocked", atomic_load(&w.returned));
    write(w.pipe[1], "x", 1);  // the way out for a read that nothing interrupted
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("read: pthread_join", rc);
    if (result != PTHREAD_CANCELED) fail("read: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("read: cleanup handler did not run", 0);
    if (atomic_load(&w.returned)) fail("read: returned to the canceled thread", w.got < 0 ? w.err : w.got);
    close_pipe(&w);
  }

  // Canceled as it goes into the read, at every distance from it: a cancellation that comes
  // before the read has begun to wait ends it all the same.
  for (int round = 0; round < 300; ++round) {
    struct Worker w = {0};
    open_pipe(&w);
    start(&t, reads, &w);
    for (volatile int spin = 0; spin < round * 40; ++spin) {}
    if ((rc = pthread_cancel(t))) fail("read, entering: pthread_cancel", rc);
    const int ended = wait_end(&w, 3000);
    write(w.pipe[1], "x", 1);
    result = NULL;
    pthread_join(t, &result);
    close_pipe(&w);
    if (!ended || result != PTHREAD_CANCELED) {
      fail("read, entering: not canceled (round)", round);
      break;
    }
  }

  // The cleanup handler blocks in a read of its own, which gets its byte fifty milliseconds
  // later: nothing that canceled the first read interrupts the second.
  {
    struct Worker w = {0};
    open_pipe(&w);
    if (pipe(w.way_out)) fail("pipe", errno);
    start(&t, reads_cleans_slowly, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("slow cleanup: pthread_cancel", rc);
    for (int i = 0; i < 3000 && !atomic_load(&w.in_cleanup) && !atomic_load(&w.returned); ++i) usleep(1000);
    if (!atomic_load(&w.in_cleanup)) fail("slow cleanup: not canceled while blocked", atomic_load(&w.returned));
    usleep(50000);
    if (atomic_load(&w.cleaned)) fail("slow cleanup: the handler's read was interrupted", w.cleanup_err);
    write(w.way_out[1], "y", 1);
    write(w.pipe[1], "x", 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("slow cleanup: pthread_join", rc);
    if (result != PTHREAD_CANCELED) fail("slow cleanup: joined value is not PTHREAD_CANCELED", (long)result);
    if (w.cleanup_got != 1) fail("slow cleanup: the handler's read did not get its byte", w.cleanup_err);
    close_pipe(&w);
    close(w.way_out[0]);
    close(w.way_out[1]);
  }

  // Waiting for another thread's end, which stays for the main thread to wait for.
  {
    struct Worker other = {0}, w = {0};
    open_pipe(&other);
    start(&w.joined, reads, &other);
    start(&t, joins, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("join: pthread_cancel", rc);
    if (!wait_end(&w, 3000)) fail("join: not canceled while waiting", atomic_load(&w.returned));
    write(other.pipe[1], "x", 1);  // the other thread's end, and the way out for a join
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("join: pthread_join", rc);
    if (result != PTHREAD_CANCELED) fail("join: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("join: cleanup handler did not run", 0);
    if (atomic_load(&w.returned)) {
      fail("join: returned to the canceled thread", w.got);
    } else {
      result = NULL;
      if ((rc = pthread_join(w.joined, &result))) fail("join: the other thread is not left to join", rc);
      if (result != &other) fail("join: the other thread's value", (long)result);
    }
    close_pipe(&other);
  }

  // Asleep. It wakes by itself after four seconds, canceled or not.
  {
    struct Worker w = {0};
    start(&t, sleeps, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("sleep: pthread_cancel", rc);
    if (!wait_end(&w, 2000)) fail("sleep: not canceled while asleep", atomic_load(&w.returned));
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("sleep: pthread_join", rc);
    if (result != PTHREAD_CANCELED) fail("sleep: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("sleep: cleanup handler did not run", 0);
    if (atomic_load(&w.returned)) fail("sleep: returned to the canceled thread", w.got);
  }

  // Waiting on a condition: the handler finds the mutex held again.
  {
    struct Worker w = {0};
    pthread_mutexattr_t checks;
    pthread_mutexattr_init(&checks);
    pthread_mutexattr_settype(&checks, PTHREAD_MUTEX_ERRORCHECK);
    pthread_mutex_init(&w.lock, &checks);
    pthread_cond_init(&w.cond, NULL);
    w.unlocked = -1;
    start(&t, waits, &w);
    pthread_mutex_lock(&w.lock);  // ours once the worker's wait has given it up
    pthread_mutex_unlock(&w.lock);
    settle();
    if ((rc = pthread_cancel(t))) fail("condition: pthread_cancel", rc);
    if (!wait_end(&w, 3000)) fail("condition: not canceled while waiting", atomic_load(&w.returned));
    // The way out for a wait that nothing interrupted. Not a lock that waits: a canceled
    // thread whose handler did not run has ended with the mutex.
    for (int i = 0; i < 2000; ++i) {
      if (pthread_mutex_trylock(&w.lock) == 0) {
        w.flag = 1;
        pthread_cond_broadcast(&w.cond);
        pthread_mutex_unlock(&w.lock);
        break;
      }
      usleep(1000);
    }
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("condition: pthread_join", rc);
    if (result != PTHREAD_CANCELED) fail("condition: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("condition: cleanup handler did not run", 0);
    if (w.unlocked) fail("condition: the handler did not hold the mutex", w.unlocked);
    if (atomic_load(&w.returned)) fail("condition: the wait returned to the canceled thread", 0);
    if ((rc = pthread_mutex_trylock(&w.lock))) fail("condition: mutex left locked", rc);
    else pthread_mutex_unlock(&w.lock);
  }

  // Canceled as it goes into the condition wait, at every distance from it.
  for (int round = 0; round < 300; ++round) {
    struct Worker w = {0};
    pthread_mutex_init(&w.lock, NULL);
    pthread_cond_init(&w.cond, NULL);
    w.unlocked = -1;
    start(&t, waits, &w);
    for (volatile int spin = 0; spin < round * 40; ++spin) {}
    if ((rc = pthread_cancel(t))) fail("condition, entering: pthread_cancel", rc);
    const int ended = wait_end(&w, 3000);
    for (int i = 0; i < 2000; ++i) {
      if (pthread_mutex_trylock(&w.lock) == 0) {
        w.flag = 1;
        pthread_cond_broadcast(&w.cond);
        pthread_mutex_unlock(&w.lock);
        break;
      }
      usleep(1000);
    }
    result = NULL;
    pthread_join(t, &result);
    if (!ended || result != PTHREAD_CANCELED) {
      fail("condition, entering: not canceled (round)", round);
      break;
    }
  }

  // In a ulock wait that answers errors as negative results.
  {
    struct Worker w = {0};
    start(&t, waits_on_ulock, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("ulock: pthread_cancel", rc);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ulock: pthread_join", rc);
    if (!atomic_load(&w.in_cleanup)) fail("ulock: ended in the wait that was interrupted", 0);
    else if (w.got != -EINTR || w.err) fail("ulock: interrupted while it waits, not -EINTR", w.got == -1 ? w.err : w.got);
    if (atomic_load(&w.returned))
      fail("ulock: begun with a cancellation due, not the error EINTR", w.cleanup_got == -1 ? w.cleanup_err : w.cleanup_got);
    if (result != PTHREAD_CANCELED) fail("ulock: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("ulock: cleanup handler did not run", 0);
  }

  // Cancellation disabled: the blocked read is left alone, gets its byte, and the thread ends
  // at pthread_testcancel once it has enabled cancellation again.
  {
    struct Worker w = {0};
    open_pipe(&w);
    start(&t, guarded, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("disabled: pthread_cancel", rc);
    for (int i = 0; i < 200 && !atomic_load(&w.returned) && !atomic_load(&w.cleaned); ++i) usleep(1000);
    if (atomic_load(&w.returned) || atomic_load(&w.cleaned))
      fail("disabled: the read was interrupted", atomic_load(&w.cleaned) ? -1 : w.err);
    write(w.pipe[1], "x", 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("disabled: pthread_join", rc);
    if (w.got != 1) fail("disabled: the read did not get its byte", w.got < 0 ? w.err : w.got);
    if (w.wrong) fail("disabled: pthread_setcancelstate's old states", w.wrong);
    if (atomic_load(&w.survived)) fail("disabled: pthread_testcancel returned", 0);
    if (result != PTHREAD_CANCELED) fail("disabled: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("disabled: cleanup handler did not run", 0);
    close_pipe(&w);
  }

  // Blocked in a call that is no cancellation point: left alone as well, and ended by the
  // next cancellation point after it.
  {
    struct Worker w = {0};
    open_pipe(&w);
    start(&t, reads_nocancel, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("nocancel: pthread_cancel", rc);
    for (int i = 0; i < 200 && !atomic_load(&w.returned) && !atomic_load(&w.cleaned); ++i) usleep(1000);
    if (atomic_load(&w.returned) || atomic_load(&w.cleaned))
      fail("nocancel: read_nocancel was interrupted", atomic_load(&w.cleaned) ? -1 : w.err);
    write(w.pipe[1], "x", 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("nocancel: pthread_join", rc);
    if (w.got != 1) fail("nocancel: read_nocancel did not get its byte", w.got < 0 ? w.err : w.got);
    if (atomic_load(&w.survived)) fail("nocancel: pthread_testcancel returned", 0);
    if (result != PTHREAD_CANCELED) fail("nocancel: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("nocancel: cleanup handler did not run", 0);
    close_pipe(&w);
  }

  // No cancellation point: the worker runs on, and ends with its own value when it chooses.
  {
    struct Worker w = {0};
    start(&t, spins, &w);
    if ((rc = pthread_cancel(t))) fail("spinning: pthread_cancel", rc);
    int before = atomic_load(&w.spins), moved = 0;
    for (int i = 0; i < 100; ++i) {
      usleep(1000);
      int now = atomic_load(&w.spins);
      moved += now != before;
      before = now;
    }
    if (moved < 50) fail("spinning: the worker stopped running", moved);
    if (atomic_load(&w.returned)) fail("spinning: the worker ended early", 0);
    atomic_store(&w.stop, 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("spinning: pthread_join", rc);
    if (!atomic_load(&w.returned)) fail("spinning: the worker did not reach its end", 0);
    if (result != &w) fail("spinning: joined value is not the worker's own", (long)result);
  }

  // Ended, not yet joined: nothing left to cancel, and its value is kept.
  {
    struct Worker w = {0};
    atomic_store(&w.ready, 1);
    start(&t, quick, &w);
    for (int i = 0; i < 5000 && pthread_kill(t, 0) != ESRCH; ++i) usleep(1000);
    if ((rc = pthread_cancel(t))) fail("ended: pthread_cancel", rc);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ended: pthread_join", rc);
    if (result != &w) fail("ended: joined value is not the thread's own", (long)result);
  }

  // The kernel's answers to a thread that marks itself.
  {
    struct Worker w = {0};
    open_pipe(&w);
    write(w.pipe[1], "ab", 2);
    atomic_store(&w.ready, 1);
    start(&t, asks, &w);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("asked: pthread_join", rc);
    if (w.wrong) fail("asked: wrong answers (bits)", w.wrong);
    if (atomic_load(&w.returned))
      fail("asked: the read began with a cancellation due", w.got < 0 ? w.err : w.got);
    if (result != PTHREAD_CANCELED) fail("asked: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("asked: cleanup handler did not run", 0);
    char b = 0;
    fcntl(w.pipe[0], F_SETFL, O_NONBLOCK);
    if (read(w.pipe[0], &b, 1) != 1 || b != 'b') fail("asked: the byte of the read that did not begin", b);
    close_pipe(&w);
  }
  {
    struct Worker w = {0};
    open_pipe(&w);
    write(w.pipe[1], "a", 1);
    atomic_store(&w.ready, 1);
    signal(SIGUSR1, on_usr1);
    start(&t, ends, &w);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ending: pthread_join", rc);
    if (w.wrong) fail("ending: wrong answers (bits)", w.wrong);
    if (result != &w) fail("ending: joined value is not the thread's own", (long)result);
    close_pipe(&w);
  }

  // Marked while its cancellation is disabled, marked while it runs without a call, and ending
  // while it waits with an empty mask: the process's signals go to another thread.
  for (int other_first = -1; other_first < 2; ++other_first) {
    struct Worker w = {0};
    rc = signals_pass_by(marked_while_disabled, &w, &t, 1, other_first);
    if (rc) fail("marked while disabled: signals (bits)", rc);
    if (w.wrong) fail("marked while disabled: __pthread_canceled(2)", w.wrong);
    atomic_store(&w.stop, 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("marked while disabled: pthread_join", rc);
    if (result != &w) fail("marked while disabled: joined value is not the worker's own", (long)result);
  }
  for (int other_first = -1; other_first < 2; ++other_first) {
    struct Worker w = {0};
    rc = signals_pass_by(spins, &w, &t, 1, other_first);
    if (rc) fail("marked while spinning: signals (bits)", rc);
    atomic_store(&w.stop, 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("marked while spinning: pthread_join", rc);
    if (result != &w) fail("marked while spinning: joined value is not the worker's own", (long)result);
  }
  for (int other_first = -1; other_first < 2; ++other_first) {
    struct Worker w = {0};
    rc = signals_pass_by(ends_waiting, &w, &t, 0, other_first);
    if (rc) fail("ending, waiting: signals (bits)", rc);
    atomic_store(&w.stop, 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ending, waiting: pthread_join", rc);
    if (w.wrong) fail("ending, waiting: the wait was cut short (bits)", w.wrong & 2 ? w.err * 4 + w.wrong : w.wrong);
    if (result != &w) fail("ending, waiting: joined value is not the thread's own", (long)result);
  }

  // What a thread that is ending makes is a process like any other.
  {
    struct Worker w = {0};
    start(&t, ends_and_forks, &w);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ending, forking: pthread_join", rc);
    if (w.wrong) fail("ending, forking: what went wrong (bits)", w.wrong);
    if (result != &w) fail("ending, forking: joined value is not the thread's own", (long)result);
  }
  if ((rc = in_child(main_thread_ends, 0))) fail("main thread ended: a signal of the process's (bits)", rc);
  if ((rc = in_child(main_thread_ends, 1)))
    fail("main thread ended: a signal that the thread left has blocked (bits)", rc);

  // The worker's read gets its byte as the cancellation comes, at every distance from it:
  // the worker leaves the call by itself while the canceling thread is about to interrupt
  // it. What was meant for that call does not reach the read its cleanup handler blocks in
  // afterwards, which gets its byte five milliseconds later.
  for (int round = 0; round < 200; ++round) {
    struct Worker w = {0};
    open_pipe(&w);
    if (pipe(w.way_out)) fail("pipe", errno);
    start(&t, reads_on, &w);
    usleep(300);  // (in its first read by now, as a rule)
    write(w.pipe[1], "x", 1);
    for (volatile int spin = 0; spin < round * 200; ++spin) {}
    if ((rc = pthread_cancel(t))) fail("leaving: pthread_cancel", rc);
    for (int i = 0; i < 3000 && !atomic_load(&w.in_cleanup) && !atomic_load(&w.returned); ++i) usleep(1000);
    const int canceled = atomic_load(&w.in_cleanup);
    usleep(5000);
    const int cut = atomic_load(&w.cleaned);
    write(w.way_out[1], "y", 1);
    write(w.pipe[1], "x", 1);  // the way out for a second read that nothing ended
    result = NULL;
    pthread_join(t, &result);
    close_pipe(&w);
    close(w.way_out[0]);
    close(w.way_out[1]);
    if (!canceled || result != PTHREAD_CANCELED) {
      fail("leaving: not canceled (round)", round);
      break;
    }
    if (cut || w.cleanup_got != 1) {
      fail("leaving: the handler's read was interrupted (round)", round);
      break;
    }
  }

  // Canceled while it is blocked in a call that is no cancellation point, with the signal
  // open that the main thread has blocked: a signal that is sent after that is not the
  // canceled thread's. It waits, and the main thread takes it when it opens it. The call goes
  // on until it has its byte, and the worker's pthread_testcancel ends the worker.
  {
    struct Worker w = {0};
    sigset_t usr1, old, pending;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    sigemptyset(&pending);
    open_pipe(&w);
    atomic_store(&handled, 0);
    atomic_store(&handled_here, 0);
    start(&t, reads_nocancel, &w);
    atomic_store(&ending, t);
    settle();
    pthread_sigmask(SIG_BLOCK, &usr1, &old);
    if ((rc = pthread_cancel(t))) fail("signal kept: pthread_cancel", rc);
    kill(getpid(), SIGUSR1);
    usleep(100000);
    if (atomic_load(&handled)) fail("signal kept: it did not wait for the main thread", atomic_load(&handled_here));
    if (sigpending(&pending) || !sigismember(&pending, SIGUSR1))
      fail("signal kept: not pending for the main thread", (long)pending);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    for (int n = 0; n < 2000 && !atomic_load(&handled); ++n) usleep(1000);
    if (atomic_load(&handled) != 1) fail("signal kept: the main thread did not get it once", atomic_load(&handled));
    if (atomic_load(&handled_here)) fail("signal kept: the canceled thread took it", atomic_load(&handled_here));
    if (atomic_load(&w.returned)) fail("signal kept: read_nocancel was interrupted", w.err);
    write(w.pipe[1], "x", 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("signal kept: pthread_join", rc);
    if (atomic_load(&w.survived)) fail("signal kept: pthread_testcancel returned", 0);
    if (result != PTHREAD_CANCELED) fail("signal kept: joined value is not PTHREAD_CANCELED", (long)result);
    if (!atomic_load(&w.cleaned)) fail("signal kept: cleanup handler did not run", 0);
    close_pipe(&w);
  }

  // Blocked in sigsuspend, which goes on when it is interrupted for nothing: a cancellation
  // ends it. The worker's record is static here and below, for a worker that stays behind.
  {
    static struct Worker w;
    start(&t, suspends, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("sigsuspend: pthread_cancel", rc);
    int ended = wait_end(&w, 3000);
    if (!ended) fail("sigsuspend: not canceled while waiting", atomic_load(&w.returned));
    if (ended || end_suspended(&w)) {
      result = NULL;
      if ((rc = pthread_join(t, &result))) fail("sigsuspend: pthread_join", rc);
      if (result != PTHREAD_CANCELED) fail("sigsuspend: joined value is not PTHREAD_CANCELED", (long)result);
      if (!atomic_load(&w.cleaned)) fail("sigsuspend: cleanup handler did not run", 0);
      if (atomic_load(&w.returned)) fail("sigsuspend: returned to the canceled thread", 0);
    } else {
      fail("sigsuspend: the wait takes no signal and does not end", 0);
      pthread_detach(t);
    }
  }

  // Blocked in sigwait, which goes on as well when it is interrupted for nothing: a
  // cancellation ends it, and no signal is taken for that. The way out for a wait that it
  // did not end is the signal the wait is for.
  {
    static struct Worker w;
    sigset_t usr2, old;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, &old);
    w.opens = SIGUSR2;
    start(&t, sigwaits, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("sigwait: pthread_cancel", rc);
    int ended = wait_end(&w, 3000);
    if (!ended) {
      fail("sigwait: not canceled while waiting", atomic_load(&w.returned));
      kill(getpid(), SIGUSR2);
      for (int i = 0; i < 2000 && !atomic_load(&w.cleaned) && !atomic_load(&w.survived); ++i) usleep(1000);
      ended = atomic_load(&w.cleaned) || atomic_load(&w.survived);
    }
    if (ended) {
      result = NULL;
      if ((rc = pthread_join(t, &result))) fail("sigwait: pthread_join", rc);
      if (result != PTHREAD_CANCELED) fail("sigwait: joined value is not PTHREAD_CANCELED", (long)result);
      if (!atomic_load(&w.cleaned)) fail("sigwait: cleanup handler did not run", 0);
      if (atomic_load(&w.returned)) fail("sigwait: returned to the canceled thread (signal)", w.got);
    } else {
      fail("sigwait: the wait takes no signal and does not end", 0);
      pthread_detach(t);
    }
    // Nothing of the way out is left for a later case.
    signal(SIGUSR2, SIG_IGN);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    signal(SIGUSR2, SIG_DFL);
  }

  // Canceled as it goes into sigsuspend, at every distance from it. A signal that only the
  // worker has open wakes it, and it goes into sigsuspend once more as the cancellation
  // comes. A mark between the call's look for it and its wait closes every signal to the
  // thread: the wait ends for the cancellation, or for nothing at all.
  {
    sigset_t usr1, old;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, &old);
    for (int round = 0; round < 300; ++round) {
      static struct Worker w;
      memset(&w, 0, sizeof w);
      start(&t, suspends, &w);
      kill(getpid(), SIGUSR1);
      for (volatile int spin = 0; spin < round * 200; ++spin) {}
      if ((rc = pthread_cancel(t))) fail("sigsuspend, entering: pthread_cancel", rc);
      const int ended = wait_end(&w, 3000);
      if (!ended && !end_suspended(&w)) {
        fail("sigsuspend, entering: the wait does not end (round)", round);
        pthread_detach(t);
        break;
      }
      result = NULL;
      pthread_join(t, &result);
      if (!ended || result != PTHREAD_CANCELED) {
        fail("sigsuspend, entering: not canceled (round)", round);
        break;
      }
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);  // (what no worker took is the main thread's)
  }

  // Blocked in sem_wait on a semaphore nobody posts.
  {
    struct Worker w = {0};
    char name[32];
    snprintf(name, sizeof name, "/threadcancel.%d", (int)getpid());
    sem_unlink(name);
    w.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (w.sem == SEM_FAILED) {
      fail("sem_wait: sem_open", errno);
    } else {
      sem_unlink(name);
      start(&t, waits_on_semaphore, &w);
      settle();
      if ((rc = pthread_cancel(t))) fail("sem_wait: pthread_cancel", rc);
      if (!wait_end(&w, 3000)) fail("sem_wait: not canceled while blocked", atomic_load(&w.returned));
      sem_post(w.sem);  // the way out for a wait that nothing ended
      result = NULL;
      if ((rc = pthread_join(t, &result))) fail("sem_wait: pthread_join", rc);
      if (result != PTHREAD_CANCELED) fail("sem_wait: joined value is not PTHREAD_CANCELED", (long)result);
      if (!atomic_load(&w.cleaned)) fail("sem_wait: cleanup handler did not run", 0);
      if (atomic_load(&w.returned)) fail("sem_wait: returned to the canceled thread", w.got < 0 ? w.err : w.got);
      sem_close(w.sem);
    }
  }

  // Blocked in waitpid for a child that lives on.
  {
    struct Worker w = {0};
    w.child = fork();
    if (w.child == 0) {
      sleep(30);
      _exit(0);
    }
    if (w.child < 0) {
      fail("waitpid: fork", errno);
    } else {
      start(&t, waits_for_child, &w);
      settle();
      if ((rc = pthread_cancel(t))) fail("waitpid: pthread_cancel", rc);
      if (!wait_end(&w, 3000)) fail("waitpid: not canceled while blocked", atomic_load(&w.returned));
      kill(w.child, SIGKILL);  // the way out for a wait that nothing ended
      result = NULL;
      if ((rc = pthread_join(t, &result))) fail("waitpid: pthread_join", rc);
      if (result != PTHREAD_CANCELED) fail("waitpid: joined value is not PTHREAD_CANCELED", (long)result);
      if (!atomic_load(&w.cleaned)) fail("waitpid: cleanup handler did not run", 0);
      if (atomic_load(&w.returned)) fail("waitpid: returned to the canceled thread", w.got < 0 ? w.err : w.got);
      int status = 0;
      if (waitpid(w.child, &status, 0) != w.child) fail("waitpid: the child was not left to the main thread", errno);
    }
  }

  // A child ends while only the worker has SIGCHLD open, which is caught with SA_NOCLDWAIT,
  // and the worker is canceled in its sem_wait. The handler is told what a child's end is
  // told with: the pid that fork returned, that the child exited, and what it exited with.
  // (XNU's sem_wait ends for the signal, and the worker takes it there. ikernel's goes on, and
  // the worker takes it as the wait ends for the cancellation; by then the child is reaped and
  // no process the kernel knows. Nobody waits for the child here: that it is gone says that it
  // was reaped, which ikernel does when a thread has been handed the signal.)
  {
    struct Worker w = {0};
    struct sigaction act, was;
    sigset_t chld, old;
    char name[32];
    memset(&act, 0, sizeof act);
    memset(&was, 0, sizeof was);
    act.sa_sigaction = on_chld;
    act.sa_flags = SA_SIGINFO | SA_NOCLDWAIT;
    sigemptyset(&act.sa_mask);
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);
    snprintf(name, sizeof name, "/threadcancel.%d", (int)getpid());
    sem_unlink(name);
    w.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (w.sem == SEM_FAILED) {
      fail("child's end: sem_open", errno);
    } else {
      sem_unlink(name);
      atomic_store(&children, 0);
      atomic_store(&child_told, 0);
      atomic_store(&child_code, -1);
      atomic_store(&child_status, -1);
      pthread_sigmask(SIG_BLOCK, &chld, &old);
      if (sigaction(SIGCHLD, &act, &was)) fail("child's end: sigaction", errno);
      w.opens = SIGCHLD;
      start(&t, waits_open_to, &w);
      settle();
      w.child = fork();
      if (w.child == 0) _exit(7);
      if (w.child < 0) {
        fail("child's end: fork", errno);
      } else {
        int gone = 0;
        for (int i = 0; i < 5000 && !gone; ++i) {
          gone = kill(w.child, 0) < 0 && errno == ESRCH;
          if (!gone) usleep(1000);
        }
        if (!gone) fail("child's end: the child was not reaped", w.child);
        settle();
      }
      if ((rc = pthread_cancel(t))) fail("child's end: pthread_cancel", rc);
      if (!wait_end(&w, 3000)) fail("child's end: not canceled while blocked", atomic_load(&w.returned));
      sem_post(w.sem);  // the way out for a wait that nothing ended
      result = NULL;
      if ((rc = pthread_join(t, &result))) fail("child's end: pthread_join", rc);
      if (result != PTHREAD_CANCELED) fail("child's end: joined value is not PTHREAD_CANCELED", (long)result);
      pthread_sigmask(SIG_SETMASK, &old, NULL);
      if (w.child > 0) {
        for (int n = 0; n < 2000 && !atomic_load(&children); ++n) usleep(1000);
        if (atomic_load(&children) != 1) {
          fail("child's end: the handler did not run once", atomic_load(&children));
        } else {
          if (atomic_load(&child_told) != w.child)
            fail("child's end: the handler was told another pid than fork's", atomic_load(&child_told));
          if (atomic_load(&child_code) != CLD_EXITED)
            fail("child's end: the handler was not told that the child exited", atomic_load(&child_code));
          if (atomic_load(&child_status) != 7)
            fail("child's end: the handler was told another status than the child's", atomic_load(&child_status));
        }
      }
      if (sigaction(SIGCHLD, &was, NULL)) fail("child's end: sigaction, as it was", errno);
      sem_close(w.sem);
    }
  }

  // A worker holds a caught signal when it is canceled, and there is no handler for it any more.
  if ((rc = in_child(held_then_default, 1)))
    fail("held signal, ignored, then left to its default: what went wrong (bits)", rc);
  if ((rc = in_child(held_then_default, 0)))
    fail("held signal, left to its default: what went wrong (bits)", rc);

  // No thread at all: libpthread knows its threads, and asks the kernel nothing. Last, so
  // that a libpthread that takes offence at the pointer costs no other case.
  {
    static char nothing[8192];
    if ((rc = pthread_cancel((pthread_t)(void*)nothing)) != ESRCH) fail("pthread_cancel of no thread", rc);
  }

  if (failures) return 1;
  puts("done");
  return 0;
}
