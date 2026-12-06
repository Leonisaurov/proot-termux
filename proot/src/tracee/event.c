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

#include <sched.h>      /* CLONE_*,  */
#include <sys/types.h>  /* pid_t, */
#include <sys/ptrace.h> /* ptrace(1), PTRACE_*, */
#include <sys/types.h>  /* waitpid(2), */
#include <sys/wait.h>   /* waitpid(2), */
#include <sys/utsname.h> /* uname(2), */
#include <signal.h>     /* SYS_SECCOMP, */
#include <unistd.h>     /* fork(2), chdir(2), getpid(2), */
#include <string.h>     /* strcmp(3), */
#include <errno.h>      /* errno(3), */
#include <stdbool.h>    /* bool, true, false, */
#include <assert.h>     /* assert(3), */
#include <stdlib.h>     /* atexit(3), getenv(3), */
#include <talloc.h>     /* talloc_*, */
#include <inttypes.h>   /* PRI*, */

#include "tracee/event.h"
#include "tracee/seccomp.h"
#include "tracee/mem.h"
#include "cli/note.h"
#include "path/path.h"
#include "path/binding.h"
#include "syscall/syscall.h"
#include "syscall/seccomp.h"
#include "syscall/pipe_shadow.h"
#include "ptrace/wait.h"
#include "extension/extension.h"
#include "execve/elf.h"

#include <sys/signalfd.h>
#include <poll.h>

#include "supervise/supervise.h"

#include "attribute.h"
#include "compat.h"

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif

static bool seccomp_after_ptrace_enter = false;
static bool seccomp_ptrace_event_supported = false;

static bool is_execve_event(int status)
{
	return WIFSTOPPED(status)
	    && WSTOPSIG(status) == SIGTRAP
	    && ((unsigned int) status >> 16) == PTRACE_EVENT_EXEC;
}

static Tracee *normalize_execve_tracee(Tracee *tracee, int status,
				       Tracee **root_tracee)
{
	Tracee *leader;

	if (!is_execve_event(status))
		return tracee;

	leader = tracee;
	tracee = get_execve_tracee(leader);
	if (root_tracee != NULL && *root_tracee == leader)
		*root_tracee = tracee;
	return tracee;
}

/**
 * Return true if the running kernel is new enough to generate
 * PTRACE_EVENT_SECCOMP stops (requires Linux >= 3.5).  Old Android
 * kernels (e.g. 3.1.x nougat) backport SECCOMP_MODE_FILTER but
 * silently accept PTRACE_O_TRACESECCOMP option bits without actually
 * implementing the event, so we can't rely on PTRACE_SETOPTIONS alone.
 */
static bool kernel_supports_ptrace_event_seccomp(void)
{
	struct utsname uts;
	int major = 0, minor = 0;

	if (uname(&uts) < 0)
		return true; /* assume supported if uname fails */
	sscanf(uts.release, "%d.%d", &major, &minor);
	return (major > 3) || (major == 3 && minor >= 5);
}

/**
 * Start @tracee->exe with the given @argv[].  This function
 * returns -errno if an error occurred, otherwise 0.
 */
int launch_process(Tracee *tracee, char *const argv[])
{
	char *const default_argv[] = { "-sh", NULL };
	long status;
	pid_t pid;

	/* Set pokedata workaround stub addr if needed. */
	mem_prepare_before_first_execve(tracee);

	/* Warn about open file descriptors. They won't be
	 * translated until they are closed. */
	if (tracee->verbose > 0)
		list_open_fd(tracee);

	/* The child installs this filter for itself and its descendants. */
	remember_filtered_sysnums(tracee);

	pid = fork();
	switch(pid) {
	case -1:
		note(tracee, ERROR, SYSTEM, "fork()");
		return -errno;

	case 0: /* child */
		/* Declare myself as ptraceable before executing the
		 * requested program. */
		status = ptrace(PTRACE_TRACEME, 0, NULL, NULL);
		if (status < 0) {
			note(tracee, ERROR, SYSTEM, "ptrace(TRACEME)");
			return -errno;
		}

		/* Synchronize with the tracer's event loop.  Without
		 * this trick the tracer only sees the "return" from
		 * the next execve(2) so PRoot wouldn't handle the
		 * interpreter/runner.  I also verified that strace
		 * does the same thing. */
		kill(getpid(), SIGSTOP);

		/* Improve performance by using seccomp mode 2, unless
		 * this support is explicitly disabled.  */
		if (getenv("PROOT_NO_SECCOMP") == NULL)
			(void) enable_syscall_filtering(tracee);

		/* Now process is ptraced, so the current rootfs is already the
		 * guest rootfs.  Note: Valgrind can't handle execve(2) on
		 * "foreign" binaries (ENOEXEC) but can handle execvp(3) on such
		 * binaries.  */
		execvp(tracee->exe, argv[0] != NULL ? argv : default_argv);
		return -errno;

	default: /* parent */
		/* We know the pid of the first tracee now.  */
		tracee->pid = pid;
		return 0;
	}

	/* Never reached.  */
	return -ENOSYS;
}

/* Send the KILL signal to all tracees when PRoot has received a fatal
 * signal.  */
