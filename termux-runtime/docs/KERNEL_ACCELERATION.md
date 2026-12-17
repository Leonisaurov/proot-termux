# Kernel acceleration and microVM — investigation record

Status: BPF LSM remains investigated/unavailable unprivileged. The minimal
microVM image (`microvm/`, built in CI) verifies real SELinux enforcing in
the `untrusted_app_27` domain and now supports an exec mode that runs
arbitrary Termux Bionic commands, wired to `termux microvm run` and
`termux run --profile android --fidelity microvm`. `--fidelity kernel`
fails closed.

## BPF LSM / kernel-side policy

Measured on the development host (Linux 7.3.8 x86_64, unprivileged user):

```text
$ cat /sys/kernel/security/lsm
capability,landlock,lockdown,yama,bpf
$ cat /proc/sys/kernel/unprivileged_bpf_disabled
2
$ grep '^CapEff' /proc/self/status
CapEff:	0000000000000000
$ python3 - <<'PY'   # syscall(__NR_bpf=321, BPF_PROG_LOAD=5, attr, sizeof attr)
... -> bpf(BPF_PROG_LOAD) -> -1 errno=1 (Operation not permitted)
```

Conclusion:

- BPF LSM is compiled/listed by the kernel, and the host has a BPF LSM hook
  framework, but loading a BPF LSM program requires privileges
  (`CAP_BPF`/`CAP_SYS_ADMIN`) and unprivileged BPF is disabled
  (`unprivileged_bpf_disabled=2`). No privileged/admin changes are made by
  this project; the `doctor --json` field `bpf_lsm` reports only that the LSM
  is listed, not that enforcement is available.
- An optional privileged backend would need: isolated program load + attach
  to LSM hooks (e.g. file_link/file_open/inode_permission), a per-cgroup or
  per-pid map keyed to a Termux Runtime domain, no changes to host-wide
  policy, fail-closed cleanup on exit, and fallback to userspace/seccomp when
  privileges are absent. That maintenance cost is not justified while the
  unprivileged seccomp + Landlock path covers the verified requirements.
- Alternative without privileges: Landlock (write confinement, verified in
  `termux-exec-ns` and existing PRoot helper) and seccomp BPF (verified
  SIGSYS/ENOSYS/EACCES semantics). Neither can evaluate SELinux labels; the
  libsepol evaluator answers label questions in userspace for diagnostics and
  policy packs.

### Controlled probe (`tests/test_kernel_accel_probe.sh`)

The probe never loads a program: it reads `/sys/kernel/security/lsm`,
`unprivileged_bpf_disabled`, `CapEff`, and attempts a zeroed
`bpf(BPF_PROG_LOAD)` in a child (and inside an unprivileged user namespace).
Local result:

```json
{
  "arch": "x86_64",
  "lsm": "capability,landlock,lockdown,yama,bpf",
  "bpf_lsm_listed": true,
  "unprivileged_bpf_disabled": "2",
  "cap_eff": "0000000000000000",
  "has_cap_bpf": false,
  "has_cap_sys_admin": false,
  "bpf_prog_load_probe": "errno=1(Operation not permitted)",
  "userns_root_bpf_prog_load_probe": "errno=1(Operation not permitted)",
  "classification": "HOST_LIMITATION"
}
```

Entering a user namespace (even as namespace root) does not grant
init-namespace `CAP_BPF`; the privileged path is therefore not viable
without administrative changes (not authorized). Benefits vs the hybrid
backend cannot be measured without a runnable implementation; the probe
classifies the path as `HOST_LIMITATION` rather than claiming support.

## MicroVM (maximum fidelity, optional)

Candidate engines evaluated from documentation and host availability:

| Engine | Pros | Cons / fit |
|---|---|---|
| QEMU/KVM (`qemu-system-x86_64`/`qemu-system-aarch64` 11.1.4, `/dev/kvm` when present) | broad device/kernel support, snapshot/migration available, native on x86_64 and arm64 CI runners | larger startup/complexity; CI KVM availability must be probed (`HOST_LIMITATION`), never assumed |
| Firecracker | small, fast boot, snapshots | limited virtio devices, requires matching Linux kernel, not Android kernel out of the box, KVM required |
| crosvm | Rust virtio, snapshot support, Android-adjacent | heavier build/integration, also KVM-focused |

