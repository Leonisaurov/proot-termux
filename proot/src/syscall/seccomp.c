/* -*- c-set-style: "K&R"; c-basic-offset: 8 -*-
 *
 * This file is part of PRoot.
 *
 * Copyright (C) 2015 STMicroelectronics
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License as
 * published by the Free Software Foundation; either version 2 of the
 * License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA
 * 02110-1301 USA.
 */

#include "build.h"
#include "arch.h"

#if defined(HAVE_SECCOMP_FILTER)

#include <sys/prctl.h>     /* prctl(2), PR_* */
#include <linux/filter.h>  /* struct sock_*, */
#include <linux/seccomp.h> /* SECCOMP_MODE_FILTER, */
#include <linux/filter.h>  /* struct sock_*, */
#include <linux/audit.h>   /* AUDIT_, */
#include <sys/queue.h>     /* LIST_FOREACH, */
#include <sys/types.h>     /* size_t, */
#include <talloc.h>        /* talloc_*, */
#include <errno.h>         /* E*, */
#include <string.h>        /* memcpy(3), */
#include <stdlib.h>        /* qsort(3), */
#include <stddef.h>        /* offsetof(3), */
#include <stdint.h>        /* uint*_t, UINT*_MAX, */
#include <assert.h>        /* assert(3), */

#include "syscall/seccomp.h"
#include "tracee/tracee.h"
#include "syscall/syscall.h"
#include "syscall/sysnum.h"
#include "extension/extension.h"
#include "cli/note.h"

#include "compat.h"
#include "attribute.h"

#define DEBUG_FILTER(...) /* fprintf(stderr, __VA_ARGS__) */

/**
 * Allocate an empty @program->filter.  This function returns -errno
 * if an error occurred, otherwise 0.
 */
static int new_program_filter(struct sock_fprog *program)
{
	program->filter = talloc_array(NULL, struct sock_filter, 0);
	if (program->filter == NULL)
		return -ENOMEM;

	program->len = 0;
	return 0;
}

/**
 * Append to @program->filter the given @statements (@nb_statements
 * items).  This function returns -errno if an error occurred,
 * otherwise 0.
 */
static int add_statements(struct sock_fprog *program, size_t nb_statements,
			struct sock_filter *statements)
{
	size_t length;
	void *tmp;
	size_t i;

	length = talloc_array_length(program->filter);
	tmp  = talloc_realloc(NULL, program->filter, struct sock_filter, length + nb_statements);
	if (tmp == NULL)
		return -ENOMEM;
	program->filter = tmp;

	for (i = 0; i < nb_statements; i++, length++)
		memcpy(&program->filter[length], &statements[i], sizeof(struct sock_filter));

	return 0;
}

/**
 * Append to @program->filter the statements that allow anything (if
 * unfiltered).  @section_length is the size of this syscall tree plus
 * the ALLOW instruction, used for sanity checks and architecture jumps.
 */
static int end_arch_section(struct sock_fprog *program, size_t section_length)
{
	int status;

	#define LENGTH_END_SECTION 1
	struct sock_filter statements[LENGTH_END_SECTION] = {
		BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_ALLOW)
	};

	DEBUG_FILTER("FILTER:     allow\n");

	status = add_statements(program, LENGTH_END_SECTION, statements);
	if (status < 0)
		return status;

	/* Sanity check, see start_arch_section().  */
	if (talloc_array_length(program->filter) - program->len != section_length)
		return -ERANGE;

	return 0;
}

/**
 * Append to @program->filter the statements that check the current
 * @architecture.  @section_length is the size of the syscall tree plus
 * its ALLOW instruction. This function returns -errno on error.
 */
