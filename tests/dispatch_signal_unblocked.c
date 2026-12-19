/*
 * Copyright (c) 2026 Apple Inc. All rights reserved.
 *
 * @APPLE_APACHE_LICENSE_HEADER_START@
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 * @APPLE_APACHE_LICENSE_HEADER_END@
 */

// Signal sources for signals that libdispatch leaves unblocked on its own
// threads (SIGPIPE, SIGPROF) must fire, and must not wedge the manager thread.
// On epoll the signal handler forwards the signal to the manager thread with
// pthread_kill(), relying on the manager thread blocking it so that it stays
// pending for the signalfd. If the manager thread does not block it, it takes
// the forwarded signal itself and forwards it to itself forever: the source
// never fires, and no timer or other source is serviced again.
//
// Each case runs in its own child process (forked before libdispatch starts
// any thread), so that a wedged manager thread in one case cannot hide the
// result of the next one, and every wait is bounded so that a wedged manager
// thread fails the test instead of hanging it.

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include <dispatch/dispatch.h>

#include <bsdtests.h>
#include "dispatch_test.h"

// Registration is asynchronous, so the signal is triggered repeatedly until
// the source fires (signals before that are discarded since they are ignored).
#define TRIGGER_INTERVAL (10 * NSEC_PER_MSEC)
#define TRIGGER_ATTEMPTS 300
#define WAIT_TIMEOUT (3 * NSEC_PER_SEC)
#define TIMER_DELAY (100 * NSEC_PER_MSEC)
#define WATCHDOG_SECONDS 20

static const char *case_name;

static void
watchdog(int signo)
{
	static const char msg[] = "[FAIL] watchdog: case did not finish\n";
	(void)signo;
	(void)!write(STDOUT_FILENO, msg, sizeof(msg) - 1);
	_exit(EXIT_FAILURE);
}

static void
check(const char *what, long actual, long expected)
{
	char name[128];
	snprintf(name, sizeof(name), "%s: %s", case_name, what);
	test_long(name, actual, expected);
}

static long
wait_timeout(dispatch_semaphore_t sema)
{
	return dispatch_semaphore_wait(sema,
			dispatch_time(DISPATCH_TIME_NOW, WAIT_TIMEOUT));
}

// Timers on epoll are serviced by the manager thread: a timer that does not
// fire means the manager thread is wedged.
static long
timer_fires(dispatch_queue_t q)
{
	dispatch_semaphore_t done = dispatch_semaphore_create(0);
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, TIMER_DELAY), q, ^{
		dispatch_semaphore_signal(done);
	});
	long r = wait_timeout(done);
	// the block still references the semaphore if the timer did not fire
	if (!r) dispatch_release(done);
	return r;
}

static int write_errno;

// Writes to a pipe whose read end is closed: the kernel sends SIGPIPE to the
// writing thread, here a dispatch worker thread.
static void
write_to_closed_pipe(void *ctxt)
{
	dispatch_semaphore_t done = ctxt;
	int fds[2];

	if (pipe(fds) == 0) {
		close(fds[0]);
		write_errno = write(fds[1], "x", 1) < 0 ? errno : 0;
		close(fds[1]);
	} else {
		write_errno = errno;
	}
	dispatch_semaphore_signal(done);
}

static void
trigger(int signo, bool by_write)
{
	if (by_write) {
		dispatch_semaphore_t done = dispatch_semaphore_create(0);
		dispatch_async_f(dispatch_get_global_queue(0, 0), done,
				write_to_closed_pipe);
		dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
		dispatch_release(done);
	} else {
		kill(getpid(), signo);
	}
}

static long
trigger_until_fired(int signo, bool by_write, dispatch_semaphore_t fired)
{
	for (int i = 0; i < TRIGGER_ATTEMPTS; i++) {
		trigger(signo, by_write);
		if (!dispatch_semaphore_wait(fired,
				dispatch_time(DISPATCH_TIME_NOW, TRIGGER_INTERVAL))) {
			return 0;
		}
	}
	return -1;
}

static void __attribute__((__noreturn__))
run_case(int signo, bool by_write)
{
	dispatch_queue_t q = dispatch_queue_create("signal_unblocked", NULL);
	dispatch_semaphore_t fired = dispatch_semaphore_create(0);

	signal(SIGALRM, watchdog);
	alarm(WATCHDOG_SECONDS);

	signal(signo, SIG_IGN);
	dispatch_source_t ds = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,
			(uintptr_t)signo, 0, q);
	test_ptr_notnull("dispatch_source_create", ds);
	dispatch_source_set_event_handler(ds, ^{
		dispatch_semaphore_signal(fired);
	});
	dispatch_resume(ds);

	check("timer fired before the signal", timer_fires(q), 0);
	check("source fired", trigger_until_fired(signo, by_write, fired), 0);
	if (by_write) {
		check("write failed with EPIPE", write_errno, EPIPE);
	}
	if (timer_fires(q)) {
		check("timer fired after the signal", -1, 0);
		// the manager thread is wedged: nothing else can succeed
		test_stop();
	}
	check("timer fired after the signal", 0, 0);

	// Swallow events from signals sent before the source fired the first
	// time, then check that the source still fires.
	usleep(100000);
	while (!dispatch_semaphore_wait(fired, DISPATCH_TIME_NOW)) {
	}
	trigger(signo, by_write);
	check("source fired again", wait_timeout(fired), 0);
	check("timer fired again", timer_fires(q), 0);

	test_stop();
}

static void
fork_case(const char *name, int signo, bool by_write)
{
	fflush(stdout);
	fflush(stderr);
	pid_t pid = fork();
	if (pid == 0) {
		case_name = name;
		run_case(signo, by_write);
	}
	if (pid < 0) {
		test_errno("fork", errno, 0);
		return;
	}

	int status = 0;
	pid_t r;
	do {
		r = waitpid(pid, &status, 0);
	} while (r < 0 && errno == EINTR);
	char what[128];
	snprintf(what, sizeof(what), "%s: child exited cleanly", name);
	test_long(what, (r == pid && WIFEXITED(status)) ?
			WEXITSTATUS(status) : -1, 0);
}

int
main(void)
{
	dispatch_test_start("Dispatch signal sources for unblocked signals");

	// The test process may inherit a dispatch thread's mask from the
	// harness; keep these signals deliverable to the main thread, like on
	// the main thread of an application.
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGALRM);
	sigaddset(&mask, SIGPIPE);
	sigaddset(&mask, SIGPROF);
	pthread_sigmask(SIG_UNBLOCK, &mask, NULL);

	// libdispatch must not have started any thread yet in this process:
	// fork() is only safe before that.
	fork_case("SIGPIPE by write", SIGPIPE, true);
	fork_case("SIGPIPE by kill", SIGPIPE, false);
	fork_case("SIGPROF by kill", SIGPROF, false);

	test_stop();
}