### Image build and boot model (implemented in `microvm/`)

`microvm/build-microvm.sh --arch x86_64|aarch64` builds a pinned independent
Linux 6.6 kernel (SHA-256 verified tarball; x86_64 defconfig or arm64 defconfig
plus SELinux, SELINUX_DEVELOP, TMPFS_XATTR, EXT4_FS, VIRTIO_BLK, VIRTIO_MMIO,
BLK_DEV_INITRD/RD_GZIP, DEVTMPFS, NAMESPACES; x86_64 also PCI/VIRTIO_PCI/9P,
arm64 SERIAL_AMBA_PL011 console), a static init (`microvm/init.c`, cross-built
when needed) and a deterministic cpio+gzip initramfs with the authentic
`aosp-android13-plat-vendor-ts28/plat_vendor_sepolicy.policy`. Output:
`bzImage` (x86_64) or `Image` (aarch64), `initrd.gz`, `microvm-init`,
`manifest.json` (`arch`, `kernel_image`, hashes). Kernel builds are cached per
architecture in GitHub Actions; local verification reuses the artifacts.

`microvm/build-rootfs-image.py` turns a provisioned Termux rootfs into a
**labeled read-only ext4 image** (`rootfs.img`):

- every regular file/dir/symlink is owned by uid/gid **10001** (no guest user
  namespace is needed or used); static `/dev` nodes are created with real AOSP
  types (`console_device`, `null_device`, `zero_device`, `random_device`,
  `owntty_device`, `ptmx_device`, `device`);
- **per-inode SELinux labels**: every inode gets a `security.selinux` xattr
  resolved from the TRCX/1 AOSP `file_contexts`/`seapp_contexts` table (uid
  10001, targetSdk 28). The real rootfs `/data/com.termux` tree is labeled by
  its guest logical path `/data/data/com.termux/...`; the `/system` symlink
  target (`files/usr/opt/aosp/...`) is labeled by `/system/...` so the linker
  and AOSP libs get their real `system_*` types while Termux prefix files stay
  `app_data_file:s0:c1,c256,c512,c768`; unmatched legacy paths fall back
  explicitly (`system_file` for `/bin,/lib,/lib64,/etc,/usr,/var`, `rootfs`
  elsewhere). The image builder reports counts and uses `termux-context batch`;
- injects `/run/trvm-zygote-exec` labeled `zygote_exec`, the TRBP seccomp
  profiles under `/seccomp` (`system_file`), and optional test probe binaries.
  Local build from the 294 MB rootfs: ~3.8 s, 6643 inodes, 549 MB sparse image.

Boot flow uses **`selinux=1 enforcing=1` from the kernel command line and has
no permissive enforcement window after policy load**:

1. `/init` runs in the kernel domain while SELinux is still uninitialized. It
   only mounts proc/sysfs/selinuxfs/devtmpfs and the ext4 block images
   (rootfs read-only when executing commands), mounts proc inside the rootfs,
   bind-mounts the ephemeral data dirs, and loads `/policy` into selinuxfs.
2. Loading the policy flips the kernel to enforcing immediately. There is no
   `setenforce(0)` and no permission bypass for setup: the only post-load
   bootstrap operation is the `kernel.te`-allowed relabel of `/init` to
   `init_exec`, whose exec triggers `domain_auto_trans(kernel, init_exec,
   init)` (SELinux checks the transition under enforcing).
3. The init-domain process opens `/rootfs/dev/console` (`console_device`),
   forks, and the child chroots into `/rootfs`, drops to uid/gid 10001 and
   execs `/run/trvm-zygote-exec` (`zygote_exec`) -> policy transition
   `init -> zygote`. The zygote verifies `u:r:zygote:s0`, dyntransitions to
   `u:r:untrusted_app_27:s0:c1,c256,c512,c768` (policy-allowed), verifies the
   context and runs the command. No pipes, shared files, or handshake between
   domains are used; the parent only waits and logs the final
   `MICROVM_ENFORCE value=1` from selinuxfs.