static int start_arch_section(struct sock_fprog *program, uint32_t arch, size_t section_length)
{
	const size_t arch_offset    = offsetof(struct seccomp_data, arch);
	const size_t syscall_offset = offsetof(struct seccomp_data, nr);
	int status;

	/* Sanity checks.  */
	if (   arch_offset    > UINT32_MAX
	    || syscall_offset > UINT32_MAX
	    || section_length > UINT32_MAX - 1)
		return -ERANGE;

	#define LENGTH_START_SECTION 4
	struct sock_filter statements[LENGTH_START_SECTION] = {
		/* Load the current architecture into the
		 * accumulator.  */
		BPF_STMT(BPF_LD + BPF_W + BPF_ABS, arch_offset),

		/* Compare the accumulator with the expected
		 * architecture: skip the following statement if
		 * equal.  */
		BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, arch, 1, 0),

		/* This is not the expected architecture, so jump
		 * unconditionally to the end of this section.  */
		BPF_STMT(BPF_JMP + BPF_JA + BPF_K, section_length + 1),

		/* This is the expected architecture, so load the
		 * current syscall into the accumulator.  */
		BPF_STMT(BPF_LD + BPF_W + BPF_ABS, syscall_offset)
	};

	DEBUG_FILTER("FILTER: if arch == %ld, up to %zdth statement\n",
		arch, section_length);

	status = add_statements(program, LENGTH_START_SECTION, statements);
	if (status < 0)
		return status;

	/* See the sanity check in end_arch_section().  */
	program->len = talloc_array_length(program->filter);

	return 0;
}

/**
 * Append to @program->filter the statements that forbid anything (if
 * unfiltered) and update @program->len.  This function returns -errno
 * if an error occurred, otherwise 0.
 */
static int finalize_program_filter(struct sock_fprog *program)
{
	int status;

	#define LENGTH_FINALIZE 1
	struct sock_filter statements[LENGTH_FINALIZE] = {
		BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_KILL)
	};

	DEBUG_FILTER("FILTER: kill\n");

	status = add_statements(program, LENGTH_FINALIZE, statements);
	if (status < 0)
		return status;

	program->len = talloc_array_length(program->filter);

	return 0;
}

/**
 * Free @program->filter and set @program->len to 0.
 */
static void free_program_filter(struct sock_fprog *program)
{
	TALLOC_FREE(program->filter);
	program->len = 0;
}

typedef struct {
	uint32_t number;
	word_t flags;
} BpfSyscall;

static int compare_bpf_syscall(const void *a, const void *b)
{
	const BpfSyscall *sa = a;
	const BpfSyscall *sb = b;
	if (sa->number < sb->number)
		return -1;
	if (sa->number > sb->number)
		return 1;
	return 0;
}

/** Add one ABI's kernel syscall numbers, coalescing aliases and flags. */
static int append_abi_syscalls(const FilteredSysnum *sysnums, Abi abi,
			       BpfSyscall *entries, size_t capacity, size_t *count)
{
	word_t syscall;
	size_t i, j;

	for (i = 0; sysnums[i].value != PR_void; i++) {
		syscall = detranslate_sysnum(abi, sysnums[i].value);
		if (syscall == SYSCALL_AVOIDER)
			continue;
		if (syscall > UINT32_MAX)
			return -ERANGE;

		for (j = 0; j < *count; j++) {
			if (entries[j].number == (uint32_t) syscall)
				break;
		}
		if (j == *count) {
			if (*count == capacity)
				return -ERANGE;
			entries[j].number = (uint32_t) syscall;
			entries[j].flags = 0;
			(*count)++;
		}
		entries[j].flags |= sysnums[i].flags;
	}
	return 0;
}

