/*
 * SimpleScheduler.c
 *
 * Round-robin process scheduler daemon + the IPC glue shared with SimpleShell.
 *
 * HOW THE DAEMON WORKS
 *   The daemon spends its whole life asleep in sigsuspend().  It is woken by
 *   exactly three events, each of which is a signal (no polling, no
 *   busy-waiting):
 *
 *     SIGUSR1  the shell has something for us (a submit request or shutdown)
 *     SIGALRM  the time quantum (TSLICE) has expired
 *     SIGTERM  the shell died unexpectedly: kill all jobs and quit
 *
 *   Signal handlers only set a flag.  All real work is done in the main loop
 *   with those signals blocked, so no data structure is ever touched from a
 *   handler and no wake-up can be lost (sigsuspend atomically unblocks).
 *
 *   One scheduling round ("slice"):
 *     start_slice():  pop up to NCPU jobs from the FRONT of the ready queue,
 *                     send each SIGCONT, arm a one-shot TSLICE timer.
 *     end_slice():    on SIGALRM send SIGSTOP to every running job and wait
 *                     (waitpid/WUNTRACED) until it has really stopped or
 *                     exited.  Survivors go to the REAR of the queue.
 *                     Immediately start the next slice.
 *
 *   The TSLICE quantum applies to all running jobs simultaneously, and jobs
 *   that arrive during a quantum wait in an "arrivals" list that is merged
 *   into the ready queue at the next quantum boundary (so they first run in
 *   the following TSLICE, as the specification requires).
 *
 * METRICS (all in units of TSLICE)
 *   exec_slices : number of quanta in which the job was resumed.  A job that
 *                 needs less than one quantum therefore still counts as 1.
 *   wait_slices : number of complete quanta the job sat in the ready queue.
 *                 Counting starts with the first full quantum after arrival.
 *   completion  : exec_slices + wait_slices (reported by the shell).
 *
 * Set the environment variable SCHED_TRACE=1 to get a scheduling trace on
 * stderr (handy for demonstrations and debugging).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif

#include "SimpleScheduler.h"

/* ======================================================================== */
/* Tracing                                                                   */
/* ======================================================================== */
static int g_trace = 0;

#define TRACE(fmt, ...)                                                      \
    do {                                                                     \
        if (g_trace)                                                         \
            fprintf(stderr, "[scheduler] " fmt "\n", ##__VA_ARGS__);         \
    } while (0)

/* ======================================================================== */
/* FIFO ready queue                                                          */
/* ======================================================================== */
void queue_init(job_queue_t *q)
{
    q->head = 0;
    q->count = 0;
}

int queue_push(job_queue_t *q, int job_index)
{
    if (q->count >= MAX_JOBS)
        return -1;
    q->items[(q->head + q->count) % MAX_JOBS] = job_index;
    q->count++;
    return 0;
}

int queue_pop(job_queue_t *q, int *job_index)
{
    if (q->count == 0)
        return -1;
    *job_index = q->items[q->head];
    q->head = (q->head + 1) % MAX_JOBS;
    q->count--;
    return 0;
}

int queue_size(const job_queue_t *q)
{
    return q->count;
}

int queue_at(const job_queue_t *q, int position)
{
    return q->items[(q->head + position) % MAX_JOBS];
}

/* ======================================================================== */
/* IPC: shared memory creation / destruction (shell side)                    */
/* ======================================================================== */
shared_state_t *ipc_create(int ncpu, unsigned long tslice_ms)
{
    char name[64];
    snprintf(name, sizeof(name), SHM_NAME_FMT, (long)getpid());

    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) {
        perror("SimpleShell: shm_open");
        return NULL;
    }
    if (ftruncate(fd, (off_t)sizeof(shared_state_t)) < 0) {
        perror("SimpleShell: ftruncate");
        close(fd);
        shm_unlink(name);
        return NULL;
    }
    void *p = mmap(NULL, sizeof(shared_state_t), PROT_READ | PROT_WRITE,
                   MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        perror("SimpleShell: mmap");
        close(fd);
        shm_unlink(name);
        return NULL;
    }
    close(fd);

    /* The scheduler is a child of the shell and inherits this mapping, so the
     * name is no longer needed.  Unlinking it right away guarantees that the
     * shared-memory object can never be leaked, even if the shell crashes.   */
    if (shm_unlink(name) < 0)
        perror("SimpleShell: shm_unlink");

    shared_state_t *shm = (shared_state_t *)p;
    memset(shm, 0, sizeof(*shm));
    shm->ncpu = ncpu;
    shm->tslice_ms = tslice_ms;
    atomic_init(&shm->req_pending, 0);
    atomic_init(&shm->shutdown, 0);
    atomic_init(&shm->jobs_admitted, 0);
    atomic_init(&shm->jobs_finished, 0);

    if (sem_init(&shm->req_done, /*pshared=*/1, 0) < 0) {
        perror("SimpleShell: sem_init");
        munmap(shm, sizeof(*shm));
        return NULL;
    }
    return shm;
}

