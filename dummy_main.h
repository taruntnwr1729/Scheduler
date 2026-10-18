/*
 * dummy_main.h
 *
 * Include this header right after <stdio.h> in any program that is going to
 * be submitted to SimpleShell:
 *
 *     #include <stdio.h>
 *     #include "dummy_main.h"
 *
 * WHY IS THIS HEADER NEEDED?
 *   SimpleScheduler must be the one that decides when a job first gets the
 *   CPU.  A freshly exec()'ed program would otherwise start running its own
 *   main() immediately, bypassing the ready queue.  This header silently
 *   renames the user's main() to dummy_main() (see the #define at the bottom)
 *   and supplies a *real* main() that first stops the process with SIGSTOP.
 *   The process stays frozen until SimpleScheduler sends it SIGCONT, and only
 *   then does it fall through into the user's code (dummy_main).
 *
 *   SIGSTOP/SIGCONT were chosen because they:
 *     - cannot be caught, blocked or ignored by the job, so the scheduler is
 *       always in control;
 *     - are delivered by the kernel, so a stopped job consumes no CPU and the
 *       scheduler never has to poll or busy-wait;
 *     - let the parent observe the stop with waitpid(WUNTRACED), which gives
 *       the scheduler a race-free confirmation that the job is really paused.
 */
#ifndef DUMMY_MAIN_H
#define DUMMY_MAIN_H

#include <signal.h>

int dummy_main(int argc, char **argv);

int main(int argc, char **argv) {
    /* Pause immediately; SimpleScheduler resumes us with SIGCONT. */
    raise(SIGSTOP);
    int ret = dummy_main(argc, argv);
    return ret;
}

#define main dummy_main

#endif /* DUMMY_MAIN_H */
