#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <unistd.h>

#include <linux/filter.h>
#include <linux/seccomp.h>

static int trap_syscall(int nr)
{
	struct sock_filter filter[] = {
		BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
			 offsetof(struct seccomp_data, nr)),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (unsigned int) nr, 0, 1),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
		BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
	};
	struct sock_fprog program = {
		.len = (unsigned short) (sizeof(filter) / sizeof(filter[0])),
		.filter = filter,
	};

	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0)
		return -1;
	return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program);
}

int main(int argc, char **argv)
{
	struct statx sx = {};
	struct statfs sf = {};
	int nr;
	int status;

	if (argc != 4) {
		fprintf(stderr, "usage: %s normal|statx-trap|statfs-trap prior target\n", argv[0]);
		return 2;
	}

	if (chmod(argv[2], 0600) < 0) {
		perror("chmod prior syscall");
		return 1;
	}

	if (strcmp(argv[1], "statx-trap") == 0) {
#ifdef SYS_statx
		nr = SYS_statx;
#else
		return 125;
#endif
	}
	else if (strcmp(argv[1], "statfs-trap") == 0) {
#ifdef SYS_statfs
		nr = SYS_statfs;
#else
		return 125;
#endif
	}
	else if (strcmp(argv[1], "normal") == 0)
		nr = -1;
	else
		return 2;

	if (nr >= 0 && trap_syscall(nr) < 0) {
		if (errno == EINVAL || errno == EPERM || errno == EACCES || errno == ENOSYS)
			return 125;
		perror("install seccomp filter");
		return 1;
	}

	if (strcmp(argv[1], "statfs-trap") == 0) {
		status = syscall(SYS_statfs, argv[3], &sf);
		if (status < 0) {
			if (errno == ENOSYS)
				return 125;
			perror("statfs");
			return 1;
		}
		return 0;
	}

#ifdef SYS_statx
	status = syscall(SYS_statx, AT_FDCWD, argv[3], 0, STATX_MODE, &sx);
#else
	return 125;
#endif
	if (status < 0) {
		if (errno == ENOSYS)
			return 125;
		perror("statx");
		return 1;
	}

	printf("%o\n", sx.stx_mode & 0777);
	return 0;
}
