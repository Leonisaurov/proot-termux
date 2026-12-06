# Termux runtime compatibility matrix

This matrix describes behavior implemented by the Linux runtime. It is scoped
to Termux command-line binaries and selected Android-facing conventions. It
does not claim to reproduce Android's application framework or device UI.

| Area | Implemented behavior | Backend / scope | Limits |
|---|---|---|---|
| Termux app identity | PRoot reports app UID/GID `10001` and maps selected ownership and permission checks to that identity. | `--profile android`, PRoot | This is PRoot identity translation; the host process does not become an Android app process. The `ns` backend does not apply the same mapping. |
| Private Termux files | Rootfs mode exposes the selected Termux rootfs and can hide the host workspace with `--isolated=fs`. | PRoot | PRoot filesystem isolation is a visibility policy, not a complete security boundary. |
| Shared storage | An explicitly selected host directory is visible at `/storage/emulated/0`, `/storage/self/primary`, and `/sdcard`. It can also be bound read-only. | `termux run --storage-dir DIR`; `termux-isolated --storage-dir DIR` | This is a directory bind, not Android's FUSE/emulated-storage stack. Host ownership and mode bits remain real; the runtime never chmods or chowns the selected host tree. No shared directory is exposed by default. |
| Termux storage setup alias | When the guest already has the usual `~/storage/shared` link, it resolves through the `/storage/emulated/0` view. | Rootfs guest with Termux's storage symlink | The runtime does not run Android's `termux-setup-storage` service or create Android permission grants. |
| Process visibility | PRoot can filter the process view. On ARMv7/i686 QEMU the filter remains disabled so QEMU can inspect `/proc/self/maps`. A PID namespace can isolate that view when host policy permits it. | `--isolated=proc`, `--isolated=namespaces`, or Android profile | Namespace success depends on the host/container. The current hosted CI runners denied the required unprivileged namespaces. |
| Devices and kernel interfaces | The profile exposes a small device set, hides host `/sys`, isolates SysV IPC, and applies selected PRoot syscall policies for swap, BPF, perf, and handle operations. | Android profile, PRoot | It models selected Linux kernel behavior; it does not reproduce an Android kernel build or SELinux policy. |
| Host write confinement | Optional Landlock rules restrict filesystem writes to the rootfs and other explicit writable paths. | `--isolated=landlock`, PRoot on Linux kernels with Landlock | This limits writes only. It does not hide readable host files, isolate networking, constrain signals or all device operations, or replace a security sandbox. |
| Android framework APIs | Not implemented. | None | There is no Binder/property service, `Build.VERSION` API, permission controller, APK lifecycle, or Java framework. The compatibility profile reports its limited scope when started. |
| APK installation and rendering | Not implemented. | None | The runtime handles Termux packages and CLI processes, not APKs, activities, windows, or graphics. |

## Verification status

The architecture and package lifecycle matrix is recorded in
[`EXPERIMENTS.md`](EXPERIMENTS.md). That evidence covers native x86_64 and
QEMU AArch64, ARMv7, and i686. Earlier hosted runs verified namespace
fail-closed behavior only; a successful namespace run still requires a host
that permits user, mount, and PID namespaces. The newly added shared-storage,
archive-transfer, cache-retention, and Landlock paths must be verified by the
runtime integration matrix before they are treated as validated behavior.
