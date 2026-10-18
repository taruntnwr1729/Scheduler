# Makefile for SimpleScheduler / SimpleShell
#
#   make              build SimpleShell and test_job
#   make SimpleShell  build only the shell + scheduler
#   make test_job     build the demo job (WORK_MS = CPU time it needs, default 500)
#   make clean        remove all build products

CC      = gcc
CFLAGS  = -std=gnu11 -O2 -g -Wall -Wextra -pthread
LDLIBS  = -lrt -pthread
WORK_MS = 500

.PHONY: all clean

all: SimpleShell test_job

SimpleShell: SimpleShell.o SimpleScheduler.o
	$(CC) $(CFLAGS) -o $@ $^ $(LDLIBS)

SimpleShell.o: SimpleShell.c SimpleScheduler.h
	$(CC) $(CFLAGS) -c -o $@ $<

SimpleScheduler.o: SimpleScheduler.c SimpleScheduler.h
	$(CC) $(CFLAGS) -c -o $@ $<

test_job: test_job.c dummy_main.h
	$(CC) $(CFLAGS) -DWORK_MS=$(WORK_MS) -o $@ test_job.c $(LDLIBS)

clean:
	rm -f SimpleShell test_job *.o
