# SimpleScheduler — Course Project Submission

**Course:** Operating Systems / Systems Programming  
**Student Names:** Tarun Tanwar and Parth Sugandh  
**Student IDs:** 2025514 and 2025367  
**Date:** October 19, 2026

---

## 1. Project Overview

SimpleScheduler is a C program that schedules jobs using **round-robin scheduling**. It lets users submit jobs and controls how many can run at a time using `NCPU` and how long each time slice lasts using `TSLICE`.

## 2. Project Files

```text
.
├── SimpleShell.c       # Shell commands and user interaction
├── SimpleScheduler.c   # Scheduling logic
├── SimpleScheduler.h   # Shared definitions
├── dummy_main.h        # Supports scheduled job startup
├── test_job.c          # Test program
└── Makefile             # Build instructions
```

## 3. Compilation Instructions

Build the project:

```bash
make
```

Remove generated files:

```bash
make clean
```

## 4. Running the Scheduler

Run the program with the number of jobs to run at once and the time slice in milliseconds:

```bash
./SimpleShell 2 100
```

Here, `2` is `NCPU` and `100` is `TSLICE` in milliseconds.

Submit a job in the shell:

```text
SimpleShell$ submit ./test_job
```

You can submit more than one job. Type `exit` or `quit` to leave the shell and display the final metrics.

## 5. Sample Output

Example run with `NCPU = 2` and `TSLICE = 100 ms`:

```text
SimpleShell: SimpleScheduler started (pid 3263, NCPU = 2, TSLICE = 100 ms)
SimpleShell$ submit ./test_job
SimpleScheduler: job 1 submitted: ./test_job (pid 3267)
SimpleShell$ submit ./test_job
SimpleScheduler: job 2 submitted: ./test_job (pid 3268)
[test_job 3267] started, needs 500 ms of CPU time
[test_job 3267] 100 ms of CPU time used
[test_job 3268] started, needs 500 ms of CPU time
[test_job 3267] 200 ms of CPU time used
[test_job 3268] 100 ms of CPU time used
...
[test_job 3267] finished (500 ms of CPU time)
[test_job 3268] finished (500 ms of CPU time)

SimpleScheduler metrics (NCPU = 2, TSLICE = 100 ms, 6 quanta elapsed)
Job Name   | PID  | Execution Time (x TSLICE) | Wait Time (x TSLICE) | Total Completion Time | Status
./test_job | 3267 | 5                         | 0                    | 5 (500 ms)            | Completed
./test_job | 3268 | 5                         | 0                    | 5 (500 ms)            | Completed
```

*Note: PIDs and timing may vary between runs.*

## 6. Metrics

When the shell exits, it displays each job's:

- **PID:** Process ID.
- **Execution Time:** Number of time slices used.
- **Wait Time:** Time spent waiting in the ready queue, measured in time slices.
- **Total Completion Time:** Total time reported by the scheduler.
- **Status:** Whether the job completed or ended another way.
