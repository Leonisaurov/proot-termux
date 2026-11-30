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

#ifndef EXTENSION_H
#define EXTENSION_H

#include <sys/queue.h> /* LIST_, */
#include <stdint.h>    /* intptr_t, */
#include <stdbool.h>
#include <sys/stat.h>  /* struct stat, */
#include <netinet/in.h> /* uint16_t, */

#include "tracee/tracee.h"
#include "syscall/seccomp.h"

typedef struct {
	uint16_t host_port;
	uint16_t container_port;
} PortMapping;

typedef struct {
	PortMapping mappings[64];
	int count;
	bool auto_redirect;
} PortSwitchConfig;

/* List of possible events.  */
typedef enum {
	/* A guest path passed as an argument of the current syscall
	 * is about to be translated: "(char *) data1" is the base for
	 * "(char *) data2" -- the guest path -- if this latter is
	 * relative.  If the extension returns > 0, then PRoot skips
	 * its own handling.  If the extension returns < 0, then PRoot
	 * reports this errno as-is.  */
	GUEST_PATH,

	/* A canonicalized host path is being accessed during the
	 * translation of a guest path: "(char *) data1" is the
	 * canonicalized host path and "(const HostPathAccess *) data2"
	 * tells whether it is the last iteration and what lstat(2)
	 * reported for it.  Note that several host paths are accessed
	 * for a given guest path since PRoot has to walk along all
	 * parent directories and symlinks in order to translate it.
	 * If the extension returns < 0, then PRoot reports this errno
	 * as-is.  */
	HOST_PATH,

	/* A symbolic link is being dereferenced during the translation
	 * of a guest path: "(const char *) data1" is the host path of
	 * this link and "(char *) data2" is its content, as read from
	 * the host -- PATH_MAX bytes the extension can substitute.
	 * Several links can be dereferenced for a given guest path;
	 * extensions are notified in the order PRoot follows them.  If
	 * the extension returns < 0, then PRoot reports this errno
	 * as-is.  */
	SYMLINK_DEREFERENCED,

	/* The canonicalization succeed: "(char *) data1" is the
	 * translated path from the host point-of-view.  It can be
	 * substituted by the extension.  If the extension returns <
	 * 0, then PRoot reports this errno as-is.  */
	TRANSLATED_PATH,

	/* The tracee enters a syscall, and PRoot hasn't do anything
	 * yet.  If the extension returns > 0, then PRoot skips its
	 * own handling.  If the extension returns < 0, then PRoot
	 * cancels the syscall and reports this errno to the
	 * tracee.  */
	SYSCALL_ENTER_START,

	/* The tracee enters a syscall, and PRoot has already handled
	 * it: "(int) data1" is the current status, it is < 0 when
	 * something went wrong.  If the extension returns < 0, then
	 * PRoot cancels the syscall and reports this errno to the
	 * tracee.  */
	SYSCALL_ENTER_END,	/* Called after syscall enter phase */

	/* The tracee exits a syscall, and PRoot hasn't do anything
	 * yet.  If the extension returns > 0, then PRoot skips its
	 * own handling.  If the extension returns < 0, then PRoot
	 * reports this errno to the tracee.  */
	SYSCALL_EXIT_START,

	/* The tracee exits a syscall, and PRoot has already handled
	 * it.  If the extension returns < 0, then PRoot reports this
	 * errno to the tracee.  */
	SYSCALL_EXIT_END,	/* Called after syscall exit phase */

	/* The tracee is stopped either because of a syscall or a
	 * signal: "(int) data1" is its new status as reported by
	 * waitpid(2).  If the extension returns != 0, then PRoot
	 * skips its own handling.  */
	NEW_STATUS,

	/* Ask how this extension is inheritable: "(Tracee *) data1"
	 * is the child tracee and "(bool) data2" is the clone(2)
	 * flags (CLONE_RECONF for sub-reconfiguration).  The meaning
	 * of the returned value is:
	 *
	 *   < 0 : not inheritable
	 *  == 0 : inheritable + shared configuration.
	 *   > 0 : inheritable + call INHERIT_CHILD.  */
	INHERIT_PARENT,

	/* Control the inheritance: "(Extension *) data1" is the
	 * extension of the parent and "(word_t) data2" is the clone(2)
	 * flags (CLONE_RECONF for sub-reconfiguration).  For instance
	 * the extension for the child could use a configuration
	 * different from the parent's configuration.  */
	INHERIT_CHILD,

	/* The tracee enters a "chained" syscall, that is, an
	 * unrequested syscall inserted by PRoot after an actual
	 * syscall.  If the extension returns < 0, then PRoot cancels
	 * the syscall and reports this errno to the tracee.  */
	SYSCALL_CHAINED_ENTER,

	/* The tracee exists a "chained" syscall, that is, an
	 * unrequested syscall inserted by PRoot after an actual
	 * syscall.  */
	SYSCALL_CHAINED_EXIT,

	/* Initialize the extension: "(const char *) data1" is its
	 * argument that was passed to the command-line interface.  If
	 * the extension returns < 0, then PRoot removed it.  */
	INITIALIZATION,		/* Called once when extension is first loaded */

	/* The extension is not attached to its tracee anymore
	 * (destructor).  */
	REMOVED,		/* Called when extension is being torn down */

	/* Print the current configuration of the extension.  See
	 * print_config() as an example.  */
	PRINT_CONFIG,		/* Called to print extension configuration */

	/* Print the usage of the extension: "(bool) data1" is true
	 * for a detailed usage.  See print_usage() as an example.  */
	PRINT_USAGE,		/* Called to print extension usage info */

	/* A SIGSYS has occurred and we are going to see if any of the
	 * extensions wants to handle it for us.  */
	SIGSYS_OCC,

	/* link2symlink notifies other extensions when it is moving
	 * a file.  */
	LINK2SYMLINK_RENAME,

	/* link2symlink notifies other extensions when it is unlinking
	 * a file.  */
	LINK2SYMLINK_UNLINK,

	/* statx() syscall was used by tracee and is being replaced by
	 * proot.  data1 argument contains pointer to statx_syscall_state
	 * struct defined in tracee/statx.h.  */
	STATX_SYSCALL,

	/* The tracee has read "/proc/<PID>/fd/<FD>" and PRoot is about to
	 * report the host path.  link2symlink may substitute the name used
	 * by the tracee for files hidden in its private directory. */
	READLINK_PROC_FD,

	/* The tracee has executed a program and PRoot is about to remember
	 * the value reported by "/proc/<PID>/exe": "(struct
	 * execve_proc_exe_state *) data1" -- defined in execve/execve.h --
	 * holds the executable's host path and the guest path PRoot will
	 * report.  An extension may replace the guest path when the host path
	 * names internal storage rather than the path the tracee executed.  */
	EXECVE_PROC_EXE,
} ExtensionEvent;

