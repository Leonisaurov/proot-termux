#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

static int fail(const char *operation)
{
	fprintf(stderr, "%s: errno=%d (%s)\n", operation, errno, strerror(errno));
	return 1;
}

int main(int argc, char **argv)
{
	struct sockaddr_storage peer;
	struct sockaddr_un listener_address;
	socklen_t address_size;
	char *end;
	long iterations;
	int pair[2];
	int listener;
	int client;
	int accepted;
	socklen_t name_size;

	if (argc != 3)
		return 2;
	errno = 0;
	iterations = strtol(argv[2], &end, 10);
	if (errno != 0 || *end != '\0' || iterations < 1)
		return 2;

	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) < 0)
		return fail("socketpair");
	for (long i = 0; i < iterations; i++) {
		name_size = 0;
		if (syscall(SYS_getsockname, pair[0], NULL, &name_size) != 0)
			return fail("getsockname(NULL, addrlen)");
		if (name_size < sizeof(sa_family_t)) {
			fprintf(stderr, "getsockname(NULL): len=%u\n", name_size);
			return 1;
		}
		name_size = 0;
		if (syscall(SYS_getpeername, pair[0], NULL, &name_size) != 0)
			return fail("getpeername(NULL, addrlen)");
		if (name_size < sizeof(sa_family_t)) {
			fprintf(stderr, "getpeername(NULL): len=%u\n", name_size);
			return 1;
		}
	}
	errno = 0;
	if (syscall(SYS_getsockname, pair[0], NULL, NULL) != -1 || errno != EFAULT) {
		fprintf(stderr, "getsockname(NULL, NULL): errno=%d\n", errno);
		return 1;
	}
	errno = 0;
	if (syscall(SYS_getpeername, pair[0], NULL, NULL) != -1 || errno != EFAULT) {
		fprintf(stderr, "getpeername(NULL, NULL): errno=%d\n", errno);
		return 1;
	}

	address_size = sizeof(peer);
	if (syscall(SYS_getsockname, pair[0], &peer, &address_size) != 0)
		return fail("getsockname(output)");
	if (peer.ss_family != AF_UNIX || address_size < sizeof(sa_family_t)) {
		fprintf(stderr, "getsockname(output): family=%d len=%u\n",
			peer.ss_family, address_size);
		return 1;
	}
	address_size = sizeof(peer);
	if (syscall(SYS_getpeername, pair[0], &peer, &address_size) != 0)
		return fail("getpeername(output)");
	if (peer.ss_family != AF_UNIX || address_size < sizeof(sa_family_t)) {
		fprintf(stderr, "getpeername(output): family=%d len=%u\n",
			peer.ss_family, address_size);
		return 1;
	}
	close(pair[0]);
	close(pair[1]);

	listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (listener < 0)
		return fail("socket(listener)");
	memset(&listener_address, 0, sizeof(listener_address));
	listener_address.sun_family = AF_UNIX;
	if (snprintf(listener_address.sun_path, sizeof(listener_address.sun_path),
		     "%s", argv[1]) >= (int) sizeof(listener_address.sun_path)) {
		fprintf(stderr, "listener path too long\n");
		return 2;
	}
	unlink(listener_address.sun_path);
	if (bind(listener, (struct sockaddr *) &listener_address,
		 sizeof(listener_address)) < 0)
		return fail("bind(listener)");
	if (listen(listener, 4) < 0)
		return fail("listen");

	client = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (client < 0)
		return fail("socket(client)");
	if (connect(client, (struct sockaddr *) &listener_address,
		    sizeof(listener_address)) < 0)
		return fail("connect");
	accepted = (int) syscall(SYS_accept4, listener, NULL, NULL, SOCK_CLOEXEC);
	if (accepted < 0)
		return fail("accept4(NULL, NULL)");
	close(accepted);
	close(client);

	client = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (client < 0)
		return fail("socket(client 2)");
	if (connect(client, (struct sockaddr *) &listener_address,
		    sizeof(listener_address)) < 0)
		return fail("connect 2");
	address_size = sizeof(peer);
	accepted = (int) syscall(SYS_accept4, listener, &peer, &address_size,
				 SOCK_CLOEXEC);
	if (accepted < 0)
		return fail("accept4(output)");
	if (peer.ss_family != AF_UNIX || address_size < sizeof(sa_family_t)) {
		fprintf(stderr, "accept4(output): family=%d len=%u\n",
			peer.ss_family, address_size);
		return 1;
	}
	close(accepted);
	close(client);
	close(listener);
	unlink(listener_address.sun_path);

	printf("PASS: socket name null-output loops=%ld and accept4 paths\n", iterations);
	return 0;
}
