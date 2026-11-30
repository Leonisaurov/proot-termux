#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#include <stdlib.h>

static void *replace_process(void *unused)
{
	char *const argv[] = { "/bin/true", NULL };
	(void) unused;

	/* Let the original thread enter a blocking syscall before this thread
	 * calls execve. The kernel then reports PTRACE_EVENT_EXEC on the leader
	 * PID and supplies this thread's former TID in PTRACE_GETEVENTMSG. */
	sched_yield();
	execv(argv[0], argv);
	_exit(127);
}

int main(void)
{
	pthread_t thread;

	if (pthread_create(&thread, NULL, replace_process, NULL) != 0)
		return 2;
	for (;;)
		pause();
}