static void kill_all_tracees2(int signum, siginfo_t *siginfo UNUSED, void *ucontext UNUSED)
{
	note(NULL, WARNING, INTERNAL, "signal %d received from process %d",
		signum, siginfo->si_pid);
	kill_all_tracees();

	/* Exit immediately for system signals (segmentation fault,
	 * illegal instruction, ...), otherwise exit cleanly through
	 * the event loop.  */
	if (signum != SIGQUIT)
		_exit(EXIT_FAILURE);
}

/**
 * Helper for print_talloc_hierarchy().
 */
static void print_talloc_chunk(const void *ptr, int depth, int max_depth UNUSED,
			int is_ref, void *data UNUSED)
{
	const char *name;
	size_t count;
	size_t size;

	name = talloc_get_name(ptr);
	size = talloc_get_size(ptr);
	count = talloc_reference_count(ptr);

	if (depth == 0)
		return;

	while (depth-- > 1)
		fprintf(stderr, "\t");

	fprintf(stderr, "%-16s ", name);

	if (is_ref)
		fprintf(stderr, "-> %-8p", ptr);
	else {
		fprintf(stderr, "%-8p  %zd bytes  %zd ref'", ptr, size, count);

		if (name[0] == '$') {
			fprintf(stderr, "\t(\"%s\")", (char *)ptr);
		}
		if (name[0] == '@') {
			char **argv;
			int i;

			fprintf(stderr, "\t(");
			for (i = 0, argv = (char **)ptr; argv[i] != NULL; i++)
				fprintf(stderr, "\"%s\", ", argv[i]);
			fprintf(stderr, ")");
		}
		else if (strcmp(name, "Tracee") == 0) {
			fprintf(stderr, "\t(pid = %d, parent = %p)",
				((Tracee *)ptr)->pid, ((Tracee *)ptr)->parent);
		}
		else if (strcmp(name, "Bindings") == 0) {
			Tracee *tracee;

			tracee = TRACEE(ptr);

			if (ptr == tracee->fs->bindings.pending)
				fprintf(stderr, "\t(pending)");
			else if (ptr == tracee->fs->bindings.guest)
				fprintf(stderr, "\t(guest)");
			else if (ptr == tracee->fs->bindings.host)
				fprintf(stderr, "\t(host)");
		}
		else if (strcmp(name, "Binding") == 0) {
			Binding *binding = (Binding *)ptr;
			fprintf(stderr, "\t(%s:%s)", binding->host.path, binding->guest.path);
		}
	}

	fprintf(stderr, "\n");
}

/* Wake-up handler for the pipe shadow's SIGIO: the real work happens in
 * shadow_pipes_close_eof() at the top of the next loop iteration.  */
static void shadow_pipe_signal(int signum, siginfo_t *siginfo UNUSED, void *ucontext UNUSED)
{
	(void) signum;
}

/* Print on stderr the complete talloc hierarchy.  */
static void print_talloc_hierarchy(int signum, siginfo_t *siginfo UNUSED, void *ucontext UNUSED)
{
	switch (signum) {
	case SIGUSR1:
		talloc_report_depth_cb(NULL, 0, 100, print_talloc_chunk, NULL);
		break;

	case SIGUSR2:
		talloc_report_depth_file(NULL, 0, 100, stderr);
		break;

	default:
		break;
	}
}

static int last_exit_status = -1;

/**
 * Supervise-mode handling for a tracee that just exited.  Shared by the
 * pre-loop drain (which can reap a root tracee that exits before the
 * main loop starts, e.g. `--supervise ... /bin/true`) and the main
 * supervise loop, so the root-exit path is identical in both: answer
 * pending --exec clients, log the root exit, close the listen socket
 * and terminate the supervisor once no exec client and no live tracee
 * remains.
 *
 * @tracee must still be allocated (marked terminated but not yet freed)
 * and @ctl_fd is the event-loop local listen socket (closed here and
 * set to -1 through the pointer).  Returns true when the event loop
 * must terminate (goto done), false to keep looping.
 */
static bool supervise_handle_exited_tracee(Tracee *tracee, int wait_status, int *ctl_fd)
{
	int remaining = supervise_tracee_exited(tracee->pid, wait_status);

	if (tracee->supervise) {
		/* Root tracee exited: log it and stop accepting new
		 * --exec connections.  Stay alive only if exec clients
		 * are pending.  tracee->supervise is true only for the
		 * root tracee (new_tracee() sets it false and neither
		 * new_child() nor supervise_accept_client() copy it), so
		 * this avoids a pid comparison that could be fooled by
		 * pid recycling (MINOR 2). */
		supervise_log_exit(tracee->exe, wait_status);
		if (*ctl_fd >= 0) {
			close(*ctl_fd);
			*ctl_fd = -1;
			/* FU-3: keep supervise_fini() from double-closing
			 * the same fd. */
			supervise_set_ctl_fd_closed();
		}
	}

	/* If no more exec clients, we can shut down */
	if (remaining == 0 && *ctl_fd < 0) {
		supervise_fini();
		/* Free terminated tracees here: the top-of-loop call to
		 * free_terminated_tracees() already ran before this
		 * tracee exited, so skipping it would leak the Tracee
		 * (talloc report on null_context).  This mirrors the
		 * normal mode semantics. */
		free_terminated_tracees();
		/* FU-2: only leave the loop once every tracee has been
		 * reaped.  A guest child that the root daemonized (fork/
		 * exec inside the guest, not an --exec client) keeps its
		 * Tracee alive, and killing it via atexit(kill_all_tracees)
		 * would leak it.  When tracees remain, keep looping: the
		 * WNOHANG drain reaps them (or the next poll() blocks, so
		 * there is no busy loop) until the last one exits,
		 * mirroring the normal mode ECHILD exit semantics. */
		if (get_tracees_list_head()->lh_first == NULL)
			return true;
	}
	return false;
}

