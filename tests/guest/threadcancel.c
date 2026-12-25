// SPDX-License-Identifier: GPL-3.0-or-later

// pthread_cancel ends a thread at a cancellation point: one it is blocked in (a read, a sleep,
// a condition wait) comes back at once, its cleanup handlers run, and pthread_join answers
// PTHREAD_CANCELED. A call that is no cancellation point is not interrupted, a thread that has
// disabled cancellation is left alone until it enables it again, one that reaches no
// cancellation point runs on to its own end, and one that has ended already is not harmed.
//
// libpthread keeps a thread's cancel state itself and asks the kernel for the rest:
// __pthread_markcancel interrupts the thread, __pthread_canceled tells a call that failed
// with EINTR whether that was a cancellation, and a marked thread does not begin another
// cancellation point. Those answers are asked for here directly as well.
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
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

// __ulock_wait's operation, as libpthread and libdispatch use it (XNU bsd/sys/ulock.h).
#define UL_COMPARE_AND_WAIT 1
#define ULF_WAIT_CANCEL_POINT 0x00020000
#define ULF_NO_ERRNO 0x01000000

static int failures;

static void fail(const char* what, const char* how, long got) {
  printf("FAIL %s: %s (%ld)\n", what, how, got);
  ++failures;
}

struct Worker {
  atomic_int ready, cleaned, returned, survived, in_cleanup, stop, spins;
  int from, feed;       // what it reads from, and where to write a byte for it
  int late, late_feed;  // the same for its cleanup handler
  int got, err, wrong, unlocked, late_got, late_err;
  unsigned word;
  pthread_mutex_t lock;
  pthread_cond_t cond;
  int flag;
  sem_t* sem;
  pid_t child;
  pthread_t other;
};

// A worker prints nothing: with a cancellation due, its write would be the one to end it.
static void cleaned(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->cleaned, 1);
}

// A worker that makes one call, with a cleanup handler, and says whether it came back.
#define WORKER(name, call)            \
  static void* name(void* arg) {      \
    struct Worker* w = arg;           \
    char byte = 0;                    \
    int status = 0;                   \
    sigset_t usr2;                    \
    sigemptyset(&usr2);               \
    sigaddset(&usr2, SIGUSR2);        \
    pthread_cleanup_push(cleaned, w); \
    atomic_store(&w->ready, 1);       \
    w->got = (int)(call);             \
    w->err = errno;                   \
    atomic_store(&w->returned, 1);    \
    pthread_cleanup_pop(0);           \
    (void)byte, (void)status;         \
    return w;                         \
  }
WORKER(reads, read(w->from, &byte, 1))
WORKER(sleeps, sleep(4))
WORKER(joins, pthread_join(w->other, NULL))
WORKER(waits_on_semaphore, sem_wait(w->sem))
WORKER(waits_for_child, waitpid(w->child, &status, 0))
WORKER(sigwaits, sigwait(&usr2, &status))

static void open_pipe(int* from, int* feed) {
  int ends[2];
  if (pipe(ends)) {
    printf("FAIL pipe\n");
    _exit(1);
  }
  *from = ends[0];
  *feed = ends[1];
}

static void start(pthread_t* t, void* (*run)(void*), struct Worker* w) {
  if (pthread_create(t, NULL, run, w)) {
    printf("FAIL pthread_create\n");
    _exit(1);
  }
  for (int i = 0; i < 5000 && !atomic_load(&w->ready); ++i) usleep(1000);
  if (!atomic_load(&w->ready)) fail("worker", "did not start", 0);
}

// The worker is on its way into the call it blocks in. Canceling is right at any moment (a
// mark that comes first ends the call as it begins), so this is no synchronisation: it only
// makes it likely that the call is the blocked one the case is about.
static void settle(void) { usleep(20000); }

// Until the worker has run its cleanup handler or come back from its call, for `ms` sleeps of
// a millisecond at most (longer on a loaded phone). Whether the handler ran.
static int wait_end(struct Worker* w, int ms) {
  for (int i = 0; i < ms && !atomic_load(&w->cleaned) && !atomic_load(&w->returned); ++i) usleep(1000);
  return atomic_load(&w->cleaned);
}

static void join_canceled(const char* what, pthread_t t, struct Worker* w) {
  void* result = NULL;
  const int rc = pthread_join(t, &result);
  if (rc) fail(what, "pthread_join", rc);
  if (result != PTHREAD_CANCELED) fail(what, "joined value is not PTHREAD_CANCELED", (long)result);
  if (!atomic_load(&w->cleaned)) fail(what, "cleanup handler did not run", 0);
}

