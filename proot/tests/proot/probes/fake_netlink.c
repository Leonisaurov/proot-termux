#define _GNU_SOURCE
#include <errno.h>
#include <linux/if_addr.h>
#include <linux/if_link.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static void fail(const char *what)
{
	fprintf(stderr, "%s: %s\n", what, strerror(errno));
	exit(1);
}

static void query_dump(int fd, unsigned short type, unsigned char family,
		       unsigned int sequence)
{
	union {
		struct nlmsghdr header;
		unsigned char bytes[NLMSG_SPACE(sizeof(struct ifinfomsg))];
	} request;
	struct sockaddr_nl kernel = { .nl_family = AF_NETLINK };
	socklen_t kernel_len = sizeof(kernel);
	struct sockaddr_nl local = { 0 };
	socklen_t local_len = sizeof(local);
	int saw_done = 0;
	int saw_payload = 0;

	memset(&request, 0, sizeof(request));
	request.header.nlmsg_len = NLMSG_LENGTH(type == RTM_GETLINK
							 ? sizeof(struct ifinfomsg)
							 : sizeof(struct ifaddrmsg));
	request.header.nlmsg_type = type;
	request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	request.header.nlmsg_seq = sequence;
	if (type == RTM_GETLINK) {
		struct ifinfomsg *info = NLMSG_DATA(&request.header);
		info->ifi_family = AF_UNSPEC;
	} else {
		struct ifaddrmsg *info = NLMSG_DATA(&request.header);
		info->ifa_family = family;
	}

	if (sendto(fd, &request, request.header.nlmsg_len, 0,
		   (struct sockaddr *) &kernel, kernel_len) < 0)
		fail("sendto netlink request");

	while (!saw_done) {
		unsigned char reply[4096];
		struct sockaddr_nl source = { 0 };
		socklen_t source_len = sizeof(source);
		ssize_t size = recvfrom(fd, reply, sizeof(reply), 0,
					(struct sockaddr *) &source, &source_len);
		int remaining;
		struct nlmsghdr *header;

		if (size < 0)
			fail("recvfrom netlink reply");
		if (source.nl_family != AF_NETLINK || source.nl_pid != 0) {
			fprintf(stderr, "reply source is not the kernel (family=%u pid=%u)\n",
				source.nl_family, source.nl_pid);
			exit(1);
		}
		remaining = (int) size;
		for (header = (struct nlmsghdr *) reply;
		     NLMSG_OK(header, remaining);
		     header = NLMSG_NEXT(header, remaining)) {
			if (header->nlmsg_seq != sequence) {
				fprintf(stderr, "reply sequence mismatch\n");
				exit(1);
			}
			if (header->nlmsg_type == NLMSG_DONE) {
				saw_done = 1;
				continue;
			}
			if (header->nlmsg_type == NLMSG_ERROR) {
				struct nlmsgerr *error = NLMSG_DATA(header);
				if (error->error != 0) {
					errno = -error->error;
					fail("netlink request returned error");
				}
				continue;
			}
			if (type == RTM_GETLINK && header->nlmsg_type == RTM_NEWLINK) {
				struct ifinfomsg *info = NLMSG_DATA(header);
				struct rtattr *attr = IFLA_RTA(info);
				int attr_len = IFLA_PAYLOAD(header);
				int saw_name = 0;

				if (info->ifi_index != 1 || !(info->ifi_flags & IFF_LOOPBACK)) {
					fprintf(stderr, "unexpected interface index=%d flags=%#x\n",
						info->ifi_index, info->ifi_flags);
					exit(1);
				}
				for (; RTA_OK(attr, attr_len); attr = RTA_NEXT(attr, attr_len)) {
					if (attr->rta_type == IFLA_IFNAME) {
						if (strcmp((const char *) RTA_DATA(attr), "lo") != 0) {
							fprintf(stderr, "unexpected interface name: %s\n",
								(const char *) RTA_DATA(attr));
							exit(1);
						}
						saw_name = 1;
					}
				}
				if (!saw_name) {
					fprintf(stderr, "loopback reply has no interface name\n");
					exit(1);
				}
				saw_payload++;
			} else if (type == RTM_GETADDR && header->nlmsg_type == RTM_NEWADDR) {
				struct ifaddrmsg *info = NLMSG_DATA(header);
				if (info->ifa_index != 1 || info->ifa_family != family) {
					fprintf(stderr, "unexpected address family=%u index=%u\n",
						info->ifa_family, info->ifa_index);
					exit(1);
				}
				saw_payload++;
			} else {
				fprintf(stderr, "unexpected netlink message type=%u for request=%u\n",
					header->nlmsg_type, type);
				exit(1);
			}
		}
	}

	if (type == RTM_GETROUTE && saw_payload != 0) {
		fprintf(stderr, "fake route dump exposed routes\n");
		exit(1);
	}
	if (type != RTM_GETROUTE && saw_payload == 0) {
		fprintf(stderr, "fake address/link dump is empty\n");
		exit(1);
	}
	if (getsockname(fd, (struct sockaddr *) &local, &local_len) < 0)
		fail("getsockname netlink");
	if (local.nl_family != AF_NETLINK || local.nl_pid == 0 || local_len != sizeof(local)) {
		fprintf(stderr, "invalid synthetic local address family=%u pid=%u len=%u\n",
			local.nl_family, local.nl_pid, local_len);
		exit(1);
	}
}

int main(void)
{
	struct sockaddr_nl local = { .nl_family = AF_NETLINK };
	pid_t child;
	int status;
	int fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	int copy;

	if (fd < 0)
		fail("socket netlink");
	if (bind(fd, (struct sockaddr *) &local, sizeof(local)) < 0)
		fail("bind netlink");
	copy = dup(fd);
	if (copy < 0)
		fail("dup netlink");
	if (close(fd) < 0)
		fail("close original netlink descriptor");
	child = fork();
	if (child < 0)
		fail("fork with netlink descriptor");
	if (child == 0) {
		query_dump(copy, RTM_GETLINK, AF_UNSPEC, 10);
		_exit(0);
	}
	if (waitpid(child, &status, 0) != child)
		fail("wait for netlink child");
	if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
		fprintf(stderr, "forked tracee could not use inherited netlink descriptor\n");
		return 1;
	}

	query_dump(copy, RTM_GETLINK, AF_UNSPEC, 11);
	query_dump(copy, RTM_GETADDR, AF_INET, 12);
	query_dump(copy, RTM_GETADDR, AF_INET6, 13);
	query_dump(copy, RTM_GETROUTE, AF_UNSPEC, 14);
	if (close(copy) < 0)
		fail("close duplicate netlink descriptor");

	puts("FAKE_NETLINK_OK");
	return 0;
}
