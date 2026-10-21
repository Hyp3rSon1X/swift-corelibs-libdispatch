/*
 * Once every worker thread has retired, the workqueue monitor must stop
 * waking up the process, and new work must still be picked up right away.
 */

#include <bsdtests.h>
#include "dispatch_test.h"

#if defined(__linux__)
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

#define MAX_THREADS 256

struct thread_switches {
	long tid;
	long switches;
};

// Context switches of every thread of the process except the calling one.
static int
snapshot(struct thread_switches *out)
{
	long self = (long)syscall(SYS_gettid);
	int n = 0;
	DIR *dir = opendir("/proc/self/task");
	test_ptr_notnull("opendir /proc/self/task", dir);
	struct dirent *de;
	while ((de = readdir(dir)) != NULL && n < MAX_THREADS) {
		if (de->d_name[0] == '.') continue;
		long tid = strtol(de->d_name, NULL, 10);
		if (tid == self) continue;
		char path[64], line[128];
		snprintf(path, sizeof(path), "/proc/self/task/%ld/status", tid);
		FILE *f = fopen(path, "r");
		if (f == NULL) continue; // exited meanwhile
		long switches = 0, v;
		while (fgets(line, sizeof(line), f) != NULL) {
			if (sscanf(line, "voluntary_ctxt_switches: %ld", &v) == 1 ||
					sscanf(line, "nonvoluntary_ctxt_switches: %ld", &v) == 1) {
				switches += v;
			}
		}
		fclose(f);
		out[n].tid = tid;
		out[n].switches = switches;
		n++;
	}
	closedir(dir);
	return n;
}

// Wake-ups between two snapshots; threads that started in between count in full.
static long
wakeups(struct thread_switches *before, int nbefore,
		struct thread_switches *after, int nafter)
{
	long total = 0;
	for (int i = 0; i < nafter; i++) {
		long base = 0;
		for (int j = 0; j < nbefore; j++) {
			if (before[j].tid == after[i].tid) {
				base = before[j].switches;
				break;
			}
		}
		total += after[i].switches - base;
	}
	return total;
}

static void
signal_done(void *context)
{
	dispatch_semaphore_signal((dispatch_semaphore_t)context);
}

int
main(void)
{
	dispatch_test_start("Dispatch workqueue monitor idle");

	dispatch_queue_t q = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
	dispatch_semaphore_t done = dispatch_semaphore_create(0);

	// Bring up a monitored worker, which starts the monitor.
	dispatch_async_f(q, done, signal_done);
	test_long("first work item ran",
			dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)), 0);

	// Idle workers retire after 5 s; afterwards nothing should wake up.
	// The monitor used to fire every second, so each 4 s window saw at least
	// 4 wake-ups. Allow a few windows so that a stray wake-up (a late
	// retirement, a timer that fires once more after its suspension) does
	// not fail the test.
	sleep(6);
	struct thread_switches before[MAX_THREADS], after[MAX_THREADS];
	long fewest = LONG_MAX;
	for (int window = 0; window < 3 && fewest >= 2; window++) {
		int nbefore = snapshot(before);
		sleep(4);
		int nafter = snapshot(after);
		long n = wakeups(before, nbefore, after, nafter);
		if (n < fewest) fewest = n;
	}
	test_long_less_than("wake-ups of an idle process in 4 s", fewest, 2);

	// New work after the idle period still gets a worker without delay.
	dispatch_async_f(q, done, signal_done);
	test_long("work after idle ran within 1 s",
			dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC)), 0);

	test_stop();
	return 0;
}
#else
int
main(void)
{
	dispatch_test_start("Dispatch workqueue monitor idle");
	test_skip("needs /proc");
	test_stop();
	return 0;
}
#endif