Exec mode I/O uses three QEMU virtio block devices (identified in the guest
by their ext4 volume labels, so probe order does not matter):

- `trvm-rootfs`: the labeled ext4 rootfs image, backed read-only by QEMU and
  exposed writable through a qcow2 copy-on-write overlay created per
  invocation (ephemeral default, deleted on exit; `--persistent-overlay FILE`
  keeps selected state across runs). Without `qemu-img` the base image is
  mounted read-only and the JSON reports `writable_rootfs=false`;
- `trvm-ctl`: a ~64 MB ephemeral ext4 control image built per invocation
  (~tens of ms) with pre-created regular files labeled
  `u:object_r:shell_data_file:s0`: `trvm-request` (`TRREQ1` argv/env/cwd),
  `trvm-stdin`, `trvm-stdout`, `trvm-stderr`, `trvm-result`. The app domain
  can read/write existing `shell_data_file` files but cannot create entries;
  the host extracts stdout/stderr/result with `debugfs` after the guest
  finished, and the runner validates context/environment from the result and
  serial lines;
- `trvm-data`: an ephemeral 256 MB ext4 data image built per invocation whose
  `home`, `tmp`, `usr_tmp` dirs are labeled
  `app_data_file:s0:c1,c256,c512,c768`, owned by 10001 and mode 1777, bind
  mounted over `/data/data/com.termux/files/home`, `/tmp`, and
  `$PREFIX/tmp`. New files inherit `app_data_file` with the app MCS level via
  ext4 `fs_use_xattr` transitions; writes are discarded with the image.
  Default execution remains completely ephemeral (no pool, no resident process).
- `termux.mode=exec` runs this flow; smoke mode uses a tiny writable fixture
  image generated from the initramfs `/init` (no extra artifact) and exits via
  `MICROVM_RESULT child_exit=95 ... ok=1`.
- Interactive terminals: when host stdin/stdout are TTYs (or `--pty` is
  forced), the init child creates a real guest PTY pair (`devpts` mounted at
  boot), sets `setsid`/`TIOCSCTTY` and relays it over the serial console after
  `MICROVM_PTY_READY`; host enters raw mode, forwards input/output, and maps
  `SIGWINCH` to an out-of-band resize marker that updates `TIOCSWINSZ` on the
  guest side. Ctrl+C (0x03), Ctrl+D, job control and signals are handled by the
  guest PTY line discipline. Non-TTY callers retain the file-based byte-exact
  path. `/dev/trvm-console` (c 5,1 labeled `owntty_device`, allowed to
  `untrusted_app_27`) carries the serial relay; `console_device` remains
  read-only to the app.
- Optional `--network` attaches QEMU user networking (`10.0.2.0/24`, gateway
  `10.0.2.2`, DNS `10.0.2.3`) with a virtio-net device; pre-policy init
  configures the interface statically and writes `/etc/resolv.conf`. This is
  used by the Nix M13 acceptance suite inside the microVM.

Seccomp inside the microVM:

- `run-microvm.py --seccomp-profile ID` (default
  `android13-app-target28-<arch>`, or `off`/`-kernel419`/`-simulated-selinux`
  variants) passes the profile id on the cmdline; the rootfs image carries all
  TRBP packs under `/seccomp`. The untrusted_app stage reads/validates the
  profile after the context check, and the forked command child resolves
  `argv[0]` with the request `PATH` and installs the filter (`PR_SET_NO_NEW_PRIVS`
  + `PR_SET_SECCOMP`) immediately before `execve`, so the guest program runs
  with the selected Android seccomp profile from its first instruction.
- Verified locally and in CI: lethal `openat2` dies with SIGSYS (signal 31,
  runner rc 159); allowlisted `close_range` reaches Linux 6.6 (`rc=0`);
  `-kernel419` returns ENOSYS(errno 38) for `close_range`; `off` leaves
  `openat2` unfiltered (ENOENT); Nix M11 `rev1` probe dies SIGSYS while patched
  `rev2` portable fallback succeeds under the same profile.