/** Fill a balanced tree whose forward JA branches land on child roots. */
static void populate_bpf_tree(struct sock_filter *tree, const BpfSyscall *entries,
			      size_t first, size_t end, size_t base, size_t fallback)
{
	size_t middle = first + (end - first) / 2;
	size_t left_count = middle - first;
	size_t right_count = end - middle - 1;
	size_t left = left_count ? base + 5 : fallback;
	size_t right = right_count ? base + 5 + left_count * 5 : fallback;
	struct sock_filter node[5] = {
		BPF_JUMP(BPF_JMP + BPF_JEQ + BPF_K, entries[middle].number, 0, 1),
		BPF_STMT(BPF_RET + BPF_K, SECCOMP_RET_TRACE + entries[middle].flags),
		BPF_JUMP(BPF_JMP + BPF_JGT + BPF_K, entries[middle].number, 0, 1),
		BPF_STMT(BPF_JMP + BPF_JA + BPF_K, right - (base + 4)),
		BPF_STMT(BPF_JMP + BPF_JA + BPF_K, left - (base + 5))
	};

	memcpy(&tree[base], node, sizeof(node));
	if (left_count > 0)
		populate_bpf_tree(tree, entries, first, middle, base + 5, fallback);
	if (right_count > 0)
		populate_bpf_tree(tree, entries, middle + 1, end,
				  base + 5 + left_count * 5, fallback);
}

static int add_balanced_bpf_tree(struct sock_fprog *program,
				 const BpfSyscall *entries, size_t count)
{
	struct sock_filter *tree;
	size_t instruction_count;
	int status;

	if (count == 0)
		return 0;
	if (count > SIZE_MAX / 5)
		return -ERANGE;
	instruction_count = count * 5;
	if (instruction_count > BPF_MAXINSNS)
		return -ERANGE;

	tree = talloc_array(program->filter, struct sock_filter, instruction_count);
	if (tree == NULL)
		return -ENOMEM;
	populate_bpf_tree(tree, entries, 0, count, 0, instruction_count);
	status = add_statements(program, instruction_count, tree);
	TALLOC_FREE(tree);
	return status;
}

/**
 * Convert the given @sysnums into BPF filters according to the
 * following pseudo-code, then enabled them for the given @tracee and
 * all of its future children:
 *
 *     for each handled architectures
 *         for each filtered syscall
 *             trace
 *         allow
 *     kill
 *
 * This function returns -errno if an error occurred, otherwise 0.
 */
static int set_seccomp_filters(const FilteredSysnum *sysnums)
{
	SeccompArch seccomp_archs[] = SECCOMP_ARCHS;
	size_t nb_archs = sizeof(seccomp_archs) / sizeof(SeccompArch);

	struct sock_fprog program = { .len = 0, .filter = NULL };
	size_t sysnums_count = 0;
	size_t i, j;
	int status;

	status = new_program_filter(&program);
	if (status < 0)
		goto end;

	while (sysnums[sysnums_count].value != PR_void)
		sysnums_count++;

	/* For each handled architectures */
	for (i = 0; i < nb_archs; i++) {
		BpfSyscall *entries;
		size_t capacity, count = 0, section_length;

		if (seccomp_archs[i].nb_abis != 0
		    && sysnums_count > SIZE_MAX / seccomp_archs[i].nb_abis) {
			status = -ERANGE;
			goto end;
		}
		capacity = sysnums_count * seccomp_archs[i].nb_abis;
		entries = talloc_array(program.filter, BpfSyscall, capacity == 0 ? 1 : capacity);
		if (entries == NULL) {
			status = -ENOMEM;
			goto end;
		}

		for (j = 0; j < seccomp_archs[i].nb_abis; j++) {
			status = append_abi_syscalls(sysnums, seccomp_archs[i].abis[j],
						     entries, capacity, &count);
			if (status < 0)
				goto end;
		}
		if (count > 1)
			qsort(entries, count, sizeof(*entries), compare_bpf_syscall);

		if (count > (SIZE_MAX - 1) / 5) {
			status = -ERANGE;
			goto end;
		}
		section_length = count * 5 + 1; /* balanced tree + ALLOW */

		/* Filter: if handled architecture */
		status = start_arch_section(&program, seccomp_archs[i].value, section_length);
		if (status < 0)
			goto end;

		status = add_balanced_bpf_tree(&program, entries, count);
		if (status < 0)
			goto end;

		/* Filter: allow untraced syscalls for this architecture */
		status = end_arch_section(&program, section_length);
		if (status < 0)
			goto end;
		TALLOC_FREE(entries);
	}

	if (talloc_array_length(program.filter) > BPF_MAXINSNS) {
		status = -ERANGE;
		goto end;
	}

	status = finalize_program_filter(&program);
	if (status < 0)
		goto end;

	status = prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	if (status < 0)
		goto end;

	/* To output this BPF program for debug purpose:
	 *
	 *     write(2, program.filter, program.len * sizeof(struct sock_filter));
	 */

	status = prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program);
	if (status < 0)
		goto end;

	status = 0;
