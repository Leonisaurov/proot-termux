/*
 * Bionic compatibility shim for old Termux runtime system libraries.
 *
 * Newer Termux packages are linked against Bionic from Android 11+, which
 * exports additional libc symbols under the LIBC_R version. The Android
 * system libraries bundled in the Termux OCI rootfs are from Android 9 and
 * do not provide them, so those binaries fail to load with errors like:
 *
 *   cannot locate symbol "_Unwind_GetRegionStart" referenced by "..."
 *
 * The unwinder implementation comes from the NDK's LLVM libunwind.a. Its
 * symbols are hidden there, so the build script renames them to __bcompat_*
 * and this file re-exports them under the LIBC_R version (see
 * bionic-compat.map). memfd_create is provided through the kernel syscall
 * because the old libc lacks the wrapper.
 */
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

/* Declared locally instead of <unwind.h>: the ARM EHABI header defines some
 * of these entry points as inline functions, which would clash with the
 * wrappers below. */
typedef uintptr_t _Unwind_Word;
typedef uintptr_t _Unwind_Ptr;
struct _Unwind_Context;

extern _Unwind_Word __bcompat_GetIP(struct _Unwind_Context *);
extern void __bcompat_SetIP(struct _Unwind_Context *, _Unwind_Word);
extern void *__bcompat_GetLanguageSpecificData(struct _Unwind_Context *);
extern _Unwind_Ptr __bcompat_GetRegionStart(struct _Unwind_Context *);
extern void __bcompat_SetGR(struct _Unwind_Context *, int, _Unwind_Word);
#ifndef BCOMPAT_NO_FRAME_REGISTRATION
extern void __bcompat_register_frame(void *);
extern void __bcompat_deregister_frame(void *);
#endif

_Unwind_Word _Unwind_GetIP(struct _Unwind_Context *context) {
    return __bcompat_GetIP(context);
}

void _Unwind_SetIP(struct _Unwind_Context *context, _Unwind_Word value) {
    __bcompat_SetIP(context, value);
}

void *_Unwind_GetLanguageSpecificData(struct _Unwind_Context *context) {
    return __bcompat_GetLanguageSpecificData(context);
}

_Unwind_Ptr _Unwind_GetRegionStart(struct _Unwind_Context *context) {
    return __bcompat_GetRegionStart(context);
}

void _Unwind_SetGR(struct _Unwind_Context *context, int index, _Unwind_Word value) {
    __bcompat_SetGR(context, index, value);
}

#ifdef BCOMPAT_NO_FRAME_REGISTRATION
/* ARM EHABI unwinds through .ARM.exidx, so dynamic DWARF FDE registration has
 * no effect there; the NDK's ARM libunwind does not implement it either. */
void __register_frame(void *frame) {
    (void)frame;
}

void __deregister_frame(void *frame) {
    (void)frame;
}
#else
void __register_frame(void *frame) {
    __bcompat_register_frame(frame);
}

void __deregister_frame(void *frame) {
    __bcompat_deregister_frame(frame);
}
#endif

int memfd_create(const char *name, unsigned int flags) {
    return syscall(__NR_memfd_create, name, flags);
}