/**
 * Check if this instance of PRoot can *technically* handle @tracee.
 */
static void check_architecture(Tracee *tracee)
{
	struct utsname utsname;
	ElfHeader elf_header;
	char path[PATH_MAX];
	int status;

	if (tracee->exe == NULL)
		return;

	status = translate_path(tracee, path, AT_FDCWD, tracee->exe, false);
	if (status < 0)
		return;

	status = open_elf(path, &elf_header);
	if (status < 0)
		return;
	close(status);

	if (!IS_CLASS64(elf_header) || sizeof(word_t) == sizeof(uint64_t))
		return;

	note(tracee, ERROR, USER,
		"'%s' is a 64-bit program whereas this version of "
		"%s handles 32-bit programs only", path, tracee->tool_name);

	status = uname(&utsname);
	if (status < 0)
		return;

	if (strcmp(utsname.machine, "x86_64") != 0)
		return;
}

/**
 * Wait then handle any event from any tracee.  This function returns
 * the exit status of the last terminated program.
 */
int event_loop(Tracee *root_tracee)
{
	struct sigaction signal_action;
	long status;
	int signum;

	/* Kill all tracees when exiting.  */
	status = atexit(kill_all_tracees);
	if (status != 0)
		note(NULL, WARNING, INTERNAL, "atexit() failed");

	/* All signals are blocked when the signal handler is called.
	 * SIGINFO is used to know which process has signaled us and
	 * RESTART is used to restart waitpid(2) seamlessly.  */
	bzero(&signal_action, sizeof(signal_action));
	signal_action.sa_flags = SA_SIGINFO | SA_RESTART;
	status = sigfillset(&signal_action.sa_mask);
	if (status < 0)
		note(NULL, WARNING, SYSTEM, "sigfillset()");

	/* Handle all signals.  */
	for (signum = 0; signum < SIGRTMAX; signum++) {
		switch (signum) {
		case SIGIO:
			/* The pipe shadow sends SIGIO when a shadowed
			 * pipe becomes readable.  No SA_RESTART: the
			 * waitpid(2)/poll(2) must return EINTR so the
			 * loop can close the shadow and let a blocked
			 * writer get EPIPE.  */
			signal_action.sa_flags = SA_SIGINFO;
			signal_action.sa_sigaction = shadow_pipe_signal;
			break;

		case SIGQUIT:
		case SIGILL:
		case SIGABRT:
		case SIGFPE:
		case SIGSEGV:
			/* Kill all tracees on abnormal termination
			 * signals.  This ensures no process is left
			 * untraced.  */
			signal_action.sa_sigaction = kill_all_tracees2;
			break;

		case SIGUSR1:
		case SIGUSR2:
			/* Print on stderr the complete talloc
			 * hierarchy, useful for debug purpose.  */
			signal_action.sa_sigaction = print_talloc_hierarchy;
			break;

		case SIGCHLD:
		case SIGCONT:
		case SIGSTOP:
		case SIGTSTP:
		case SIGTTIN:
		case SIGTTOU:
			/* The default action is OK for these signals,
			 * they are related to tty and job control.  */
			continue;

		default:
			/* Ignore all other signals, including
			 * terminating ones (^C for instance). */
			signal_action.sa_sigaction = (void *)SIG_IGN;
			break;
		}

		status = sigaction(signum, &signal_action, NULL);
		if (status < 0 && errno != EINVAL)
			note(NULL, WARNING, SYSTEM, "sigaction(%d)", signum);
	}

	/* Check if supervise mode is on.
	 * Note: we use the root_tracee passed from main(), not get_tracee(NULL, 0, true),
	 * because after launch_process() the tracee's PID changes to the child's PID,
	 * so a pid=0 lookup would create a new tracee without the supervise flag. */
	bool supervise = (root_tracee != NULL && root_tracee->supervise);

	int ctl_fd = -1;
	int sig_fd = -1;

	if (supervise) {
		/* Initialize supervisor: signalfd + abstract listen socket */
		if (supervise_init(&ctl_fd, &sig_fd, root_tracee->verbose) < 0) {
			supervise = false;
			note(NULL, WARNING, INTERNAL,
			     "supervise: init failed, falling back to normal mode");
		}
	}

	/* Drain pre-existing tracee events lost before signalfd creation.
	 * The initial fork() from launch_process() may have delivered
	 * SIGCHLD before signalfd was set up; WNOHANG catches it. */
	{
		int _ws;
		pid_t _pid;
		while ((_pid = waitpid(-1, &_ws, WNOHANG | __WALL)) > 0) {
			Tracee *tracee = get_tracee(NULL, _pid, false);
			if (tracee == NULL)
				continue;
			tracee = normalize_execve_tracee(tracee, _ws, &root_tracee);
			tracee->running = false;
			(void) handle_tracee_event(tracee, _ws);
			/* MAJOR: if the root tracee exits here (it can, e.g.
			 * `--supervise ... /bin/true`), handle it now.  The
			 * free_terminated_tracees() at the top of the main
			 * loop would otherwise free root_tracee while ctl_fd
			 * stays open, leaving a dangling root_tracee for
			 * supervise_accept_client() and an immortal poll().
			 * The shared helper closes ctl_fd and shuts the
			 * supervisor down when no client is pending. */
			if (tracee->terminated) {
				if (supervise && supervise_handle_exited_tracee(tracee, _ws, &ctl_fd))
					goto done;
				continue;
			}
			(void) restart_tracee(tracee, 0);
		}
	}

	while (1) {
		int tracee_status;
		Tracee *tracee;
		int signal;
		pid_t pid;

		/* This is the only safe place to free tracees.  */
		free_terminated_tracees();

		/* Close shadow pipe read ends whose last writer exited.  */
		shadow_pipes_close_eof();

		if (supervise) {
			/* ---------------------------------------------------------
			 * SUPERVISE MODE: poll-based event loop
			 *
			 * Uses signalfd for SIGCHLD + abstract socket for --exec.
			 * Process tracee events in a non-blocking WNOHANG loop.
			 * Behaviour is IDENTICAL to normal mode for tracee events.
			 * --------------------------------------------------------- */
			struct pollfd fds[2];
			int nfds = 0;
			int poll_ret;

			/* fds[0]: signalfd for SIGCHLD */
			fds[0].fd     = sig_fd;
			fds[0].events = POLLIN;
			nfds = 1;

			/* fds[1]: control socket for --exec */
			if (ctl_fd >= 0) {
				fds[1].fd     = ctl_fd;
				fds[1].events = POLLIN;
				nfds = 2;
			}

			poll_ret = poll(fds, nfds, -1);
			if (poll_ret < 0) {
				if (errno == EINTR)
					continue;
				/* FU-4: poll() failed for a real reason (EBADF, ENOMEM,
				 * ...): the supervisor cannot recover, so leave nothing
				 * on the talloc null_context.  The tracees may not all
				 * be terminated yet, so kill them, mark them terminated
				 * and free them before exiting (supervise_fini() below
				 * closes the remaining fds). */
				kill_all_tracees();
				{
					Tracee *ptracee;
					Tracee *ptracee_next;
					for (ptracee = get_tracees_list_head()->lh_first;
					     ptracee != NULL; ptracee = ptracee_next) {
						ptracee_next = ptracee->link.le_next;
						ptracee->terminated = true;
						TALLOC_FREE(ptracee);
					}
				}
				break;
			}

			/* --- Handle SIGCHLD (tracee events) --- */
			if (fds[0].revents & POLLIN) {
				struct signalfd_siginfo fdsi;
				int wait_status;

				/* Consume the signal */
				if (read(sig_fd, &fdsi, sizeof(fdsi)) != sizeof(fdsi))
					continue;

				/* Process all terminated tracees in non-blocking loop.
				 * This mirrors the normal mode behaviour exactly, but
				 * uses WNOHANG to avoid blocking the poll loop. */
				while (1) {
					pid = waitpid(-1, &wait_status, WNOHANG | __WALL);
					if (pid <= 0)
						break;

					/* Get information about this tracee. */
					tracee = get_tracee(NULL, pid, true);
					assert(tracee != NULL);
					tracee = normalize_execve_tracee(tracee, wait_status, &root_tracee);
					tracee->running = false;

					status = notify_extensions(tracee, NEW_STATUS, wait_status, 0);
					if (status != 0)
						continue;

					if (tracee->as_ptracee.ptracer != NULL) {
						bool keep_stopped = handle_ptracee_event(tracee, wait_status);
						if (keep_stopped)
							continue;
					}

					signal = handle_tracee_event(tracee, wait_status);
					(void) restart_tracee(tracee, signal);

				/* If a tracee exited, notify the supervisor.
				 * Shared exit handling with the pre-loop drain:
				 * answer --exec clients, log the root exit, close
				 * ctl_fd and shut down when appropriate. */
				if (WIFEXITED(wait_status) || WIFSIGNALED(wait_status)) {
					if (supervise_handle_exited_tracee(tracee, wait_status, &ctl_fd))
						goto done;
				}
				}
			}

			/* --- Handle new --exec connection --- */
			if (ctl_fd >= 0 && nfds > 1 && (fds[1].revents & POLLIN)) {
				supervise_accept_client(ctl_fd, root_tracee);
			}
		} else {
			/* ---------------------------------------------------------
			 * NORMAL MODE: original blocking waitpid loop
			 * This is EXACTLY the original code path.
			 * --------------------------------------------------------- */
			pid = waitpid(-1, &tracee_status, __WALL);
			if (pid < 0) {
				/* SIGIO from a shadowed pipe: iterate so
				 * shadow_pipes_close_eof() can release it. */
				if (errno == EINTR)
					continue;
				if (errno != ECHILD) {
					note(NULL, ERROR, SYSTEM, "waitpid()");
					return EXIT_FAILURE;
				}
				break;
			}

			/* Get information about this tracee. */
			tracee = get_tracee(NULL, pid, true);
			assert(tracee != NULL);
			tracee = normalize_execve_tracee(tracee, tracee_status, &root_tracee);

			tracee->running = false;

			status = notify_extensions(tracee, NEW_STATUS, tracee_status, 0);
			if (status != 0)
				continue;

			if (tracee->as_ptracee.ptracer != NULL) {
				bool keep_stopped = handle_ptracee_event(tracee, tracee_status);
				if (keep_stopped)
					continue;
			}

			signal = handle_tracee_event(tracee, tracee_status);
			(void) restart_tracee(tracee, signal);
		}
	}

	/* Normal mode exit (or supervise with no clients) */
	if (supervise)
		supervise_fini();

done:
	return last_exit_status;
}

