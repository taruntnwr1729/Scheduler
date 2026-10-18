/*
 * test_job.c
 *
 * A CPU-bound, non-blocking job for demonstrating SimpleScheduler.
 *
 * It burns WORK_MS milliseconds of *CPU time* (CLOCK_PROCESS_CPUTIME_ID).
 * Because CPU time does not advance while the process is stopped, the job
 * needs roughly WORK_MS / TSLICE quanta to finish no matter how often it is
 * preempted - which makes the scheduler's behaviour easy to see:
 *
 *     ./SimpleShell 2 100
 *     SimpleShell$ submit ./test_job        (needs ~5 quanta with the default)
 *
 * Build a longer or shorter variant with:  make test_job WORK_MS=1000
 *
 * It takes no command-line arguments, uses no blocking calls (no sleep,
 * scanf, ...) and prints progress every REPORT_MS of CPU time.
 */
#include <stdio.h>
#include "dummy_main.h"
#include <time.h>
#include <unistd.h>

#ifndef WORK_MS
#define WORK_MS 500            /* total CPU time the job needs, in ms */
#endif
#ifndef REPORT_MS
#define REPORT_MS 100          /* progress line every this many ms of CPU time */
#endif

static double cpu_time_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
        return 0.0;
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    const int pid = (int)getpid();
    volatile double sink = 0.0;          /* keeps the compiler from removing the loop */
    double next_report = REPORT_MS;
    double now;

    printf("[test_job %d] started, needs %d ms of CPU time\n", pid, WORK_MS);
    fflush(stdout);

    while ((now = cpu_time_ms()) < WORK_MS) {
        for (int i = 1; i <= 20000; i++)
            sink += (double)(i % 7) * 1.0001;

        if (now >= next_report) {
            printf("[test_job %d] %4.0f ms of CPU time used\n", pid, now);
            fflush(stdout);
            next_report += REPORT_MS;
        }
    }

    printf("[test_job %d] finished (%.0f ms of CPU time)\n", pid, now);
    fflush(stdout);
    (void)sink;
    return 0;
}
