#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	pid_t child = fork();
	int status;

	if (child < 0) {
		perror("fork");
		return 2;
	}
	if (child == 0) {
		if (unshare(CLONE_NEWNS) < 0) {
			perror("unshare");
			_exit(3);
		}
		if (mount("/source", "/mnt", NULL, MS_BIND, NULL) < 0) {
			perror("mount");
			_exit(4);
		}
		if (access("/mnt/child.txt", F_OK) < 0 ||
		    access("/mnt/parent.txt", F_OK) == 0)
			_exit(5);
		_exit(0);
	}

	if (waitpid(child, &status, 0) != child ||
	    !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "mount namespace child failed: status=0x%x\n", status);
		return 6;
	}
	if (access("/mnt/parent.txt", F_OK) < 0 ||
	    access("/mnt/child.txt", F_OK) == 0) {
		fprintf(stderr, "child bind leaked into the parent file-system namespace\n");
		return 7;
	}
	puts("UNSHARE_BINDINGS_OK");
	return 0;
}
