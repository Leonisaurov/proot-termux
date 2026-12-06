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

/*
 * Shadow pipe read ends to prevent EPIPE for child writers.
 *
 * When a tracee closes the read end of an anonymous pipe and a child
 * process still holds the write end, ptrace serialisation causes the
 * parent to close first — leaving zero readers before the child writes.
 * The child's write() then returns EPIPE, causing bash to print
 * "Broken pipe" for process substitution (`echo <(echo a)`).
 *
 * The fix: when pipe(2) or pipe2(2) returns, proot opens its own
 * reference to the read end via /proc/<pid>/fd/<fd>.  This keeps the
 * pipe alive so writers do not get EPIPE, without stopping on every
 * close(2).  We do NOT read from the shadow — the data remains in the
 * pipe buffer for any legitimate reader (diff, cat, …).  The shadow is
 * closed as soon as the pipe holds data (POLLIN) or every write end is
 * gone (POLLHUP): after the first successful write the buffered data
 * survives for later readers, and keeping the shadow beyond that turns
 * `producer | head` into an eternal block because the shadow is a
 * reader that never reads.
 */

#include <stdio.h>    /* snprintf */
#include <string.h>   /* strncmp */
#include <fcntl.h>    /* open, O_RDONLY, O_CLOEXEC */
#include <signal.h>   /* F_SETOWN, SIGIO */
#include <unistd.h>   /* readlink, close, getpid */
#include <poll.h>     /* poll, POLLHUP */
#include <stdbool.h>  /* bool */
#include <sys/types.h>

#include "syscall/pipe_shadow.h"

#define MAX_SHADOW_PIPES 32

static int shadow_fds[MAX_SHADOW_PIPES];
static int shadow_fds_initialised;
static bool shadow_active; /* latched once the first real shadow exists */

static void ensure_init(void)
{
	int i;

	if (shadow_fds_initialised)
		return;
	for (i = 0; i < MAX_SHADOW_PIPES; i++)
		shadow_fds[i] = -1;
	shadow_fds_initialised = 1;
}

void shadow_new_pipe(pid_t tracee_pid, int read_fd)
{
	char path[64];
	char link[32];
	ssize_t len;
	int shadow_fd;
	int i;

	ensure_init();

	/* The pipe syscall just returned, so its first descriptor is the
	 * read end. Another thread may already have reused it; only keep a
	 * reference if it still names an anonymous pipe. */
	snprintf(path, sizeof(path), "/proc/%d/fd/%d", tracee_pid, read_fd);
	len = readlink(path, link, sizeof(link) - 1);
	if (len < 0)
		return;
	link[len] = '\0';
	if (strncmp(link, "pipe:[", 6) != 0)
		return;

	/* Latch after a pipe is created, even if the shadow open fails or
	 * the slot table is full, so later calls can reap any shadows. */
	shadow_active = true;

	/* Find a free slot. */
	for (i = 0; i < MAX_SHADOW_PIPES; i++) {
		if (shadow_fds[i] == -1)
			break;
	}
	if (i == MAX_SHADOW_PIPES)
		return; /* No room; skip silently. */

	/* Keep a reference from pipe creation. We do NOT set O_NONBLOCK:
	 * we never read from this fd, we just
	 * hold it open so the pipe's read-end reference count stays > 0.  */
	shadow_fd = open(path, O_RDONLY | O_CLOEXEC);
	if (shadow_fd >= 0) {
		/* Wake the event loop when the pipe becomes readable
		 * (SIGIO) so a blocked writer is released even when no
		 * other tracee event would iterate the loop.
		 * Known race: a SIGIO delivered between the poll() in
		 * shadow_pipes_close_eof() and the waitpid(2) could be
		 * missed (not reproduced).  A self-pipe/signalfd design
		 * would close that window.  */
		fcntl(shadow_fd, F_SETOWN, getpid());
		{
			int flags = fcntl(shadow_fd, F_GETFL);
			if (flags >= 0)
				fcntl(shadow_fd, F_SETFL, flags | O_ASYNC | O_NONBLOCK);
		}
		shadow_fds[i] = shadow_fd;
	}
}

void shadow_pipes_close_eof(void)
{
	struct pollfd pfd;
	int i;

	/* No shadow has ever been created: nothing to poll.  */
	if (!shadow_active)
		return;

	if (!shadow_fds_initialised)
		return;

	for (i = 0; i < MAX_SHADOW_PIPES; i++) {
		if (shadow_fds[i] < 0)
			continue;

		/* POLLIN fires once a writer put data in the buffer,
		 * POLLHUP once every write end is gone.  Either way the
		 * shadow has done its job: the race it covers is the gap
		 * between the read end closing and the first write.  A
		 * full pipe with no reader must be allowed to deliver
		 * EPIPE, otherwise `producer | head` never ends.  */
		pfd.fd     = shadow_fds[i];
		pfd.events = POLLIN;
		pfd.revents = 0;

		if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
			close(shadow_fds[i]);
			shadow_fds[i] = -1;
		}
	}
}
