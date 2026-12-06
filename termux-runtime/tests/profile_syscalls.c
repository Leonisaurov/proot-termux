#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

static int expect_blocked(const char *name, long number, int expected_errno,
			  long arg1, long arg2, long arg3, long arg4, long arg5)
{
	long result;
	int error;

	errno = 0;
	result = syscall(number, arg1, arg2, arg3, arg4, arg5);
	error = errno;
	if (result != -1 || error != expected_errno) {
		fprintf(stderr, "%s: result=%ld errno=%d expected errno=%d\n",
			name, result, error, expected_errno);
		return 1;
	}
	printf("%s=errno:%d\n", name, error);
	return 0;
}

int main(void)
{
	int failed = 0;

#if !defined(__x86_64__) || !defined(SYS_swapon) || !defined(SYS_swapoff) || \
	!defined(SYS_bpf) || !defined(SYS_perf_event_open) || \
	!defined(SYS_open_by_handle_at)
#error "This PRoot profile regression helper targets Linux x86_64"
#endif

	failed |= expect_blocked("swapon", SYS_swapon, ENOSYS, (long) "", 0, 0, 0, 0);
	failed |= expect_blocked("swapoff", SYS_swapoff, ENOSYS, (long) "", 0, 0, 0, 0);
	failed |= expect_blocked("bpf", SYS_bpf, ENOSYS, 0, 0, 0, 0, 0);
	failed |= expect_blocked("perf_event_open", SYS_perf_event_open, ENOENT,
				 0, -1, 0, -1, 0);
	failed |= expect_blocked("open_by_handle_at", SYS_open_by_handle_at,
				  EOPNOTSUPP, -1, 0, 0, 0, 0);

	return failed ? 1 : 0;
}