// Cancels a worker that is blocked in a cancellation point. `way_out` ends a wait that the
// cancellation did not.
static void canceled_in(const char* what, void* (*run)(void*), struct Worker* w, void (*way_out)(struct Worker*)) {
  pthread_t t;
  int rc;
  start(&t, run, w);
  settle();
  if ((rc = pthread_cancel(t))) fail(what, "pthread_cancel", rc);
  if (!wait_end(w, 3000)) fail(what, "not canceled while blocked", atomic_load(&w->returned));
  way_out(w);
  join_canceled(what, t, w);
  if (atomic_load(&w->returned)) fail(what, "returned to the canceled thread", w->got < 0 ? w->err : w->got);
}

// Cancels a worker that waits for a byte where it does not take cancellation: the wait goes on
// until the byte comes, and the worker ends at the pthread_testcancel after it.
static void left_alone_in(const char* what, void* (*run)(void*), struct Worker* w) {
  pthread_t t;
  int rc;
  start(&t, run, w);
  settle();
  if ((rc = pthread_cancel(t))) fail(what, "pthread_cancel", rc);
  if (wait_end(w, 200) || atomic_load(&w->returned))
    fail(what, "the read was interrupted", atomic_load(&w->cleaned) ? -1 : w->err);
  write(w->feed, "x", 1);
  join_canceled(what, t, w);
  if (w->got != 1) fail(what, "the read did not get its byte", w->got < 0 ? w->err : w->got);
  if (w->wrong) fail(what, "pthread_setcancelstate's old states", w->wrong);
  if (atomic_load(&w->survived)) fail(what, "pthread_testcancel returned", 0);
}

// The ways out.
static void none(struct Worker* w) { (void)w; }
static void feed(struct Worker* w) { write(w->feed, "x", 1); }
static void post(struct Worker* w) { sem_post(w->sem); }
static void end_child(struct Worker* w) { kill(w->child, SIGKILL); }
static atomic_int signals_taken;
static void on_signal(int sig) {
  (void)sig;
  atomic_fetch_add(&signals_taken, 1);
}
static void send_usr2(struct Worker* w) {
  if (!atomic_load(&w->cleaned)) kill(getpid(), SIGUSR2);
}
// (While only the worker has it open, which stops at it.)
static void send_usr1(struct Worker* w) {
  sigset_t usr1, old;
  sigemptyset(&usr1);
  sigaddset(&usr1, SIGUSR1);
  atomic_store(&w->stop, 1);
  if (atomic_load(&w->cleaned)) return;
  pthread_sigmask(SIG_BLOCK, &usr1, &old);
  kill(getpid(), SIGUSR1);
  wait_end(w, 2000);
  pthread_sigmask(SIG_SETMASK, &old, NULL);
}