end:
	free_program_filter(&program);
	return status;
}

/* List of sysnums handled by PRoot.  */
static FilteredSysnum proot_sysnums[] = {
	{ PR_accept,		FILTER_SYSEXIT },
	{ PR_accept4,		0 }, /* Entry requests exit only when output needs translation. */
	{ PR_access,		0 },
	{ PR_acct,		0 },
	{ PR_bind,		0 },
	{ PR_brk,		FILTER_SYSEXIT },
	{ PR_chdir,		FILTER_SYSEXIT },
	{ PR_chmod,		0 },
	{ PR_chown,		0 },
	{ PR_chown32,		0 },
	{ PR_chroot,		FILTER_SYSEXIT },
	{ PR_clone,		0 },
	{ PR_clone3,		0 },
	{ PR_connect,		0 },
	{ PR_creat,		0 },
	{ PR_recvfrom,		0 },
	{ PR_recvmmsg,		0 },
	{ PR_recvmmsg_time64,	0 },
	{ PR_recvmsg,		0 },
	{ PR_sendmmsg,		0 },
	{ PR_sendmsg,		0 },
	{ PR_sendto,		0 },
	{ PR_socket,		0 },  /* D4: enter.c requests sysexit dynamically for AF_NETLINK */
	{ PR_execve,		FILTER_SYSEXIT },
	{ PR_execveat,		FILTER_SYSEXIT },
	{ PR_faccessat,		0 },
	{ PR_faccessat2,	0 },
	{ PR_fchdir,		FILTER_SYSEXIT },
	{ PR_fchmodat,		0 },
	{ PR_fchmodat2,		0 },
	{ PR_fchownat,		0 },
	{ PR_fsconfig,		0 },
	{ PR_fsmount,		0 },
	{ PR_fsopen,		0 },
	{ PR_fspick,		0 },
	{ PR_fstatat64,		0 },
	{ PR_futimesat,		0 },
	{ PR_getcwd,		0 }, /* Emulated at entry; no exit stop is needed. */
	{ PR_getpeername,	0 }, /* No output buffer means no exit-stage work. */
	{ PR_getsockname,	0 },
	{ PR_getxattr,		0 },
	{ PR_inotify_add_watch,	0 },
#ifdef __ANDROID__
	{ PR_ioctl,		0 },
#endif
	{ PR_lchown,		0 },
	{ PR_lchown32,		0 },
	{ PR_lgetxattr,		0 },
	{ PR_link,		0 },
	{ PR_linkat,		0 },
	{ PR_listxattr,		0 },
	{ PR_llistxattr,	0 },
	{ PR_lremovexattr,	0 },
	{ PR_lsetxattr,		0 },
	{ PR_lstat,		0 },
	{ PR_lstat64,		0 },
#ifdef __ANDROID__
	{ PR_memfd_create,	0 },
#endif
	{ PR_mkdir,		0 },
	{ PR_mkdirat,		0 },
	{ PR_mknod,		0 },
	{ PR_mknodat,		0 },
	{ PR_mount,		FILTER_SYSEXIT },
	{ PR_mount_setattr,	0 },
	{ PR_move_mount,	0 },
	{ PR_name_to_handle_at,	0 },
	{ PR_newfstatat,	0 },
	{ PR_oldlstat,		0 },
	{ PR_oldstat,		0 },
	{ PR_open,		0 },
	{ PR_open_tree,		0 },
	{ PR_open_tree_attr,	0 },
	{ PR_openat,		0 },
	{ PR_openat2,		0 },
	{ PR_pipe,		FILTER_SYSEXIT },
	{ PR_pipe2,		FILTER_SYSEXIT },
	{ PR_pivot_root,	FILTER_SYSEXIT },
	{ PR_prctl, 		0 },
	{ PR_prlimit64,		0 },
	{ PR_ptrace,		FILTER_SYSEXIT },
	{ PR_readlink,		FILTER_SYSEXIT },
	{ PR_readlinkat,	FILTER_SYSEXIT },
	{ PR_removexattr,	0 },
	{ PR_rename,		FILTER_SYSEXIT },
	{ PR_renameat,		FILTER_SYSEXIT },
	{ PR_renameat2,		0 },  /* E1: link2symlink adds FILTER_SYSEXIT when active */
	{ PR_rmdir,		0 },
	{ PR_setrlimit,		0 },
	{ PR_setxattr,		0 },
	{ PR_socketcall,	FILTER_SYSEXIT },
	{ PR_stat,		0 },
	{ PR_stat64,		0 },
	{ PR_statfs,		FILTER_SYSEXIT },
	{ PR_statfs64,		FILTER_SYSEXIT },
	{ PR_statx,		FILTER_SYSEXIT },
	{ PR_swapoff,		0 },
	{ PR_swapon,		0 },
	{ PR_symlink,		0 },
	{ PR_symlinkat,		0 },
	{ PR_truncate,		0 },
	{ PR_truncate64,	0 },
	{ PR_umount,		FILTER_SYSEXIT },
	{ PR_umount2,		FILTER_SYSEXIT },
#if defined(ARCH_X86_64)
	{ PR_uname,		FILTER_SYSEXIT },  /* E3: exit handler only on x86_64 */
#else
	{ PR_uname,		0 },
#endif
	{ PR_unshare,		FILTER_SYSEXIT },
	{ PR_setns,		FILTER_SYSEXIT },
	{ PR_unlink,		0 },
	{ PR_unlinkat,		0 },
	{ PR_uselib,		0 },
	{ PR_utime,		FILTER_SYSEXIT },
	{ PR_utimensat,		0 },
	{ PR_utimes,		0 },
	{ PR_wait4,		FILTER_SYSEXIT },
	{ PR_waitpid,		FILTER_SYSEXIT },
	FILTERED_SYSNUM_END,
};