void ipc_destroy(shared_state_t *shm)
{
    if (shm == NULL)
        return;
    sem_destroy(&shm->req_done);
    if (munmap(shm, sizeof(*shm)) < 0)
        perror("SimpleShell: munmap");
}

/* ======================================================================== */
/* Shell-side helpers: start / talk to / stop the daemon                     */
/* ======================================================================== */
pid_t scheduler_start(shared_state_t *shm)
{
    /* Block the signals the daemon uses BEFORE forking.  The child inherits
     * the blocked mask, so a SIGUSR1 sent by the shell immediately after
     * fork() stays pending until the child has installed its handler,
     * instead of killing it (default action of SIGUSR1 is "terminate").      */
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigaddset(&block, SIGALRM);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &block, &old) < 0) {
        perror("SimpleShell: sigprocmask");
        return -1;
    }

    fflush(NULL);                       /* do not duplicate buffered output */
    pid_t shell_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) {
        perror("SimpleShell: fork (scheduler)");
        sigprocmask(SIG_SETMASK, &old, NULL);
        return -1;
    }
    if (pid == 0) {
        int rc = scheduler_run(shm, shell_pid);
        fflush(NULL);
        _exit(rc);                      /* never run the shell's atexit code */
    }

    if (sigprocmask(SIG_SETMASK, &old, NULL) < 0)
        perror("SimpleShell: sigprocmask");
    return pid;
}

int scheduler_alive(pid_t sched_pid)
{
    siginfo_t info;
    memset(&info, 0, sizeof(info));
    /* WNOWAIT: only peek, leave the child waitable for the final waitpid().  */
    if (waitid(P_PID, (id_t)sched_pid, &info,
               WEXITED | WNOHANG | WNOWAIT) < 0)
        return 0;
    return info.si_pid == 0;
}

int scheduler_submit(shared_state_t *shm, pid_t sched_pid, const char *path,
                     int *job_id, pid_t *job_pid)
{
    if (strlen(path) >= MAX_NAME_LEN) {
        fprintf(stderr, "SimpleShell: path is too long (max %d characters)\n",
                MAX_NAME_LEN - 1);
        return -1;
    }
    strcpy(shm->req_path, path);
    atomic_store_explicit(&shm->req_pending, 1, memory_order_release);

    if (kill(sched_pid, SIGUSR1) < 0) {
        perror("SimpleShell: kill(SIGUSR1)");
        atomic_store_explicit(&shm->req_pending, 0, memory_order_relaxed);
        return -1;
    }

    /* Sleep until the daemon acknowledges.  A 1 s timeout lets us notice a
     * dead daemon instead of hanging forever.                                */
    for (;;) {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) < 0) {
            perror("SimpleShell: clock_gettime");
            return -1;
        }
        ts.tv_sec += 1;
        if (sem_timedwait(&shm->req_done, &ts) == 0)
            break;
        if (errno == EINTR)
            continue;
        if (errno != ETIMEDOUT) {
            perror("SimpleShell: sem_timedwait");
            return -1;
        }
        if (!scheduler_alive(sched_pid)) {
            fprintf(stderr, "SimpleShell: the scheduler is no longer running\n");
            return -1;
        }
    }

    if (!shm->req_ok) {
        fprintf(stderr, "SimpleShell: submit failed: %s\n", shm->req_msg);
        return -1;
    }
    *job_id = shm->req_job_id;
    *job_pid = shm->req_pid;
    return 0;
}

void scheduler_request_shutdown(shared_state_t *shm, pid_t sched_pid)
{
    atomic_store_explicit(&shm->shutdown, 1, memory_order_release);
    if (kill(sched_pid, SIGUSR1) < 0 && errno != ESRCH)
        perror("SimpleShell: kill(SIGUSR1)");
}

/* ======================================================================== */
/* Scheduler daemon                                                          */
/* ======================================================================== */

