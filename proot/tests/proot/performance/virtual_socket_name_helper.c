#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fail(const char *operation)
{
	fprintf(stderr, "%s: errno=%d (%s)\n", operation, errno, strerror(errno));
	return 1;
}

static int check_name(int fd, int peer_name, uint16_t expected_port)
{
	struct sockaddr_in address;
	socklen_t size = sizeof(address);
	long result = syscall(peer_name ? SYS_getpeername : SYS_getsockname,
			     fd, &address, &size);

	if (result != 0)
		return fail(peer_name ? "getpeername(output)" : "getsockname(output)");
	if (address.sin_family != AF_INET || size < sizeof(address)) {
		fprintf(stderr, "socket name: family=%d len=%u\n",
			address.sin_family, size);
		return 1;
	}
	if (!peer_name && ntohs(address.sin_port) != expected_port) {
		fprintf(stderr, "getsockname: port=%u expected=%u\n",
			ntohs(address.sin_port), expected_port);
		return 1;
	}
	return 0;
}

int main(int argc, char **argv)
{
	struct sockaddr_in address;
	socklen_t address_size;
	char *end;
	long iterations;
	unsigned long port;
	int listener;
	int client;
	int accepted;

	if (argc != 3)
		return 2;
	errno = 0;
	port = strtoul(argv[1], &end, 10);
	if (errno != 0 || *end != '\0' || port == 0 || port > 65535)
		return 2;
	errno = 0;
	iterations = strtol(argv[2], &end, 10);
	if (errno != 0 || *end != '\0' || iterations < 1)
		return 2;

	listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (listener < 0)
		return fail("socket(listener)");
	memset(&address, 0, sizeof(address));
	address.sin_family = AF_INET;
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	address.sin_port = htons((uint16_t) port);
	if (bind(listener, (struct sockaddr *) &address, sizeof(address)) < 0)
		return fail("bind(listener)");
	if (listen(listener, 4) < 0)
		return fail("listen");

	for (long i = 0; i < iterations; i++) {
		if (check_name(listener, 0, (uint16_t) port) != 0)
			return 1;
		address_size = 0;
		if (syscall(SYS_getsockname, listener, NULL, &address_size) != 0)
			return fail("getsockname(NULL, addrlen)");
		if (address_size < sizeof(sa_family_t)) {
			fprintf(stderr, "getsockname(NULL): len=%u\n", address_size);
			return 1;
		}
	}

	client = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (client < 0)
		return fail("socket(client)");
	if (connect(client, (struct sockaddr *) &address, sizeof(address)) < 0)
		return fail("connect(client)");
	accepted = (int) syscall(SYS_accept4, listener, NULL, NULL, SOCK_CLOEXEC);
	if (accepted < 0)
		return fail("accept4(NULL, NULL)");
	if (check_name(accepted, 1, 0) != 0)
		return 1;
	address_size = 0;
	if (syscall(SYS_getpeername, accepted, NULL, &address_size) != 0)
		return fail("getpeername(NULL, addrlen)");
	if (address_size < sizeof(sa_family_t)) {
		fprintf(stderr, "getpeername(NULL): len=%u\n", address_size);
		return 1;
	}

	close(accepted);
	close(client);
	close(listener);
	printf("PASS: virtual socket names loops=%ld and accepted-fd tracking\n",
	       iterations);
	return 0;
}