/**
 * Add the @new_sysnums to the list of filtered @sysnums, using the
 * given Talloc @context.  This function returns -errno if an error
 * occurred, otherwise 0.
 */
static int merge_filtered_sysnums(TALLOC_CTX *context, FilteredSysnum **sysnums,
				const FilteredSysnum *new_sysnums)
{
	size_t i, j;

	assert(sysnums != NULL);

	if (*sysnums == NULL) {
		/* Start with no sysnums but the terminator.  */
		*sysnums = talloc_array(context, FilteredSysnum, 1);
		if (*sysnums == NULL)
			return -ENOMEM;

		(*sysnums)[0].value = PR_void;
	}

	for (i = 0; new_sysnums[i].value != PR_void; i++) {
		/* Search for the given sysnum.  */
		for (j = 0; (*sysnums)[j].value != PR_void
			 && (*sysnums)[j].value != new_sysnums[i].value; j++)
			;

		if ((*sysnums)[j].value == PR_void) {
			/* No such sysnum, allocate a new entry.  */
			(*sysnums) = talloc_realloc(context, (*sysnums), FilteredSysnum, j + 2);
			if ((*sysnums) == NULL)
				return -ENOMEM;

			(*sysnums)[j] = new_sysnums[i];

			/* The last item is the terminator.  */
			(*sysnums)[j + 1].value = PR_void;
		}
		else
			/* The sysnum is already filtered, merge the
			 * flags.  */
			(*sysnums)[j].flags |= new_sysnums[i].flags;
	}

	return 0;
}