/* Flags set by the signal handlers; consumed by the main loop. */
static volatile sig_atomic_t g_tick_flag = 0;   /* SIGALRM: quantum expired   */
static volatile sig_atomic_t g_wake_flag = 0;   /* SIGUSR1: shell wants us    */
static volatile sig_atomic_t g_term_flag = 0;   /* SIGTERM: abort             */

static void on_sigalrm(int sig) { (void)sig; g_tick_flag = 1; }
static void on_sigusr1(int sig) { (void)sig; g_wake_flag = 1; }
static void on_sigterm(int sig) { (void)sig; g_term_flag = 1; }

/* Private state of the daemon (the shell never sees it). */
typedef struct {
    shared_state_t *shm;
    pid_t           self_pid;
    pid_t           shell_pid;
    job_queue_t     ready;                 /* FIFO ready queue               */
    job_queue_t     arrivals;              /* jobs that arrived mid-quantum  */
    int             running[MAX_NCPU];     /* jobs resumed for this quantum  */
    int             nrunning;              /* 0 => no quantum in progress    */
    int             shutting_down;         /* shell asked us to finish up    */
} scheduler_t;

static scheduler_t g_sched;                /* large: keep it off the stack   */

/* ---- small helpers ------------------------------------------------------ */

static int install_handler(int sig, void (*fn)(int))
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = fn;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(sig, &sa, NULL) < 0) {
        perror("SimpleScheduler: sigaction");
        return -1;
    }
    return 0;
}

static void set_msg(shared_state_t *shm, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(shm->req_msg, sizeof(shm->req_msg), fmt, ap);
    va_end(ap);
}

/* Arm the one-shot quantum timer.  TSLICE is given in milliseconds and is
 * split into whole seconds + microseconds, as struct timeval requires
 * tv_usec to stay below 1,000,000.                                           */
static int arm_timer(unsigned long ms)
{
    struct itimerval it;
    it.it_interval.tv_sec = 0;                    /* one-shot: re-armed by us */
    it.it_interval.tv_usec = 0;
    it.it_value.tv_sec = (time_t)(ms / 1000UL);
    it.it_value.tv_usec = (suseconds_t)((ms % 1000UL) * 1000UL);
    if (setitimer(ITIMER_REAL, &it, NULL) < 0) {
        perror("SimpleScheduler: setitimer");
        return -1;
    }
    return 0;
}

static void disarm_timer(void)
{
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    if (setitimer(ITIMER_REAL, &it, NULL) < 0)
        perror("SimpleScheduler: setitimer(disarm)");
}

static void finish_job(scheduler_t *s, int idx, int wait_status, int lost)
{
    pcb_t *job = &s->shm->jobs[idx];
    job->state = JOB_COMPLETED;
    if (lost) {
        job->exit_code = -1;
        job->term_signal = 0;
    } else if (WIFEXITED(wait_status)) {
        job->exit_code = WEXITSTATUS(wait_status);
        job->term_signal = 0;
    } else {
        job->exit_code = 0;
        job->term_signal = WTERMSIG(wait_status);
    }
    atomic_fetch_add_explicit(&s->shm->jobs_finished, 1, memory_order_release);
    TRACE("job %d (pid %d, %s) completed: exec=%u wait=%u", idx + 1,
          (int)job->pid, job->name, job->exec_slices, job->wait_slices);
}

/* ---- starting a job ----------------------------------------------------- */

/* Runs in the forked child, between fork() and exec(). */
static void child_exec(const char *path, pid_t parent_pid)
{
    /* The scheduler runs with signals blocked; the mask survives exec, so
     * restore a clean one.  (Handlers are reset to default by exec itself,
     * and interval timers are not inherited across fork.)                    */
    sigset_t none;
    sigemptyset(&none);
    if (sigprocmask(SIG_SETMASK, &none, NULL) < 0)
        perror("SimpleScheduler: sigprocmask (child)");

#ifdef __linux__
    /* If the scheduler ever dies, take the (stopped) job down with it
     * instead of leaving an orphan frozen forever.                           */
    if (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0)
        perror("SimpleScheduler: prctl(PR_SET_PDEATHSIG)");
    if (getppid() != parent_pid)
        _exit(1);
#else
    (void)parent_pid;
#endif

    /* Jobs are not allowed to block on input; make sure they can never steal
     * the shell's keyboard input either.                                     */
    int fd = open("/dev/null", O_RDONLY);
    if (fd >= 0) {
        if (dup2(fd, STDIN_FILENO) < 0)
            perror("SimpleScheduler: dup2");
        if (fd != STDIN_FILENO)
            close(fd);
    }

    char *argv[2] = { (char *)path, NULL };      /* jobs take no arguments    */
    execvp(path, argv);
    fprintf(stderr, "SimpleScheduler: cannot execute '%s': %s\n", path,
            strerror(errno));
    _exit(127);
}

