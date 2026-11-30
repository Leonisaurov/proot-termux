#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	char buffer[4096];
	const char *expected;
	long iterations;
	long result;
	char *end;

	if (argc != 3)
		return 2;
	expected = argv[1];
	errno = 0;
	iterations = strtol(argv[2], &end, 10);
	if (errno != 0 || *end != '\0' || iterations < 1)
		return 2;

	errno = 0;
	result = syscall(SYS_getcwd, buffer, 0);
	if (result != -1 || errno != EINVAL) {
		fprintf(stderr, "getcwd(size=0): result=%ld errno=%d\n", result, errno);
		return 1;
	}

	errno = 0;
	result = syscall(SYS_getcwd, buffer, 1);
	if (result != -1 || errno != ERANGE) {
		fprintf(stderr, "getcwd(size=1): result=%ld errno=%d\n", result, errno);
		return 1;
	}

	errno = 0;
	result = syscall(SYS_getcwd, NULL, sizeof(buffer));
	if (result != -1 || errno != EFAULT) {
		fprintf(stderr, "getcwd(buf=NULL): result=%ld errno=%d\n", result, errno);
		return 1;
	}

	result = syscall(SYS_getcwd, buffer, strlen(expected) + 1);
	if (result != (long) strlen(expected) + 1 || strcmp(buffer, expected) != 0) {
		fprintf(stderr, "getcwd(exact-size): result=%ld path=%s\n",
			result, result < 0 ? "<error>" : buffer);
		return 1;
	}

	for (long i = 0; i < iterations; i++) {
		errno = 0;
		result = syscall(SYS_getcwd, buffer, sizeof(buffer));
		if (result < 0 || (size_t) result != strlen(expected) + 1 ||
		    strcmp(buffer, expected) != 0) {
			fprintf(stderr, "getcwd(iteration=%ld): result=%ld errno=%d path=%s\n",
				i, result, errno, result < 0 ? "<error>" : buffer);
			return 1;
		}
	}

	printf("PASS: getcwd iterations=%ld path=%s\n", iterations, buffer);
	return 0;
}