/**
 * Tell the kernel to trace only syscalls handled by PRoot and its
 * extensions.  This filter will be enabled for the given @tracee and
 * all of its future children.  This function returns -errno if an
 * error occurred, otherwise 0.
 */
int enable_syscall_filtering(const Tracee *tracee)
{
	FilteredSysnum *filtered_sysnums = NULL;
	Extension *extension;
	int status;

	assert(tracee != NULL && tracee->ctx != NULL);

	/* Add the sysnums required by PRoot to the list of filtered
	 * sysnums.  TODO: only if path translation is required.  */
	status = merge_filtered_sysnums(tracee->ctx, &filtered_sysnums, proot_sysnums);
	if (status < 0)
		return status;

	/* Merge the sysnums required by the extensions to the list
	 * of filtered sysnums.  */
	if (tracee->extensions != NULL) {
		LIST_FOREACH(extension, tracee->extensions, link) {
			if (extension->filtered_sysnums == NULL)
				continue;

			status = merge_filtered_sysnums(tracee->ctx, &filtered_sysnums,
							extension->filtered_sysnums);
			if (status < 0)
				return status;
		}
	}

	status = set_seccomp_filters(filtered_sysnums);
	if (status < 0)
		return status;

	return 0;
}

/* The flags the filter of enable_syscall_filtering() associates with
 * each syscall, see remember_filtered_sysnums().  */
static word_t filtered_flags[PR_NB_SYSNUM];

/**
 * Remember the flags the filter of enable_syscall_filtering() is
 * going to associate with each syscall, as it is built from the lists
 * of PRoot and of the extensions of @tracee.  This must be called by
 * the tracer before it creates @tracee, the tracee that installs this
 * filter for itself and all its future children: none of these
 * children keep the lists of their extensions.
 */
static word_t filtered_flags[PR_NB_SYSNUM];

/** Remember the filter flags once in the tracer before it forks the first tracee. */
void remember_filtered_sysnums(const Tracee *tracee)
{
	Extension *extension;
	size_t i;

	memset(filtered_flags, 0, sizeof(filtered_flags));
	for (i = 0; proot_sysnums[i].value != PR_void; i++) {
		Sysnum sysnum = proot_sysnums[i].value;
		if ((unsigned int) sysnum < PR_NB_SYSNUM)
			filtered_flags[sysnum] |= proot_sysnums[i].flags;
	}

	if (tracee->extensions == NULL)
		return;

	LIST_FOREACH(extension, tracee->extensions, link) {
		if (extension->filtered_sysnums == NULL)
			continue;

		for (i = 0; extension->filtered_sysnums[i].value != PR_void; i++) {
			Sysnum sysnum = extension->filtered_sysnums[i].value;
			if ((unsigned int) sysnum < PR_NB_SYSNUM)
				filtered_flags[sysnum] |= extension->filtered_sysnums[i].flags;
		}
	}
}

int filtered_sysnum_flags(Sysnum sysnum)
{
	if ((unsigned int) sysnum >= PR_NB_SYSNUM)
		return 0;
	return filtered_flags[sysnum];
}

#else

#include "syscall/seccomp.h"
#include "tracee/tracee.h"
#include "attribute.h"

int enable_syscall_filtering(const Tracee *tracee UNUSED)
{
	return 0;
}

void remember_filtered_sysnums(const Tracee *tracee UNUSED)
{
}

int filtered_sysnum_flags(Sysnum sysnum UNUSED)
{
	return 0;
}

#endif /* defined(HAVE_SECCOMP_FILTER) */