/* Wait (without polling) until `pid` has stopped or exited.
 * Returns 1 = stopped, 0 = terminated (status filled in), -1 = timeout/error.
 *
 * SIGCHLD is blocked in the daemon, so it is simply held pending and
 * sigtimedwait() sleeps until it arrives or the timeout expires.             */
static int wait_for_stop(pid_t pid, unsigned timeout_ms, int *status)
{
    sigset_t chld;
    sigemptyset(&chld);
    sigaddset(&chld, SIGCHLD);

    struct timespec deadline;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) < 0) {
        perror("SimpleScheduler: clock_gettime");
        return -1;
    }
    deadline.tv_sec += timeout_ms / 1000;
    deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec++;
        deadline.tv_nsec -= 1000000000L;
    }

    for (;;) {
        pid_t r = waitpid(pid, status, WUNTRACED | WNOHANG);
        if (r == pid)
            return WIFSTOPPED(*status) ? 1 : 0;
        if (r < 0 && errno != EINTR) {
            perror("SimpleScheduler: waitpid");
            return -1;
        }

        struct timespec now, remain;
        clock_gettime(CLOCK_MONOTONIC, &now);
        remain.tv_sec = deadline.tv_sec - now.tv_sec;
        remain.tv_nsec = deadline.tv_nsec - now.tv_nsec;
        if (remain.tv_nsec < 0) {
            remain.tv_sec--;
            remain.tv_nsec += 1000000000L;
        }
        if (remain.tv_sec < 0)
            return -1;                           /* deadline passed           */
        sigtimedwait(&chld, NULL, &remain);      /* EAGAIN/EINTR: just loop   */
    }
}

/* fork() + execvp() a job and make sure it is frozen (by dummy_main.h's
 * raise(SIGSTOP)) before it is ever handed to the ready queue.               */
