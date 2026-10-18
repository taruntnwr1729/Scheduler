/*
 * SimpleShell.c
 *
 * Usage:  ./SimpleShell <NCPU> <TSLICE>
 *           NCPU   - number of CPU resources (jobs that run simultaneously)
 *           TSLICE - time quantum in milliseconds
 *
 * Responsibilities of the shell:
 *   1. validate the command line,
 *   2. create the shared memory (IPC) and start the SimpleScheduler daemon,
 *   3. run an interactive prompt that understands:
 *          submit ./a.out     hand a job to the scheduler
 *          exit | quit        leave the shell (also Ctrl-D and Ctrl-C)
 *      Pipes and command-line arguments for jobs are rejected,
 *   4. on exit: tell the scheduler to finish, wait until every submitted job
 *      has terminated naturally, and print the metrics table.
 *
 * All scheduling logic lives in SimpleScheduler.c.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "SimpleScheduler.h"

#define PROMPT "SimpleShell$ "

/* Set by SIGINT/SIGTERM/SIGHUP: the user wants to leave the shell. */
static volatile sig_atomic_t g_quit = 0;

static void on_quit_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

/* ------------------------------------------------------------------------ */
/* Argument parsing                                                          */
/* ------------------------------------------------------------------------ */

/* Strictly parse a decimal integer in [lo, hi]; returns 0 on success. */
static int parse_long(const char *s, long lo, long hi, long *out)
{
    char *end = NULL;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || end == s || *end != '\0' || v < lo || v > hi)
        return -1;
    *out = v;
    return 0;
}