#define CLONE_RECONF ((word_t) -1)

/* Data of the HOST_PATH event.  */
typedef struct {
	/* Whether this host path is the last one of the translation.  */
	bool is_final;

	/* What lstat(2) reported for this host path, or NULL if it
	 * failed or wasn't called.  */
	const struct stat *lstat;
} HostPathAccess;

struct extension;
typedef struct extensions Extensions;
typedef int (*extension_callback_t)(struct extension *extension, ExtensionEvent event,
				intptr_t data1, intptr_t data2);

typedef struct extension {
	/* Function to be called when any event occured.  */
	extension_callback_t callback;

	/* Owning list head, used to invalidate the optional lookup cache during
	 * talloc destruction. */
	Extensions *owner;

	/* A chunk of memory allocated by any talloc functions.
	 * Mainly useful to store a configuration.  */
	TALLOC_CTX *config;

	/* List of sysnum handled by this extension.  */
	const FilteredSysnum *filtered_sysnums;

	/* Link to the next and previous extensions.  Note the order
	 * is *never* garantee.  */
	LIST_ENTRY(extension) link;
} Extension;

/*
 * The list is normally only a handful of entries, but several extensions
 * are queried from syscall hot paths.  Keep their optional lookup cache in
 * the lazily allocated list head instead of in Tracee: inactive capabilities
 * therefore consume no per-tracee storage.
 */
struct extensions {
	struct extension *lh_first;
	struct extension *net_policy;
	struct extension *proc_isolation;
	struct extension *virtual_net;
	struct extension *resource_limit;
	struct extension *fake_id0;
};

extern int initialize_extension(Tracee *tracee, extension_callback_t callback, const char *cli);
extern void inherit_extensions(Tracee *child, Tracee *parent, word_t clone_flags);
extern Extension *get_extension(Tracee *tracee, extension_callback_t callback);

/**
 * Notify all extensions of @tracee that the given @event occured.
 * See ExtensionEvent for the meaning of @data1 and @data2.
 *
 * Extensions are notified in registration order (the order they
 * appear on the linked list).  If any extension returns non-zero,
 * notification stops and that value is returned immediately (early
 * exit).  Returns 0 if all extensions handled the event.
 */
static inline int notify_extensions(Tracee *tracee, ExtensionEvent event,
				intptr_t data1, intptr_t data2)
{
	Extension *extension;

	if (tracee->extensions == NULL)
		return 0;

	LIST_FOREACH(extension, tracee->extensions, link) {
		int status = extension->callback(extension, event, data1, data2);
		if (status != 0)
			return status;
	}

	return 0;
}

/* Built-in extensions.  */
extern int kompat_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int fake_id0_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
/* C7: --fake-permissions flag accessors */
extern int fake_id0_fake_permissions_enabled(void);
extern void fake_id0_set_fake_permissions(int enabled);
extern int hidden_files_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int port_switch_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int net_policy_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int link2symlink_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int fix_symlink_size_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int sysvipc_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
#if defined(__ANDROID__) || defined(__BIONIC__)
extern int ashmem_memfd_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
#endif /* defined(__ANDROID__) || defined(__BIONIC__) */
extern int mountinfo_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int vnp_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int hpc_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);
extern int rlimit_callback(Extension *extension, ExtensionEvent event, intptr_t d1, intptr_t d2);

#endif /* EXTENSION_H */
