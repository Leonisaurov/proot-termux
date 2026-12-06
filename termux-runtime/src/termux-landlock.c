#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/landlock.h>
#include <linux/prctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef LANDLOCK_ACCESS_FS_REFER
#define LANDLOCK_ACCESS_FS_REFER (1ULL << 13)
#endif
#ifndef LANDLOCK_ACCESS_FS_TRUNCATE
#define LANDLOCK_ACCESS_FS_TRUNCATE (1ULL << 14)
#endif

static int create_ruleset(const struct landlock_ruleset_attr *attr, size_t size,
                          unsigned int flags) {
#ifdef __NR_landlock_create_ruleset
	return (int) syscall(__NR_landlock_create_ruleset, attr, size, flags);
#else
	(void) attr;
	(void) size;
	(void) flags;
	errno = ENOSYS;
	return -1;
#endif
}

static int add_rule(int ruleset_fd, const char *path, __u64 rights,
                    int require_directory) {
	struct landlock_path_beneath_attr path_attr;
	struct stat status;
	char *resolved = realpath(path, NULL);
	int path_fd;
	int result;

	if (resolved == NULL) {
		fprintf(stderr, "termux-landlock: cannot resolve writable path '%s': %s\n",
		        path, strerror(errno));
		return -1;
	}
	path_fd = open(resolved, O_PATH | O_CLOEXEC | O_NOFOLLOW);
	if (path_fd < 0) {
		fprintf(stderr, "termux-landlock: cannot open writable path '%s': %s\n",
		        resolved, strerror(errno));
		free(resolved);
		return -1;
	}
	if (fstat(path_fd, &status) < 0) {
		int saved_errno = errno;
		fprintf(stderr, "termux-landlock: cannot inspect writable path '%s': %s\n",
		        resolved, strerror(saved_errno));
		close(path_fd);
		free(resolved);
		errno = saved_errno;
		return -1;
	}
	if (require_directory && !S_ISDIR(status.st_mode)) {
		fprintf(stderr, "termux-landlock: writable path is not a directory: %s\n", resolved);
		close(path_fd);
		free(resolved);
		errno = ENOTDIR;
		return -1;
	}
	/* File rules cannot include directory-only rights such as MAKE_* or
	 * REMOVE_DIR. Keep file rights for --write-path, and omit TRUNCATE for
	 * special files such as /dev/null. */
	if (!S_ISDIR(status.st_mode)) {
		rights &= LANDLOCK_ACCESS_FS_WRITE_FILE | LANDLOCK_ACCESS_FS_TRUNCATE;
		if (!S_ISREG(status.st_mode))
			rights &= LANDLOCK_ACCESS_FS_WRITE_FILE;
	}
	memset(&path_attr, 0, sizeof(path_attr));
	path_attr.parent_fd = path_fd;
	path_attr.allowed_access = rights;
#ifdef __NR_landlock_add_rule
	result = (int) syscall(__NR_landlock_add_rule, ruleset_fd,
	                       LANDLOCK_RULE_PATH_BENEATH, &path_attr, 0);
#else
	errno = ENOSYS;
	result = -1;
#endif
	if (result < 0)
		fprintf(stderr, "termux-landlock: cannot allow writes under '%s': %s\n",
		        resolved, strerror(errno));
	close(path_fd);
	free(resolved);
	return result;
}

static __u64 write_rights_for_abi(int abi) {
	__u64 rights = LANDLOCK_ACCESS_FS_WRITE_FILE |
	               LANDLOCK_ACCESS_FS_REMOVE_DIR |
	               LANDLOCK_ACCESS_FS_REMOVE_FILE |
	               LANDLOCK_ACCESS_FS_MAKE_CHAR |
	               LANDLOCK_ACCESS_FS_MAKE_DIR |
	               LANDLOCK_ACCESS_FS_MAKE_REG |
	               LANDLOCK_ACCESS_FS_MAKE_SOCK |
	               LANDLOCK_ACCESS_FS_MAKE_FIFO |
	               LANDLOCK_ACCESS_FS_MAKE_BLOCK |
	               LANDLOCK_ACCESS_FS_MAKE_SYM;
	if (abi >= 2)
		rights |= LANDLOCK_ACCESS_FS_REFER;
	if (abi >= 3)
		rights |= LANDLOCK_ACCESS_FS_TRUNCATE;
	return rights;
}