### Verification and limits

- Local KVM (Linux 7.3.8 host): smoke PASS with `enforce_boot=1`; exec tests
  20/20 PASS (including writable ephemeral/persistent overlay, PTY tty/input,
  Ctrl+C SIGINT exit 42 and resize 40x120); `prep_ms≈54 ms`,
  `boot_ms≈1.09-1.12 s` for a trivial command (KVM), versus ~2.0 s before the
  enforcing/block-image redesign.
- CI final `49989108226` **PASS x86_64 + aarch64** (TCG, explicit
  `HOST_LIMITATION`): smoke `enforce_boot=1` (x86_64 `boot_ms=2619.7`,
  `prep_ms=67.7`; aarch64 `boot_ms=5314.4`, `prep_ms=48.1`), **16/16** exec
  tests on both architectures (signals, file-based stdio evaluation, timeout
  cleanup, per-inode labels, seccomp profiles, M11 probes), corpus `microvm`
  PASS 10 / `VERIFIED_KERNEL` 1 / `NOT_TESTED` 3 on both (`failed=false`), and
  fast environments `HOST_LIMITATION` 14/14 on runners without userns.
  Local aarch64 cross-check with the downloaded arm64 `Image`/`initrd.gz` and
  clang probe under `qemu-system-aarch64` TCG also passed (`close_range rc=0`,
  context `untrusted_app_27`, `enforce_boot=1`).
- aarch64: build support via `--arch aarch64` (arm64 defconfig kernel with
  `SECURITY_NETWORK`, `SECURITY_SELINUX`, `LSM="lockdown,yama,selinux"`,
  `EXT4_FS_SECURITY`, `VIRTIO_BLK`/`VIRTIO_MMIO`, PL011 console;
  `qemu-system-aarch64 -M virt`; `ttyAMA0`; `virtio-blk-device` via
  virtio-mmio; device lookup by ext4 volume label; `android13-app-target28-aarch64`
  profile); dedicated `ubuntu-24.04-arm` CI job builds/boots/smoke/exec/corpus.
- `termux doctor --json` reports `kvm`/`bpf_lsm`/`microvm_image` hints;
  `--fidelity microvm` dispatches with `--seccomp-profile` derived from
  `--android-kernel` and fails closed if image/rootfs are missing.
- Explicit limits: x86_64/aarch64 images only; per-file labels are computed
  at image build from the AOSP tables and do not dynamically relabel files
  created by the app on the rootfs overlay/data image; file-based stdio
  (non-TTY callers) remains byte-exact and delivered after completion while
  TTY/interactive callers use the PTY relay; timeout kills QEMU and removes
  per-run temp images, guest signals propagate via `signal=`/rc `128+sig`;
  optional persistent rootfs state is a qcow2 overlay file (no RAM snapshot
  or resident session). The Nix M13 functional suite runs inside the
  microVM backend with the writable overlay and `--network`; see
  `NIX_ENVIRONMENT.md`.

### Snapshots and boot optimization audit

The VM boot path is already minimal (direct kernel boot, no firmware/disk
probing, static init, no network, read-only image reused across commands).
Reusable state is split into (a) kernel/initrd cached by CI, (b) the labeled
ext4 rootfs image built once and reused (`build-rootfs-image.py` ~3.8 s once),
and (c) tiny per-run ctl/data images (~38 ms total host prep). QEMU
`savevm`/migration snapshots were evaluated and rejected for the default path:
VMM RAM state is tied to the block devices and machine configuration, while
control/data images and the generated request are per-invocation ephemeral
(restoring RAM across different drives would either require QMP backend
re-attachment after restore or risk stale ext4 page-cache state), a 256 MiB
migration stream is larger than the ~1.1 s KVM boot it would replace, and a
pre-booted resident process or pool would violate the ephemeral/resident-free
default. The implementation therefore keeps ephemeral boot as default and
reuses images/kernel artifacts instead; an opt-in snapshot path would need a
QMP blockdev reconnect design and is not claimed.
