/*
 * LIBC_R resolution probe for the Bionic compatibility shim.
 *
 * Linked against the API 30 libc stub, so _Unwind_GetRegionStart carries the
 * LIBC_R version that current Termux packages reference. The call is never
 * executed: -z now forces the loader to resolve it at startup. Without the
 * shim the program fails to load; with it, it prints probe-ok.
 */
#include <stdint.h>
#include <stdio.h>

struct _Unwind_Context;
extern uintptr_t _Unwind_GetRegionStart(struct _Unwind_Context *);

__attribute__((noinline, used)) uintptr_t probe(struct _Unwind_Context *ctx) {
    return _Unwind_GetRegionStart(ctx);
}

int main(void) {
    puts("probe-ok");
    return 0;
}