static int probe_abi(void) {
	int abi = create_ruleset(NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
	if (abi < 0)
		return -1;
	return abi;
}

static void usage(void) {
	fprintf(stderr,
	        "usage: termux-landlock --probe | (--write-dir DIR | --write-path PATH) ... -- COMMAND [ARGS...]\n");
}

int main(int argc, char **argv) {
	char **directories = calloc((size_t) argc, sizeof(char *));
	int directory_count = 0;
	int command_index = -1;
	int ruleset_fd;
	int abi;
	int i;
	struct landlock_ruleset_attr ruleset_attr;
	__u64 rights;
	unsigned char *require_directory = calloc((size_t) argc, sizeof(unsigned char));

	if (directories == NULL || require_directory == NULL) {
		perror("termux-landlock: calloc");
		free(directories);
		free(require_directory);
		return 1;
	}
	if (argc == 2 && strcmp(argv[1], "--probe") == 0) {
		abi = probe_abi();
		if (abi < 0) {
			fprintf(stderr, "termux-landlock: unavailable: %s\n", strerror(errno));
			free(directories);
			free(require_directory);
			return 1;
		}
		printf("%d\n", abi);
		free(directories);
		free(require_directory);
		return 0;
	}
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--write-dir") == 0 ||
		    strcmp(argv[i], "--write-path") == 0) {
			int is_directory = strcmp(argv[i], "--write-dir") == 0;
			if (++i >= argc) {
				usage();
				free(directories);
				free(require_directory);
				return 2;
			}
			directories[directory_count++] = argv[i];
			require_directory[directory_count - 1] = (unsigned char) is_directory;
		} else if (strcmp(argv[i], "--") == 0) {
			command_index = i + 1;
			break;
		} else {
			usage();
			free(directories);
			free(require_directory);
			return 2;
		}
	}
	if (directory_count == 0 || command_index < 0 || command_index >= argc) {
		usage();
		free(directories);
		free(require_directory);
		return 2;
	}
	abi = probe_abi();
	if (abi < 1) {
		fprintf(stderr, "termux-landlock: Landlock is unavailable: %s\n", strerror(errno));
		free(directories);
		free(require_directory);
		return 126;
	}
	rights = write_rights_for_abi(abi);
	memset(&ruleset_attr, 0, sizeof(ruleset_attr));
	ruleset_attr.handled_access_fs = rights;
	ruleset_fd = create_ruleset(&ruleset_attr, sizeof(ruleset_attr), 0);
	if (ruleset_fd < 0) {
		fprintf(stderr, "termux-landlock: cannot create write-confinement ruleset: %s\n",
		        strerror(errno));
		free(directories);
		free(require_directory);
		return 126;
	}
	for (i = 0; i < directory_count; i++) {
		if (add_rule(ruleset_fd, directories[i], rights,
		             require_directory[i] != 0) < 0) {
			close(ruleset_fd);
			free(directories);
			free(require_directory);
			return 126;
		}
	}
	if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) {
		fprintf(stderr, "termux-landlock: cannot set no_new_privs: %s\n", strerror(errno));
		close(ruleset_fd);
		free(directories);
		free(require_directory);
		return 126;
	}
#ifdef __NR_landlock_restrict_self
	if (syscall(__NR_landlock_restrict_self, ruleset_fd, 0) < 0) {
#else
	errno = ENOSYS;
	{
#endif
		fprintf(stderr, "termux-landlock: cannot enforce write confinement: %s\n", strerror(errno));
		close(ruleset_fd);
		free(directories);
		free(require_directory);
		return 126;
	}
	close(ruleset_fd);
	free(directories);
	free(require_directory);
	execvp(argv[command_index], &argv[command_index]);
	fprintf(stderr, "termux-landlock: cannot execute '%s': %s\n",
	        argv[command_index], strerror(errno));
	return errno == ENOENT ? 127 : 126;
}
