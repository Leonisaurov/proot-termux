/* uid_shim.c — Bionic-compatible PLT interposer (no libc dependencies).
 * Presents the Termux app uid (10001) to the guest process tree.
 * Needed only on hosts whose seccomp blocks custom uid_map writes;
 * mirrors Termux semantics where all processes run as uid 10001. */
unsigned int getuid(void)  { return 10001u; }
unsigned int geteuid(void) { return 10001u; }
unsigned int getgid(void)  { return 10001u; }
unsigned int getegid(void) { return 10001u; }