// Waits for a signal with every signal open, again after each one it takes.
static void* suspends(void* arg) {
  struct Worker* w = arg;
  sigset_t open;
  sigemptyset(&open);
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  while (!atomic_load(&w->stop)) sigsuspend(&open);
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
static void init_condition(struct Worker* w) {
  pthread_mutexattr_t checks;
  pthread_mutexattr_init(&checks);
  pthread_mutexattr_settype(&checks, PTHREAD_MUTEX_ERRORCHECK);
  pthread_mutex_init(&w->lock, &checks);
  pthread_cond_init(&w->cond, NULL);
  w->unlocked = -1;
}
// The way out. Not a lock that waits: a canceled thread whose handler did not run has ended
// with the mutex.
static void raise_flag(struct Worker* w) {
  for (int i = 0; i < 2000; ++i) {
    if (pthread_mutex_trylock(&w->lock) == 0) {
      w->flag = 1;
      pthread_cond_broadcast(&w->cond);
      pthread_mutex_unlock(&w->lock);
      return;
    }
    usleep(1000);
  }
}

// Reads twice, and its cleanup handler blocks in a read of its own. That one is whole: the
// cancellation that ended the worker's call is over, and interrupts nothing the thread does
// after it.
static void reads_late(void* arg) {
  struct Worker* w = arg;
  char byte;
  atomic_store(&w->in_cleanup, 1);
  w->late_got = (int)read(w->late, &byte, 1);
  w->late_err = errno;
  atomic_store(&w->cleaned, 1);
}
static void* reads_twice(void* arg) {
  struct Worker* w = arg;
  char byte;
  pthread_cleanup_push(reads_late, w);
  atomic_store(&w->ready, 1);
  read(w->from, &byte, 1);
  read(w->from, &byte, 1);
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
  atomic_store(&w->spins, 1);  // (the first wait is over)
  syscall(SYS_ulock_wait, op, &w->word, 0, 3000000);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// Two reads that are not interrupted: with cancellation disabled, and as the call that is no
// cancellation point.
static void* reads_disabled(void* arg) {
  struct Worker* w = arg;
  char byte;
  int old = -1;
  pthread_cleanup_push(cleaned, w);
  pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old);
  w->wrong = old != PTHREAD_CANCEL_ENABLE;
  atomic_store(&w->ready, 1);
  w->got = (int)read(w->from, &byte, 1);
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
  char byte;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->got = (int)syscall(SYS_read_nocancel, w->from, &byte, 1);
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

static void* quick(void* arg) {
  struct Worker* w = arg;
  atomic_store(&w->ready, 1);
  return w;
}

// 0, or the errno a system call failed with.
static int sys(int number, long arg) {
  errno = 0;
  return syscall(number, arg) == -1 ? errno : 0;
}

// The kernel's answers to a thread about itself, which libpthread knows nothing of here: a
// mark does not count while cancellation is disabled, and once it is enabled the next
// cancellation point does not begin (the byte it would read stays in the pipe) and ends the
// thread through libsystem's question. Each wrong answer is a bit of `wrong`.
static void* asks(void* arg) {
  struct Worker* w = arg;
  const long self = pthread_mach_thread_np(pthread_self());
  char byte;
  pthread_cleanup_push(cleaned, w);
  atomic_store(&w->ready, 1);
  w->wrong |= (sys(SYS___pthread_canceled, 2) != 0) << 0;
  w->wrong |= (sys(SYS___pthread_markcancel, self) != 0) << 1;
  w->wrong |= (sys(SYS___pthread_canceled, 0) != EINVAL) << 2;
  w->wrong |= (read(w->from, &byte, 1) != 1) << 3;
  w->wrong |= (sys(SYS___pthread_markcancel, self) != 0) << 4;  // a second mark is no error
  w->wrong |= (sys(SYS___pthread_canceled, 1) != 0) << 5;
  read(w->from, &byte, 1);
  atomic_store(&w->returned, 1);
  pthread_cleanup_pop(0);
  return w;
}

// The same for a thread that is ending (__disable_threadsignal is the first thing pthread_exit
// does): a mark is accepted, and neither answered nor acted on.
static void* ends(void* arg) {
  struct Worker* w = arg;
  char byte;
  atomic_store(&w->ready, 1);
  w->wrong |= (sys(SYS___disable_threadsignal, 1) != 0) << 0;
  w->wrong |= (sys(SYS___pthread_markcancel, pthread_mach_thread_np(pthread_self())) != 0) << 1;
  w->wrong |= (sys(SYS___pthread_canceled, 0) != EINVAL) << 2;
  w->wrong |= (read(w->from, &byte, 1) != 1) << 3;
  return w;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  pthread_t t;
  void* result;
  int rc;

  // The kernel, asked by a thread nobody canceled, and about ports that name no thread.
  if ((rc = sys(SYS___pthread_canceled, 0)) != EINVAL) fail("kernel", "__pthread_canceled(0), not canceled", rc);
  if ((rc = sys(SYS___pthread_markcancel, 0)) != ESRCH) fail("kernel", "__pthread_markcancel(no port)", rc);
  if ((rc = sys(SYS___pthread_markcancel, mach_task_self())) != ESRCH)
    fail("kernel", "__pthread_markcancel(the task's port)", rc);
  if ((rc = sys(SYS___pthread_canceled, 2)) != 0) fail("kernel", "__pthread_canceled(2)", rc);
  if ((rc = sys(SYS___pthread_canceled, 1)) != 0) fail("kernel", "__pthread_canceled(1)", rc);

  // Blocked in one call after another.
  {
    struct Worker w = {0};
    open_pipe(&w.from, &w.feed);
    canceled_in("read", reads, &w, feed);
  }
  {
    struct Worker w = {0};
    canceled_in("sleep", sleeps, &w, none);
  }
  {
    // The thread it waits for is still there for the main thread to wait for.
    struct Worker other = {0}, w = {0};
    open_pipe(&other.from, &other.feed);
    w.feed = other.feed;
    start(&w.other, reads, &other);
    canceled_in("join", joins, &w, feed);
    if (!atomic_load(&w.returned)) {
      result = NULL;
      if ((rc = pthread_join(w.other, &result))) fail("join", "the other thread is not left to join", rc);
      if (result != &other) fail("join", "the other thread's value", (long)result);
    }
  }
  {
    struct Worker w = {0};
    char name[32];
    snprintf(name, sizeof name, "/threadcancel.%d", (int)getpid());
    sem_unlink(name);
    w.sem = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    sem_unlink(name);
    if (w.sem == SEM_FAILED) fail("sem_wait", "sem_open", errno);
    else canceled_in("sem_wait", waits_on_semaphore, &w, post);
  }
  {
    struct Worker w = {0};
    w.child = fork();
    if (w.child == 0) {
      sleep(30);
      _exit(0);
    }
    if (w.child < 0) {
      fail("waitpid", "fork", errno);
    } else {
      canceled_in("waitpid", waits_for_child, &w, end_child);
      if (!atomic_load(&w.returned) && waitpid(w.child, &rc, 0) != w.child)
        fail("waitpid", "the child was not left to the main thread", errno);
    }
  }
  signal(SIGUSR1, on_signal);
  signal(SIGUSR2, on_signal);
  {
    struct Worker w = {0};
    canceled_in("sigsuspend", suspends, &w, send_usr1);
  }
  {
    struct Worker w = {0};
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, NULL);
    canceled_in("sigwait", sigwaits, &w, send_usr2);
  }
  {
    struct Worker w = {0};
    init_condition(&w);
    canceled_in("condition", waits, &w, raise_flag);
    if (w.unlocked) fail("condition", "the handler did not hold the mutex", w.unlocked);
    if ((rc = pthread_mutex_trylock(&w.lock))) fail("condition", "mutex left locked", rc);
  }

  // Canceled as it goes into the call, at every distance from it: a cancellation that comes
  // before the wait has begun ends it all the same. The worker in sigsuspend is woken by a
  // signal that only it has open, and goes in once more as the cancellation comes. If the
  // worker does not take the signal, it waits for the main thread: none is lost.
  {
    static const char* const what[] = {"read, entering", "condition, entering", "sigsuspend, entering"};
    static void* (*const run[])(void*) = {reads, waits, suspends};
    static void (*const way_out[])(struct Worker*) = {feed, raise_flag, send_usr1};
    sigset_t usr1;
    sigemptyset(&usr1);
    sigaddset(&usr1, SIGUSR1);
    pthread_sigmask(SIG_BLOCK, &usr1, NULL);
    for (int kind = 0; kind < 3; ++kind)
      for (int round = 0; round < 300; ++round) {
        struct Worker w = {0};
        if (kind == 0) open_pipe(&w.from, &w.feed);
        if (kind == 1) init_condition(&w);
        start(&t, run[kind], &w);
        const int taken = atomic_load(&signals_taken);
        if (kind == 2) kill(getpid(), SIGUSR1);
        for (volatile int spin = 0; spin < round * (kind == 2 ? 200 : 40); ++spin) {}
        pthread_cancel(t);
        const int ended = wait_end(&w, 3000);
        way_out[kind](&w);
        result = NULL;
        pthread_join(t, &result);
        if (kind == 0) close(w.from), close(w.feed);
        if (!ended || result != PTHREAD_CANCELED) {
          fail(what[kind], "not canceled (round)", round);
          break;
        }
        if (kind == 2) {
          pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
          pthread_sigmask(SIG_BLOCK, &usr1, NULL);
          if (atomic_load(&signals_taken) == taken) {
            fail(what[kind], "a signal was lost (round)", round);
            break;
          }
        }
      }
    pthread_sigmask(SIG_UNBLOCK, &usr1, NULL);
  }

  // The worker's first read gets its byte as the cancellation comes, at every distance from
  // it: the worker leaves the call by itself while the canceling thread is about to interrupt
  // it. What was meant for that call does not reach the read its cleanup handler blocks in
  // afterwards, which gets its byte five milliseconds later (fifty, the first time).
  for (int round = 0; round < 200; ++round) {
    struct Worker w = {0};
    open_pipe(&w.from, &w.feed);
    open_pipe(&w.late, &w.late_feed);
    start(&t, reads_twice, &w);
    usleep(300);  // (in its first read by now, as a rule)
    write(w.feed, "x", 1);
    for (volatile int spin = 0; spin < round * 200; ++spin) {}
    pthread_cancel(t);
    for (int i = 0; i < 3000 && !atomic_load(&w.in_cleanup) && !atomic_load(&w.returned); ++i) usleep(1000);
    const int canceled = atomic_load(&w.in_cleanup);
    usleep(round ? 5000 : 50000);
    const int cut = atomic_load(&w.cleaned);
    write(w.late_feed, "y", 1);
    write(w.feed, "x", 1);
    result = NULL;
    pthread_join(t, &result);
    close(w.from), close(w.feed), close(w.late), close(w.late_feed);
    if (!canceled || result != PTHREAD_CANCELED) {
      fail("leaving", "not canceled (round)", round);
      break;
    }
    if (cut || w.late_got != 1) {
      fail("leaving", "the cleanup handler's read was interrupted", w.late_err);
      break;
    }
  }

  // In a ulock wait that answers errors as negative results.
  {
    struct Worker w = {0};
    start(&t, waits_on_ulock, &w);
    settle();
    if ((rc = pthread_cancel(t))) fail("ulock", "pthread_cancel", rc);
    join_canceled("ulock", t, &w);
    if (!atomic_load(&w.spins)) fail("ulock", "ended in the wait that was interrupted", 0);
    else if (w.got != -EINTR || w.err) fail("ulock", "interrupted while it waits, not -EINTR", w.got == -1 ? w.err : w.got);
    if (atomic_load(&w.returned)) fail("ulock", "begun with a cancellation due", 0);
  }

  // Not interrupted: a read with cancellation disabled, and one that is no cancellation point.
  // That one is on a socket with a time limit. Linux takes such a wait up again after no
  // signal, whatever the signal's handler asks for, so none may come at all.
  {
    struct Worker w = {0};
    open_pipe(&w.from, &w.feed);
    left_alone_in("disabled", reads_disabled, &w);
  }
  {
    struct Worker w = {0};
    const struct timeval limit = {5, 0};
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) ||
        setsockopt(pair[0], SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit)) {
      fail("nocancel", "a socket with a time limit", errno);
    } else {
      w.from = pair[0];
      w.feed = pair[1];
      left_alone_in("nocancel", reads_nocancel, &w);
    }
  }

  // No cancellation point: the worker runs on, and ends with its own value when it chooses.
  {
    struct Worker w = {0};
    start(&t, spins, &w);
    if ((rc = pthread_cancel(t))) fail("spinning", "pthread_cancel", rc);
    int before = atomic_load(&w.spins), moved = 0;
    for (int i = 0; i < 100; ++i) {
      usleep(1000);
      const int now = atomic_load(&w.spins);
      moved += now != before;
      before = now;
    }
    if (moved < 50) fail("spinning", "the worker stopped running", moved);
    atomic_store(&w.stop, 1);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("spinning", "pthread_join", rc);
    if (!atomic_load(&w.returned) || result != &w) fail("spinning", "the worker did not reach its own end", (long)result);
  }

  // Ended, not yet joined: nothing left to cancel, and its value is kept.
  {
    struct Worker w = {0};
    start(&t, quick, &w);
    for (int i = 0; i < 5000 && pthread_kill(t, 0) != ESRCH; ++i) usleep(1000);
    if ((rc = pthread_cancel(t))) fail("ended", "pthread_cancel", rc);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ended", "pthread_join", rc);
    if (result != &w) fail("ended", "joined value is not the thread's own", (long)result);
  }

  // The kernel's answers to a thread that marks itself, and to one that is ending.
  {
    struct Worker w = {0};
    char byte = 0;
    open_pipe(&w.from, &w.feed);
    write(w.feed, "ab", 2);
    start(&t, asks, &w);
    join_canceled("asked", t, &w);
    if (w.wrong) fail("asked", "wrong answers (bits)", w.wrong);
    if (atomic_load(&w.returned)) fail("asked", "the read began with a cancellation due", 0);
    fcntl(w.from, F_SETFL, O_NONBLOCK);
    if (read(w.from, &byte, 1) != 1 || byte != 'b') fail("asked", "the byte of the read that did not begin", byte);
  }
  {
    struct Worker w = {0};
    open_pipe(&w.from, &w.feed);
    write(w.feed, "a", 1);
    start(&t, ends, &w);
    result = NULL;
    if ((rc = pthread_join(t, &result))) fail("ending", "pthread_join", rc);
    if (w.wrong) fail("ending", "wrong answers (bits)", w.wrong);
    if (result != &w) fail("ending", "joined value is not the thread's own", (long)result);
  }

  // No thread at all: libpthread knows its threads, and asks the kernel nothing. Last, so
  // that a libpthread that takes offence at the pointer costs no other case.
  {
    static char no_thread[8192];
    if ((rc = pthread_cancel((pthread_t)(void*)no_thread)) != ESRCH) fail("no thread", "pthread_cancel", rc);
  }

  if (failures) return 1;
  puts("done");
  return 0;
}