/**
 * Handle the current event (@tracee_status) of the given @tracee.
 * This function returns the "computed" signal that should be used to
 * restart the given @tracee.
 */
int handle_tracee_event(Tracee *tracee, int tracee_status)
{
	static bool seccomp_detected = false;
	static bool seccomp_after_ptrace_enter_checked = false;
	long status;
	int signal;
	bool sysexit_necessary;

	if (!seccomp_after_ptrace_enter_checked) {
		seccomp_after_ptrace_enter = getenv("PROOT_ASSUME_NEW_SECCOMP") != NULL;
		seccomp_after_ptrace_enter_checked = true;
	}

	/* When seccomp is enabled, all events are restarted in
	 * non-stop mode, but this default choice could be overwritten
	 * later if necessary.  The check against "sysexit_pending"
	 * ensures PTRACE_SYSCALL (used to hit the exit stage under
	 * seccomp) is not cleared due to an event that would happen
	 * before the exit stage, eg. PTRACE_EVENT_EXEC for the exit
	 * stage of execve(2).  */
	sysexit_necessary = tracee->sysexit_pending
				|| tracee->chain.syscalls != NULL
				|| tracee->restore_original_regs_after_seccomp_event;
	/* Don't overwrite restart_how if it is explicitly set
	 * elsewhere, i.e in the ptrace emulation when single
	 * stepping.  */
	if (tracee->restart_how == 0) {
		if (tracee->seccomp == ENABLED && !sysexit_necessary)
			tracee->restart_how = PTRACE_CONT;
		else
			tracee->restart_how = PTRACE_SYSCALL;
	}

	/* Not a signal-stop by default.  */
	signal = 0;

	if (WIFEXITED(tracee_status)) {
		last_exit_status = WEXITSTATUS(tracee_status);
		VERBOSE(tracee, 1,
			"vpid %" PRIu64 ": exited with status %d",
			tracee->vpid, last_exit_status);
		terminate_tracee(tracee);
	}
	else if (WIFSIGNALED(tracee_status)) {
		check_architecture(tracee);
		VERBOSE(tracee, (int) (tracee->vpid != 1),
			"vpid %" PRIu64 ": terminated with signal %d",
			tracee->vpid, WTERMSIG(tracee_status));
		/* Report a signal that killed the program PRoot was asked to
		 * run like shells do.  Deaths of child jobs are not failures,
		 * and signals PRoot sent while shutting down tracees must not
		 * replace the status already chosen. */
		if (tracee->vpid == 1 && !were_all_tracees_killed())
			last_exit_status = 128 + WTERMSIG(tracee_status);
		terminate_tracee(tracee);
	}
	else if (WIFSTOPPED(tracee_status)) {
		/* Don't use WSTOPSIG() to extract the signal
		 * since it clears the PTRACE_EVENT_* bits. */
		signal = (tracee_status & 0xfff00) >> 8;

		switch (signal) {

		case SIGTRAP: {
			const unsigned long default_ptrace_options = (
				PTRACE_O_TRACESYSGOOD	|
				PTRACE_O_TRACEFORK	|
				PTRACE_O_TRACEVFORK	|
				PTRACE_O_TRACEVFORKDONE	|
				PTRACE_O_TRACEEXEC	|
				PTRACE_O_TRACECLONE	|
				PTRACE_O_TRACEEXIT);

			/* Distinguish some events from others and
			 * automatically trace each new process with
			 * the same options.
			 *
			 * Note that only the first bare SIGTRAP is
			 * related to the tracing loop, others SIGTRAP
			 * carry tracing information because of
			 * TRACE*FORK/CLONE/EXEC.  */
			if (tracee->ptrace_options_set)
				break;  /* Deliver this signal as-is.  */

			tracee->ptrace_options_set = true;

			/* Try to enable seccomp mode 2...  */
			status = ptrace(PTRACE_SETOPTIONS, tracee->pid, NULL,
					default_ptrace_options | PTRACE_O_TRACESECCOMP);
			if (status < 0) {
				/* ... otherwise use default options only.  */
				status = ptrace(PTRACE_SETOPTIONS, tracee->pid, NULL,
						default_ptrace_options);
				if (status < 0) {
					note(tracee, ERROR, SYSTEM, "ptrace(PTRACE_SETOPTIONS)");
					exit(EXIT_FAILURE);
				}
				/* Without PTRACE_O_TRACESECCOMP, a seccomp filter
				 * installed by the tracee that returns
				 * SECCOMP_RET_TRACE would silently return -ENOSYS
				 * for filtered syscalls instead of generating a
				 * ptrace event.  Record this so the prctl handler
				 * can refuse PR_SET_SECCOMP, SECCOMP_MODE_FILTER
				 * from the tracee to keep proot's syscall
				 * interception working.  */
				seccomp_ptrace_event_supported = false;
			} else {
				/* PTRACE_SETOPTIONS succeeded, but some old
				 * Android kernels (e.g. 3.1.x nougat) silently
				 * accept unknown option bits without implementing
				 * them.  Cross-check with the kernel version:
				 * PTRACE_EVENT_SECCOMP requires Linux >= 3.5.  */
				seccomp_ptrace_event_supported =
					kernel_supports_ptrace_event_seccomp();
			}
		}
			/* Fall through. */
		case SIGTRAP | 0x80:
			signal = 0;

			/* This tracee got signaled then freed during the
			   sysenter stage but the kernel reports the sysexit
			   stage; just discard this spurious tracee/event.  */
			if (tracee->exe == NULL) {
				tracee->restart_how = PTRACE_CONT;
				return 0;
			}

			switch (tracee->seccomp) {
			case ENABLED:
				if (IS_IN_SYSENTER(tracee)) {
					/* sysenter: ensure the sysexit
					 * stage will be hit under seccomp.  */
					tracee->restart_how = PTRACE_SYSCALL;
					tracee->sysexit_pending = true;
				}
				else {
					/* sysexit: the next sysenter
					 * will be notified by seccomp.  */
					tracee->restart_how = PTRACE_CONT;
					tracee->sysexit_pending = false;
				}
				/* Fall through.  */
			case DISABLED:
				if (!tracee->seccomp_already_handled_enter)
				{
					bool was_sysenter = IS_IN_SYSENTER(tracee);

					translate_syscall(tracee);

					/* The exit of a fork-like syscall whose
					 * event didn't name the new child: its
					 * result does (see new_child()).  */
					if (!was_sysenter && tracee->pending_child)
						resolve_pending_child(tracee);

					/* In case we've changed on enter sysnum to PR_void,
					 * the outer seccomp policy may check the syscall
					 * after our change and raise SIGSYS on the avoider
					 * syscall.  Set the tracee flag so that SIGSYS is
					 * recognized as ours and swallowed, instead of being
					 * dispatched by handle_seccomp_event() as if the
					 * guest's original syscall had been blocked - that
					 * would replay sysenter side effects (e.g. the
					 * link2symlink emulation of link(2), whose second
					 * run fails with EEXIST).
					 *
					 * This must not depend on seccomp_after_ptrace_enter:
					 * that flag is only auto-detected on a
					 * PTRACE_EVENT_SECCOMP stop, which never happens on
					 * kernels lacking PTRACE_O_TRACESECCOMP even when
					 * they do evaluate seccomp after the ptrace enter
					 * stop (e.g. Samsung 3.4.x Android backports).
					 *
					 * If the avoider syscall is instead allowed to
					 * execute, a genuine sysexit stop arrives and the
					 * flag is cleared below, so a subsequent unrelated
					 * SIGSYS (delivered before any sysenter stop on old
					 * syscall-order kernels) is not wrongly swallowed.  */
					if (was_sysenter) {
						tracee->skip_next_seccomp_signal =
								(get_sysnum(tracee, CURRENT) == PR_void);
					}
					else {
						tracee->skip_next_seccomp_signal = false;
					}

					/* Redeliver signal suppressed during
					 * syscall chain once it's finished.  */
					if (tracee->chain.suppressed_signal && tracee->chain.syscalls == NULL && !tracee->restore_original_regs_after_seccomp_event) {
						signal = tracee->chain.suppressed_signal;
						tracee->chain.suppressed_signal = 0;
						VERBOSE(tracee, 6, "vpid %" PRIu64 ": redelivering suppressed signal %d", tracee->vpid, signal);
					}
				}
				else {
					VERBOSE(tracee, 6, "skipping SIGTRAP for already handled sysenter");
					assert(!IS_IN_SYSENTER(tracee));
					assert(!seccomp_after_ptrace_enter);
					tracee->seccomp_already_handled_enter = false;
					tracee->restart_how = PTRACE_SYSCALL;
				}

				/* This syscall has disabled seccomp.  */
				if (tracee->seccomp == DISABLING) {
					tracee->restart_how = PTRACE_SYSCALL;
					tracee->seccomp = DISABLED;
				}

				break;

			case DISABLING:
				/* Seccomp was disabled by the
				 * previous syscall, but its sysenter
				 * stage was already handled.  */
				tracee->seccomp = DISABLED;
				if (IS_IN_SYSENTER(tracee))
					tracee->status = 1;
				break;
			}
			break;

		case SIGTRAP | PTRACE_EVENT_SECCOMP2 << 8:
		case SIGTRAP | PTRACE_EVENT_SECCOMP << 8: {
			int flags;

			signal = 0;

			/* A cancelled syscall does not produce the sysenter stop
			 * that old-kernel seccomp ordering would otherwise make us
			 * swallow as an already handled entry. */
			if (tracee->voided_syscall_cancelled)
				tracee->seccomp_already_handled_enter = false;

			if (!seccomp_detected) {
				tracee->seccomp = ENABLED;
				seccomp_detected = true;
				seccomp_after_ptrace_enter = !IS_IN_SYSENTER(tracee);
				VERBOSE(tracee, 1, "ptrace acceleration (seccomp mode 2, %s syscall order) enabled",
						seccomp_after_ptrace_enter ? "new" : "old");
			}

			tracee->skip_next_seccomp_signal = false;

			/* If kernel triggered seccomp event after we handled
			 * syscall enter, skip this event and continue as it didn't happen */
			if (seccomp_after_ptrace_enter && !IS_IN_SYSENTER(tracee))
			{
				tracee->restart_how = tracee->last_restart_how;
				VERBOSE(tracee, 6, "skipping PTRACE_EVENT_SECCOMP for already handled sysenter");

				/* "!IS_IN_SYSENTER(tracee)" in condition above means we have pending sysexit,
				 * so requesting to not be notified about it makes no sense */
				assert(tracee->restart_how != PTRACE_CONT);
				break;
			}

			assert(IS_IN_SYSENTER(tracee));

			/* Use the common ptrace flow if seccomp was
			 * explicitely disabled for this tracee.  */
			if (tracee->seccomp != ENABLED)
				break;

			/* The registers identify the syscall and provide the
			 * flags PRoot associated with it. Fetch once and let
			 * translate_syscall() reuse the same snapshot. */
			status = fetch_regs(tracee);
			if (status < 0)
				break;
			tracee->regs_fetched_at_stop = true;
			flags = filtered_sysnum_flags(get_sysnum(tracee, CURRENT));

			/* Use the common ptrace flow when
			 * sysexit has to be handled.  */
			if ((flags & FILTER_SYSEXIT) != 0 || sysexit_necessary) {
				if (seccomp_after_ptrace_enter) {
					tracee->restart_how = PTRACE_SYSCALL;
					translate_syscall(tracee);
				}
				tracee->restart_how = PTRACE_SYSCALL;
				break;
			}

			/* Otherwise, handle the sysenter
			 * stage right now.  */
			tracee->restart_how = PTRACE_CONT;
			translate_syscall(tracee);

			/* Sysenter handler may have requested sysexit
			 * interception by setting sysexit_pending.  */
			if (tracee->sysexit_pending)
				tracee->restart_how = PTRACE_SYSCALL;

			/* This syscall has disabled seccomp, so move
			 * the ptrace flow back to the common path to
			 * ensure its sysexit will be handled.  */
			if (tracee->seccomp == DISABLING)
				tracee->restart_how = PTRACE_SYSCALL;

			if (!seccomp_after_ptrace_enter && tracee->restart_how == PTRACE_SYSCALL
			    && !tracee->voided_syscall_cancelled)
				tracee->seccomp_already_handled_enter = true;
			break;
		}

		case SIGTRAP | PTRACE_EVENT_VFORK << 8:
			signal = 0;
			(void) new_child(tracee, CLONE_VFORK);
			break;

		case SIGTRAP | PTRACE_EVENT_FORK  << 8:
		case SIGTRAP | PTRACE_EVENT_CLONE << 8:
			signal = 0;
			(void) new_child(tracee, 0);
			break;

		case SIGTRAP | PTRACE_EVENT_VFORK_DONE << 8:
		case SIGTRAP | PTRACE_EVENT_EXEC  << 8:
		case SIGTRAP | PTRACE_EVENT_EXIT  << 8:
			signal = 0;
			if (tracee->last_restart_how) {
				tracee->restart_how = tracee->last_restart_how;
			}
			break;

		case SIGSTOP:
			/* The parent's fork event may arrive before or after
			 * this first stop. The flag makes this a no-op unless
			 * seccomp emulation rewrote the child's fork registers. */
			restore_child_regs_after_seccomp(tracee);

			/* Stop this tracee until PRoot has received
			 * the EVENT_*FORK|CLONE notification.  */
			if (tracee->exe == NULL) {
				tracee->sigstop = SIGSTOP_PENDING;
				signal = -1;

				/* Unless that notification came without
				 * the child's PID and its parent can't go
				 * on before the child has run (see
				 * new_child()).  */
				adopt_held_children();
			}

			/* For each tracee, the first SIGSTOP
			 * is only used to notify the tracer.  */
			if (tracee->sigstop == SIGSTOP_IGNORED) {
				tracee->sigstop = SIGSTOP_ALLOWED;
				signal = 0;
			}
			break;

		case SIGSYS: {
			siginfo_t siginfo = {};
			ptrace(PTRACE_GETSIGINFO, tracee->pid, NULL, &siginfo);
			if (siginfo.si_code == SYS_SECCOMP) {
				/* SECCOMP_RET_TRAP cancels the syscall and can skip the
				 * sysenter stop on old syscall-order kernels. */
				tracee->seccomp_already_handled_enter = false;
				/* Signal cannot happen when we're inside syscall,
				 * tracee would have to exit from syscall first.
				 * Execute exit handler now if seccomp triggered sysexit skip.  */
				if (!IS_IN_SYSENTER(tracee)) {
					VERBOSE(tracee, 1, "Handling syscall exit from SIGSYS");
					translate_syscall(tracee);
					/* The synthesized sysexit above runs the regular
					 * sysexit handlers; for fully-emulated calls (e.g.
					 * setresgid) those poke SYSARG_RESULT.  On ARM/ARM64
					 * SYSARG_RESULT and SYSARG_1 are the same register, so
					 * the blocked syscall's first argument is now clobbered
					 * with the faked result.  Tell handle_seccomp_event to
					 * restore it from the entry snapshot.  */
					tracee->restore_sysarg1_after_sigsys = true;
				}

				/* A SIGSYS on the avoider syscall can only be the
				 * outer seccomp policy trapping a syscall PRoot
				 * itself voided at sysenter (e.g. the link2symlink
				 * emulation of link(2), or a failed path
				 * translation).  Its result was already faked, so
				 * the signal must be swallowed no matter which
				 * syscall order was detected: dispatching it via
				 * handle_seccomp_event() would replay the original
				 * syscall's sysenter side effects (dpkg's
				 * "status-old: File exists") or clobber the faked
				 * result with -ENOSYS.  Do not gate this on
				 * seccomp_after_ptrace_enter: that flag stays false
				 * on kernels lacking PTRACE_O_TRACESECCOMP (e.g.
				 * Samsung 3.4.x Android backports) even when they
				 * do evaluate seccomp after the ptrace enter stop.  */
				if (tracee->skip_next_seccomp_signal || siginfo.si_syscall == (int) SYSCALL_AVOIDER) {
					VERBOSE(tracee, 4, "suppressed SIGSYS after void syscall");
					tracee->skip_next_seccomp_signal = false;
					tracee->restore_sysarg1_after_sigsys = false;
					signal = 0;
				} else {
					signal = handle_seccomp_event(tracee);
				}
			} else {
				VERBOSE(tracee, 1, "non-seccomp SIGSYS");
			}
			break;
		}

		default:
			/* Deliver this signal as-is,
			 * unless we're chaining syscall.  */
			if (tracee->chain.syscalls != NULL || tracee->restore_original_regs_after_seccomp_event) {
				VERBOSE(tracee, 5,
						"vpid %" PRIu64 ": suppressing signal during chain signal=%d, prev suppressed_signal=%d",
						tracee->vpid, signal, tracee->chain.suppressed_signal);
				tracee->chain.suppressed_signal = signal;
				signal = 0;
			}
			break;
		}
	}

	/* Clear the pending event, if any.  */
	tracee->as_ptracee.event4.proot.pending = false;

	return signal;
}

