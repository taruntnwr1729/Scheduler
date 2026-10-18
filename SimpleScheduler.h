/*
 * SimpleScheduler.h
 *
 * Public interface of the SimpleScheduler module: data structures (process
 * control block, FIFO ready queue, shared-memory layout used for IPC between
 * SimpleShell and the scheduler daemon) and function prototypes.
 *
 * PROCESS MODEL
 *   SimpleShell  --fork()-->  SimpleScheduler daemon  --fork()+execvp()--> jobs
 *
 *   The daemon is the *parent* of every job.  That is what lets it
 *   (a) confirm with waitpid(WUNTRACED) that a job really stopped,
 *   (b) learn each job's exit status, and
 *   (c) reap zombies itself, without any help from the shell.
 *
 * IPC MODEL (POSIX shared memory, shm_open + mmap)
 *   One shared_state_t lives in a POSIX shared-memory object.
 *     shell     -> scheduler : a single "submit request" slot, a shutdown flag
 *     scheduler -> shell     : the job table (PCBs), the request result, counters
 *   Every field has exactly ONE writer, so no locks are needed; the few
 *   hand-over points use C11 atomics (release/acquire) and a process-shared
 *   semaphore (the scheduler's acknowledgement of a submit request).
 *   The scheduler is woken up with SIGUSR1 (no polling).
 */
#ifndef SIMPLE_SCHEDULER_H
#define SIMPLE_SCHEDULER_H

#include <semaphore.h>
#include <stdatomic.h>
#include <sys/types.h>

/* ------------------------------------------------------------------------ */
/* Limits                                                                    */
/* ------------------------------------------------------------------------ */
#define MAX_JOBS          2048        /* jobs that can be submitted per session   */
#define MAX_NCPU          1024        /* upper bound for the NCPU argument        */
#define MAX_TSLICE_MS     3600000UL   /* upper bound for TSLICE (1 hour)          */
#define MAX_NAME_LEN      256         /* job name / path buffer size              */
#define MAX_MSG_LEN       192         /* error message returned to the shell      */
#define SPAWN_TIMEOUT_MS  3000        /* max time a new job gets to pause itself  */
#define SHM_NAME_FMT      "/SimpleScheduler.%ld"

/* ------------------------------------------------------------------------ */
/* Process control block                                                     */
/* ------------------------------------------------------------------------ */
typedef enum {
    JOB_READY = 0,      /* stopped, waiting in the ready queue          */
    JOB_RUNNING,        /* resumed (SIGCONT) for the current quantum    */
    JOB_COMPLETED       /* terminated (normally or by a signal)         */
} job_state_t;

typedef struct {
    char        name[MAX_NAME_LEN];  /* program path exactly as submitted        */
    pid_t       pid;                 /* process id of the job                    */
    job_state_t state;               /* current scheduling state                 */
    int         exit_code;           /* exit status; -1 = job could not be tracked */
    int         term_signal;         /* terminating signal, 0 if exited normally */
    unsigned    exec_slices;         /* quanta in which the job was on a CPU     */
    unsigned    wait_slices;         /* quanta spent waiting in the ready queue  */
} pcb_t;

/* ------------------------------------------------------------------------ */
/* FIFO ready queue (circular array of indices into the job table)           */
/* ------------------------------------------------------------------------ */
typedef struct {
    int items[MAX_JOBS];             /* a job is in at most one queue, so     */
    int head;                        /* MAX_JOBS slots can never overflow     */
    int count;
} job_queue_t;

void queue_init(job_queue_t *q);
int  queue_push(job_queue_t *q, int job_index);      /* 0 ok, -1 full          */
int  queue_pop(job_queue_t *q, int *job_index);      /* 0 ok, -1 empty         */
int  queue_size(const job_queue_t *q);
int  queue_at(const job_queue_t *q, int position);   /* 0 = front              */

/* ------------------------------------------------------------------------ */
/* Shared memory layout                                                      */
/* ------------------------------------------------------------------------ */
typedef struct {
    /* Configuration: written by the shell before the scheduler is started.   */
    int           ncpu;
    unsigned long tslice_ms;

    /* shell -> scheduler: one outstanding submit request at a time.
     * The shell fills req_path, sets req_pending, sends SIGUSR1 and then
     * sleeps on req_done until the scheduler has spawned (or rejected) it.   */
    atomic_int    req_pending;
    char          req_path[MAX_NAME_LEN];
    atomic_int    shutdown;          /* shell asks the scheduler to finish up */

    /* scheduler -> shell: result of the last request (valid after req_done). */
    sem_t         req_done;          /* process-shared semaphore              */
    int           req_ok;
    int           req_job_id;        /* 1-based position in the job table     */
    pid_t         req_pid;
    char          req_msg[MAX_MSG_LEN];

    /* scheduler -> shell: metric counters.                                   */
    atomic_uint   jobs_admitted;     /* entries used in jobs[]                */
    atomic_uint   jobs_finished;     /* of those, how many have terminated    */
    unsigned long total_slices;      /* quanta that elapsed in this session   */

    /* scheduler -> shell: job table, filled in submission order.             */
    pcb_t         jobs[MAX_JOBS];
} shared_state_t;

/* ------------------------------------------------------------------------ */
/* IPC set-up / tear-down (called by the shell)                              */
/* ------------------------------------------------------------------------ */
shared_state_t *ipc_create(int ncpu, unsigned long tslice_ms);
void            ipc_destroy(shared_state_t *shm);

/* ------------------------------------------------------------------------ */
/* Scheduler daemon control (called by the shell)                            */
/* ------------------------------------------------------------------------ */

/* fork() the scheduler daemon; returns its pid, or -1 on error. */
pid_t scheduler_start(shared_state_t *shm);

/* Ask the daemon to run `path` as a job.  Blocks until the daemon answers.
 * Returns 0 on success (job id / pid stored in the out-parameters) or -1 on
 * failure (a diagnostic has already been printed to stderr).                  */
int scheduler_submit(shared_state_t *shm, pid_t sched_pid, const char *path,
                     int *job_id, pid_t *job_pid);

/* Tell the daemon to terminate once every submitted job has finished. */
void scheduler_request_shutdown(shared_state_t *shm, pid_t sched_pid);

/* 1 while the daemon process is still running, else 0 (does not reap it). */
int scheduler_alive(pid_t sched_pid);

/* ------------------------------------------------------------------------ */
/* The daemon itself (runs in the forked child; returns its exit code)       */
/* ------------------------------------------------------------------------ */
int scheduler_run(shared_state_t *shm, pid_t shell_pid);

#endif /* SIMPLE_SCHEDULER_H */