static int spawn_stopped_job(scheduler_t *s, const char *path, pid_t *out_pid)
{
    shared_state_t *shm = s->shm;

    pid_t pid = fork();
    if (pid < 0) {
        perror("SimpleScheduler: fork");
        set_msg(shm, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid == 0)
        child_exec(path, s->self_pid);           /* never returns             */

    int status = 0;
    int r = wait_for_stop(pid, SPAWN_TIMEOUT_MS, &status);
    if (r == 1) {
        *out_pid = pid;
        return 0;
    }
    if (r == 0) {
        if (WIFEXITED(status))
            set_msg(shm, "'%s' exited (status %d) before pausing itself; was "
                         "it built with dummy_main.h?", path, WEXITSTATUS(status));
        else
            set_msg(shm, "'%s' was killed by signal %d before pausing itself",
                    path, WTERMSIG(status));
        return -1;
    }

    /* Timeout or error: the program never paused (no dummy_main.h?). */
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
        ;
    set_msg(shm, "'%s' did not pause within %d ms; was it built with "
                 "dummy_main.h?", path, SPAWN_TIMEOUT_MS);
    return -1;
}

/* ---- scheduling core ---------------------------------------------------- */

/* Pop up to NCPU jobs from the front of the ready queue, resume them with
 * SIGCONT and arm the quantum timer.                                         */
static void start_slice(scheduler_t *s)
{
    shared_state_t *shm = s->shm;
    s->nrunning = 0;

    while (s->nrunning < shm->ncpu) {
        int idx;
        if (queue_pop(&s->ready, &idx) < 0)
            break;
        pcb_t *job = &shm->jobs[idx];
        if (job->state == JOB_COMPLETED)         /* defensive; cannot happen  */
            continue;
        if (kill(job->pid, SIGCONT) < 0) {
            perror("SimpleScheduler: kill(SIGCONT)");
            finish_job(s, idx, 0, /*lost=*/1);
            continue;
        }
        job->state = JOB_RUNNING;
        s->running[s->nrunning++] = idx;
    }

    if (s->nrunning == 0)
        return;                                  /* nothing to run: go idle   */

    shm->total_slices++;
    TRACE("slice %lu: resumed %d job(s), %d still queued",
          shm->total_slices, s->nrunning, queue_size(&s->ready));
    for (int i = 0; i < s->nrunning; i++)
        TRACE("   running job %d pid %d", s->running[i] + 1,
              (int)shm->jobs[s->running[i]].pid);

    if (arm_timer(shm->tslice_ms) < 0)
        g_term_flag = 1;                         /* cannot schedule: abort    */
}

typedef enum { STOP_STOPPED, STOP_EXITED, STOP_LOST } stop_result_t;

/* SIGSTOP a running job and wait until the kernel confirms what happened. */
static stop_result_t stop_job(pid_t pid, int *status)
{
    /* Sending SIGSTOP to a job that already exited but is not yet reaped
     * (zombie) succeeds and is harmless; waitpid() then reports the exit.    */
    if (kill(pid, SIGSTOP) < 0) {
        perror("SimpleScheduler: kill(SIGSTOP)");
        return STOP_LOST;
    }
    for (;;) {
        pid_t r = waitpid(pid, status, WUNTRACED);
        if (r == pid)
            break;
        if (r < 0 && errno == EINTR)
            continue;
        perror("SimpleScheduler: waitpid");
        return STOP_LOST;
    }
    return WIFSTOPPED(*status) ? STOP_STOPPED : STOP_EXITED;
}

/* The quantum has expired: preempt, account, rotate the queue, start over. */
static void end_slice(scheduler_t *s)
{
    shared_state_t *shm = s->shm;
    int survivors[MAX_NCPU];
    int nsurv = 0;

    if (s->nrunning == 0)
        return;                                  /* spurious tick             */

    /* 1. Stop every running job; zombies are reaped right here (waitpid). */
    for (int i = 0; i < s->nrunning; i++) {
        int idx = s->running[i];
        pcb_t *job = &shm->jobs[idx];
        int status = 0;
        stop_result_t r = stop_job(job->pid, &status);

        job->exec_slices++;                      /* it held a CPU this slice  */
        if (r == STOP_STOPPED) {
            job->state = JOB_READY;
            survivors[nsurv++] = idx;
        } else {
            finish_job(s, idx, status, r == STOP_LOST);
        }
    }
    s->nrunning = 0;

    /* 2. Everybody that sat in the ready queue for the whole slice waited. */
    for (int i = 0; i < queue_size(&s->ready); i++)
        shm->jobs[queue_at(&s->ready, i)].wait_slices++;

    /* 3. Re-queue in chronological order: jobs that arrived during the slice
     *    joined the queue first, the preempted jobs follow at the rear.      */
    int idx;
    while (queue_pop(&s->arrivals, &idx) == 0)
        queue_push(&s->ready, idx);
    for (int i = 0; i < nsurv; i++)
        queue_push(&s->ready, survivors[i]);

    /* 4. Next quantum (or go idle if the queue is empty). */
    start_slice(s);
}

/* ---- requests from the shell ------------------------------------------- */

static void process_submit(scheduler_t *s)
{
    shared_state_t *shm = s->shm;
    char path[MAX_NAME_LEN];

    shm->req_ok = 0;
    shm->req_msg[0] = '\0';

    unsigned n = atomic_load_explicit(&shm->jobs_admitted, memory_order_relaxed);
    if (n >= MAX_JOBS) {
        set_msg(shm, "job table is full (%d jobs)", MAX_JOBS);
        return;
    }

    memcpy(path, shm->req_path, sizeof(path));
    path[sizeof(path) - 1] = '\0';

    pid_t pid;
    if (spawn_stopped_job(s, path, &pid) < 0)
        return;                                  /* req_msg already set       */

    pcb_t *job = &shm->jobs[n];
    memset(job, 0, sizeof(*job));
    memcpy(job->name, path, sizeof(job->name));
    job->pid = pid;
    job->state = JOB_READY;
    atomic_store_explicit(&shm->jobs_admitted, n + 1, memory_order_release);

    shm->req_ok = 1;
    shm->req_job_id = (int)n + 1;
    shm->req_pid = pid;
    TRACE("admitted job %u: %s (pid %d)", n + 1, path, (int)pid);

    if (s->nrunning > 0) {
        /* A quantum is in progress: schedule from the next TSLICE onwards. */
        queue_push(&s->arrivals, (int)n);
    } else {
        /* System was idle: no quantum boundary to wait for, start now.       */
        queue_push(&s->ready, (int)n);
        start_slice(s);
    }
}

static void handle_wake(scheduler_t *s)
{
    shared_state_t *shm = s->shm;

    if (atomic_load_explicit(&shm->shutdown, memory_order_acquire))
        s->shutting_down = 1;

    if (atomic_load_explicit(&shm->req_pending, memory_order_acquire)) {
        process_submit(s);
        atomic_store_explicit(&shm->req_pending, 0, memory_order_release);
        if (sem_post(&shm->req_done) < 0)
            perror("SimpleScheduler: sem_post");
    }
}

/* Emergency exit: kill and reap every job that is still alive. */
static void terminate_all(scheduler_t *s)
{
    shared_state_t *shm = s->shm;
    unsigned n = atomic_load_explicit(&shm->jobs_admitted, memory_order_acquire);

    for (unsigned i = 0; i < n; i++) {
        pcb_t *job = &shm->jobs[i];
        if (job->state == JOB_COMPLETED)
            continue;
        kill(job->pid, SIGKILL);
        while (waitpid(job->pid, NULL, 0) < 0 && errno == EINTR)
            ;
        job->state = JOB_COMPLETED;
        job->term_signal = SIGKILL;
        atomic_fetch_add_explicit(&shm->jobs_finished, 1, memory_order_release);
    }
}

static int all_idle(const scheduler_t *s)
{
    return s->nrunning == 0 && queue_size(&s->ready) == 0 &&
           queue_size(&s->arrivals) == 0;
}

/* ---- main loop ---------------------------------------------------------- */

int scheduler_run(shared_state_t *shm, pid_t shell_pid)
{
    scheduler_t *s = &g_sched;
    memset(s, 0, sizeof(*s));
    s->shm = shm;
    s->self_pid = getpid();
    s->shell_pid = shell_pid;
    queue_init(&s->ready);
    queue_init(&s->arrivals);

    const char *env = getenv("SCHED_TRACE");
    g_trace = (env != NULL && env[0] != '\0' && env[0] != '0');

    /* Detach from the shell's session/process group.  Terminal-generated
     * signals (Ctrl-C!) then reach only the shell, so the scheduler and the
     * jobs keep running until they finish naturally.                         */
    if (setsid() < 0)
        perror("SimpleScheduler: setsid");

    /* Signals the daemon reacts to stay blocked at all times except inside
     * sigsuspend(); SIGCHLD stays blocked even there (see wait_for_stop).    */
    sigset_t blocked, suspend_mask;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGALRM);
    sigaddset(&blocked, SIGUSR1);
    sigaddset(&blocked, SIGTERM);
    sigaddset(&blocked, SIGCHLD);
    sigemptyset(&suspend_mask);
    sigaddset(&suspend_mask, SIGCHLD);
    if (sigprocmask(SIG_SETMASK, &blocked, NULL) < 0) {
        perror("SimpleScheduler: sigprocmask");
        return 1;
    }

    if (install_handler(SIGALRM, on_sigalrm) < 0 ||
        install_handler(SIGUSR1, on_sigusr1) < 0 ||
        install_handler(SIGTERM, on_sigterm) < 0 ||
        install_handler(SIGINT, SIG_DFL) < 0 ||   /* drop the shell's handlers */
        install_handler(SIGHUP, SIG_DFL) < 0)
        return 1;

#ifdef __linux__
    /* If the shell is killed, the kernel sends us SIGTERM so we clean up. */
    if (prctl(PR_SET_PDEATHSIG, SIGTERM) < 0)
        perror("SimpleScheduler: prctl(PR_SET_PDEATHSIG)");
    if (getppid() != shell_pid)
        return 1;                                /* shell already gone        */
#endif

    TRACE("daemon started: pid %d, NCPU=%d, TSLICE=%lu ms", (int)s->self_pid,
          shm->ncpu, shm->tslice_ms);

    for (;;) {
        if (g_term_flag) {
            TRACE("terminating: killing remaining jobs");
            disarm_timer();
            terminate_all(s);
            return 1;
        }
        if (g_wake_flag) {
            g_wake_flag = 0;
            handle_wake(s);
        }
        if (g_tick_flag) {
            g_tick_flag = 0;
            end_slice(s);
        }
        if (s->shutting_down && all_idle(s))
            break;

        /* Sleep (zero CPU) until the next signal.  Atomically unblocks the
         * wake-up signals, so there is no lost-wake-up window.               */
        sigsuspend(&suspend_mask);
    }

    disarm_timer();
    TRACE("all jobs finished after %lu slices; daemon exiting",
          shm->total_slices);
    return 0;
}