/**
 * Returns true if on current system SIGTRAP|0x80
 * for syscall enter is reported before SIGSYS
 * when syscall is being blocked by seccomp
 */
bool seccomp_event_happens_after_enter_sigtrap()
{
	return !seccomp_after_ptrace_enter;
}

/**
 * Return true if PTRACE_O_TRACESECCOMP is supported by the kernel,
 * i.e. the kernel will generate PTRACE_EVENT_SECCOMP stops instead of
 * silently returning -ENOSYS when a seccomp filter returns
 * SECCOMP_RET_TRACE.  When this returns false, the prctl handler
 * blocks tracee attempts to install SECCOMP_MODE_FILTER so that
 * proot's PTRACE_SYSCALL interception path remains functional.
 */
bool seccomp_ptrace_event_is_supported()
{
	return seccomp_ptrace_event_supported;
}

/**
 * Restart the given @tracee with the specified @signal.  This
 * function returns false if the tracee was not restarted (error or
 * put in the "waiting for ptracee" state), otherwise true.
 */
bool restart_tracee(Tracee *tracee, int signal)
{
	int status;

	/* Put in the "stopped"/"waiting for ptracee" state?.  */
	if (tracee->as_ptracer.wait_pid != 0 || signal == -1)
		return false;

	/* Restart the tracee and stop it at the next instruction, or
	 * at the next entry or exit of a system call. */
	assert(tracee->restart_how != 0);
	status = ptrace(tracee->restart_how, tracee->pid, NULL, signal);
	if (status < 0)
		return false; /* The process likely died in a syscall.  */

	tracee->last_restart_how = tracee->restart_how;
	tracee->restart_how = 0;
	tracee->running = true;
	tracee->regs_fetched_at_stop = false;

	return true;
}
