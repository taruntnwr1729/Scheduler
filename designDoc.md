# SimpleScheduler — Design Document

> **Course:** CSE 231 (Operating Systems)
> **Assignment:** 3 — SimpleScheduler (Section A)
> **Repository:** `https://github.com/taruntnwr1729/Scheduler`

---

## Group Information

| Member Name | Roll Number | Primary Contributions |
| --- | --- | --- |
| `Tarun Tanwar` | `2025514` | `simple_shell.c`, `submit` parser, final stats report, Ctrl-C signal handler |
| `Parth Sugandh` | `2025367` | `scheduler.c`, ready queue implementation, signal protocol, test suite |

---

## 1. Project Structure

```text
.
├── simple_shell.c    # Interactive shell prompt, submission handling & statistics report
├── scheduler.c       # Scheduler daemon core logic & queue management
├── scheduler.h       # Scheduler header and data structure definitions
├── dummy_main.h      # Interception header for user program entry points
├── Makefile          # Build system (targets: 'all', 'test', 'clean')
└── tests/            # Test programs (burn.c, spin.c) and automated verification script

```

| File | Description |
| --- | --- |
| `simple_shell.c` | Launches the daemon, accepts user commands, forwards job paths via IPC pipe, and prints execution stats upon exit. |
| `scheduler.c / .h` | Central Round-Robin scheduler process. Handles process control (`SIGCONT`/`SIGSTOP`), ready queues, and timing. |
| `dummy_main.h` | Header file included by submitted jobs to pause process execution immediately upon `exec()`. |
| `Makefile` | Builds `simple_shell` binary (`make`) and executes test cases (`make test`). |

---

## 2. System Architecture

```
                                    +-----------------------+
                                    |     SimpleShell       |
                                    |   (Parent Process)    |
                                    +-----------+-----------+
                                                |
                                    (submit pipe) | (result pipe)
                                                v
+------------------+  SIGCONT/SIGSTOP   +-------+-------+
|  Job 1 ... Job N | <----------------- |    Scheduler  |
|  (User Processes)| -----------------> |    Daemon     |
+------------------+     waitpid()      +---------------+

```

* **SimpleShell (Parent):** Manages user commands and passes verified job executable paths to the daemon via the `submit pipe`.
* **Scheduler Daemon (Child of Shell):** Serves as the direct parent process of all user jobs. Being the direct parent allows the daemon to use `waitpid()` to track state changes (`WUNTRACED`) without CPU-intensive polling.
* **Jobs (Children of Daemon):** Executable child processes scheduled and context-switched by the daemon.

---

## 3. Job Launch Protocol (`dummy_main.h`)

To guarantee that submitted processes do not begin execution before being scheduled:

1. **Macro Interception:** `dummy_main.h` redefines `main` via `#define main dummy_main`.
2. **Early Pause:** The wrapper injects a real `main()` that executes `raise(SIGSTOP)` before invoking `dummy_main()`.
3. **Safe Admission:** When the daemon forks and execs a job, it calls `waitpid(pid, WUNTRACED)` to confirm the job has stopped itself. Only then is the job added to the ready queue, preventing race conditions where `SIGCONT` arrives before a child process is ready.

---

## 4. Scheduling Loop (Round-Robin)

The daemon operates in fixed time quanta (`TSLICE_ms`) using the following sequence:

1. **Job Selection:** Dequeue up to `NCPU` jobs from the front of the ready queue.
2. **Resume:** Issue `SIGCONT` to the selected processes.
3. **Execution Window:** Sleep for `TSLICE` milliseconds using `clock_nanosleep()` (0% CPU utilization during job execution).
4. **Preemption & Harvest:** Issue `SIGSTOP` to running jobs, then inspect each via `waitpid()`:
* **Stopped:** Job was preempted; append to the back of the ready queue.
* **Terminated:** Job finished; record execution statistics and release resources.


5. **Enqueue New Arrivals:** Read pending job submissions from the `submit pipe` and add them to the ready queue *before* re-queuing preempted jobs.

---

## 5. Timing & Performance Metrics

All metrics are tracked using discrete quantum counter values (`qcount`):

* **Completion Time** = $\max(1, \text{finish\_q} - \text{admit\_q})$
* **Wait Time** = $\text{Completion Time} - \text{ran\_q}$

> *Note: `ran_q` represents the total number of time slices during which the job was actively assigned a CPU.*

---

## 6. Process Shutdown & Edge Cases

* **Normal Termination (`exit` / Ctrl-D):** The shell closes the `submit pipe`. The daemon completes all queued jobs, writes performance metrics to the `result pipe`, and exits cleanly.
* **Forced Termination (Double Ctrl-C):** First `Ctrl-C` initiates a graceful shutdown request. A second `Ctrl-C` sends `SIGTERM` to the daemon, which issues `SIGKILL` to active jobs and flags them with `*` in the summary table.
* **Resource Safety:**
* Job standard input (`stdin`) is redirected to `/dev/null` to prevent terminal hijacking.
* IPC pipes use the `O_CLOEXEC` flag to avoid file descriptor leakage across `exec()`.



---

## 7. Assumptions & Limitations

* **Platform Constraints:** Requires Linux-specific API support (`pipe2`, `clock_nanosleep`, `prctl`).
* **Single-Threaded Jobs:** Assumes user programs do not spawn child sub-processes.
* **Entry Point Signature:** Jobs must declare `int main(int argc, char **argv)` for macro expansion to process correctly.