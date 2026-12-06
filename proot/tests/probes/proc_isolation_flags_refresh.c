#include <stdio.h>
#include <string.h>
#include <talloc.h>

#include "extension/proc_isolation/proc_isolation.h"
#include "syscall/seccomp.h"

static int has_syscall(const Extension *extension, Sysnum syscall)
{
	int i;
	for (i = 0; extension->filtered_sysnums[i].value != PR_void; i++)
		if (extension->filtered_sysnums[i].value == syscall)
			return 1;
	return 0;
}

int main(void)
{
	Extension *extension = talloc_zero(NULL, Extension);
	HpcConfig *config;
	FilteredSysnum *initial;

	if (extension == NULL)
		return 1;
	config = talloc_zero(extension, HpcConfig);
	initial = talloc_array(extension, FilteredSysnum, 3);
	if (config == NULL || initial == NULL) {
		talloc_free(extension);
		return 1;
	}
	config->flags = ISOLATE_SWAP;
	extension->config = (TALLOC_CTX *)config;
	initial[0] = (FilteredSysnum){ PR_swapon, 0 };
	initial[1] = (FilteredSysnum){ PR_swapoff, 0 };
	initial[2] = (FilteredSysnum)FILTERED_SYSNUM_END;
	extension->filtered_sysnums = initial;

	if (proc_isolation_add_flags(extension,
		ISOLATE_BPF | ISOLATE_PERF | ISOLATE_HANDLE) < 0) {
		fprintf(stderr, "could not refresh proc isolation syscall list\n");
		talloc_free(extension);
		return 1;
	}

	if (!has_syscall(extension, PR_swapon) ||
	    !has_syscall(extension, PR_swapoff) ||
	    !has_syscall(extension, PR_bpf) ||
	    !has_syscall(extension, PR_perf_event_open) ||
	    !has_syscall(extension, PR_open_by_handle_at)) {
		fprintf(stderr, "refreshed syscall list omitted an accumulated isolation flag\n");
		talloc_free(extension);
		return 1;
	}

	talloc_free(extension);
	puts("PASS: accumulated proc isolation flags refresh all filtered syscalls");
	return 0;
}