static int install_quit_handlers(void)
{
    static const int sigs[] = { SIGINT, SIGTERM, SIGHUP };
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_quit_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;               /* no SA_RESTART: getline() must be interrupted */
    for (size_t i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
        if (sigaction(sigs[i], &sa, NULL) < 0) {
            perror("SimpleShell: sigaction");
            return -1;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Command handling                                                          */
/* ------------------------------------------------------------------------ */

/* Early sanity check so the user gets a precise error message. Paths without
 * a '/' are looked up in $PATH by execvp(), which we cannot mirror here.     */
static int check_executable(const char *path)
{
    if (strchr(path, '/') == NULL)
        return 0;

    struct stat st;
    if (stat(path, &st) < 0) {
        fprintf(stderr, "SimpleShell: %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "SimpleShell: %s: not a regular file\n", path);
        return -1;
    }
    if (access(path, X_OK) < 0) {
        fprintf(stderr, "SimpleShell: %s: %s\n", path, strerror(errno));
        return -1;
    }
    return 0;
}

/* Executes one input line. Returns 1 if the shell should exit, else 0. */
static int run_command(shared_state_t *shm, pid_t sched, char *line)
{
    if (strchr(line, '|') != NULL) {
        fprintf(stderr, "SimpleShell: pipes are not supported\n");
        return 0;
    }

    char *save = NULL;
    const char *delims = " \t\r\n";
    char *cmd = strtok_r(line, delims, &save);
    if (cmd == NULL)
        return 0;                                    /* empty line */

    if (strcmp(cmd, "exit") == 0 || strcmp(cmd, "quit") == 0)
        return 1;

    if (strcmp(cmd, "submit") == 0) {
        char *path = strtok_r(NULL, delims, &save);
        char *extra = strtok_r(NULL, delims, &save);
        if (path == NULL) {
            fprintf(stderr, "usage: submit ./a.out\n");
            return 0;
        }
        if (extra != NULL) {
            fprintf(stderr, "SimpleShell: jobs cannot take command-line "
                            "arguments\n");
            return 0;
        }
        if (check_executable(path) < 0)
            return 0;

        int job_id = 0;
        pid_t job_pid = 0;
        if (scheduler_submit(shm, sched, path, &job_id, &job_pid) == 0)
            printf("SimpleShell: job %d submitted: %s (pid %d)\n", job_id, path,
                   (int)job_pid);
        return 0;
    }

    fprintf(stderr, "SimpleShell: unknown command '%s'\n"
                    "commands: submit ./a.out | exit\n", cmd);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* Metrics report                                                            */
/* ------------------------------------------------------------------------ */

static void describe_status(const pcb_t *job, char *buf, size_t len)
{
    if (job->state != JOB_COMPLETED)
        snprintf(buf, len, "Not finished");
    else if (job->term_signal != 0)
        snprintf(buf, len, "Killed by signal %d (%s)", job->term_signal,
                 strsignal(job->term_signal));
    else if (job->exit_code < 0)
        snprintf(buf, len, "Lost (could not be tracked)");
    else if (job->exit_code == 0)
        snprintf(buf, len, "Completed");
    else
        snprintf(buf, len, "Exited with code %d", job->exit_code);
}

static void print_metrics(shared_state_t *shm)
{
    unsigned n = atomic_load_explicit(&shm->jobs_admitted, memory_order_acquire);

    printf("\n");
    if (n == 0) {
        printf("No jobs were submitted.\n");
        return;
    }

    int name_w = (int)strlen("Job Name");
    for (unsigned i = 0; i < n; i++) {
        int l = (int)strlen(shm->jobs[i].name);
        if (l > name_w)
            name_w = l;
    }

    printf("SimpleScheduler metrics (NCPU = %d, TSLICE = %lu ms, "
           "%lu quanta elapsed)\n",
           shm->ncpu, shm->tslice_ms, shm->total_slices);

    char sep[512];
    int sep_len = name_w + 3 + 8 + 3 + 25 + 3 + 20 + 3 + 21 + 3 + 28;
    if (sep_len >= (int)sizeof(sep))
        sep_len = (int)sizeof(sep) - 1;
    memset(sep, '-', (size_t)sep_len);
    sep[sep_len] = '\0';

    printf("%s\n", sep);
    printf("%-*s | %-8s | %-25s | %-20s | %-21s | %s\n", name_w, "Job Name",
           "PID", "Execution Time (x TSLICE)", "Wait Time (x TSLICE)",
           "Total Completion Time", "Status");
    printf("%s\n", sep);

    for (unsigned i = 0; i < n; i++) {
        const pcb_t *job = &shm->jobs[i];

        /* Completion time = execution + waiting; a job that ran for less than
         * one quantum still counts as one full TSLICE.                       */
        unsigned completion = job->exec_slices + job->wait_slices;
        if (completion < 1)
            completion = 1;

        char total[48];
        snprintf(total, sizeof(total), "%u (%lu ms)", completion,
                 (unsigned long)completion * shm->tslice_ms);

        char status[64];
        describe_status(job, status, sizeof(status));

        printf("%-*s | %-8d | %25u | %20u | %-21s | %s\n", name_w, job->name,
               (int)job->pid, job->exec_slices, job->wait_slices, total, status);
    }
    printf("%s\n", sep);
}

/* ------------------------------------------------------------------------ */
/* main                                                                      */
/* ------------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <NCPU> <TSLICE in ms>\n", argv[0]);
        return EXIT_FAILURE;
    }

    long ncpu, tslice;
    if (parse_long(argv[1], 1, MAX_NCPU, &ncpu) < 0) {
        fprintf(stderr, "SimpleShell: NCPU must be an integer in [1, %d]\n",
                MAX_NCPU);
        return EXIT_FAILURE;
    }
    if (parse_long(argv[2], 1, (long)MAX_TSLICE_MS, &tslice) < 0) {
        fprintf(stderr, "SimpleShell: TSLICE must be an integer number of "
                        "milliseconds in [1, %lu]\n", MAX_TSLICE_MS);
        return EXIT_FAILURE;
    }

    shared_state_t *shm = ipc_create((int)ncpu, (unsigned long)tslice);
    if (shm == NULL)
        return EXIT_FAILURE;

    if (install_quit_handlers() < 0) {
        ipc_destroy(shm);
        return EXIT_FAILURE;
    }

    pid_t sched = scheduler_start(shm);
    if (sched < 0) {
        ipc_destroy(shm);
        return EXIT_FAILURE;
    }
    printf("SimpleShell: SimpleScheduler started (pid %d, NCPU = %ld, "
           "TSLICE = %ld ms)\n", (int)sched, ncpu, tslice);

    /* ---- interactive loop ---------------------------------------------- */
    char *line = NULL;
    size_t cap = 0;
    int typed_exit = 0;                      /* left via "exit"/"quit" command */
    while (!g_quit) {
        printf(PROMPT);
        fflush(stdout);

        errno = 0;
        ssize_t n = getline(&line, &cap, stdin);
        if (n < 0) {
            if (errno == EINTR) {            /* a quit signal interrupted us */
                clearerr(stdin);
                continue;                    /* loop condition checks g_quit */
            }
            if (ferror(stdin))
                perror("SimpleShell: getline");
            break;                           /* EOF (Ctrl-D) or read error   */
        }
        if (run_command(shm, sched, line)) {
            typed_exit = 1;
            break;
        }
    }
    free(line);
    if (!typed_exit)
        putchar('\n');                       /* finish the dangling prompt line */

    /* ---- shutdown: let the scheduler drain all jobs, then report -------- */
    unsigned admitted = atomic_load_explicit(&shm->jobs_admitted,
                                             memory_order_acquire);
    unsigned finished = atomic_load_explicit(&shm->jobs_finished,
                                             memory_order_acquire);
    if (admitted > finished) {
        printf("SimpleShell: waiting for %u unfinished job(s) to complete...\n",
               admitted - finished);
        fflush(stdout);
    }

    scheduler_request_shutdown(shm, sched);

    int status = 0;
    for (;;) {
        pid_t r = waitpid(sched, &status, 0);
        if (r == sched)
            break;
        if (r < 0 && errno == EINTR)
            continue;                        /* extra Ctrl-C: keep waiting   */
        perror("SimpleShell: waitpid(scheduler)");
        break;
    }
    if ((WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status))
        fprintf(stderr, "SimpleShell: warning: the scheduler terminated "
                        "abnormally; the report may be incomplete\n");

    print_metrics(shm);
    fflush(stdout);
    ipc_destroy(shm);
    return EXIT_SUCCESS;
}
