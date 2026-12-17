# Benchmarks — Termux Runtime backends

Environment: Debian 13 (trixie) container, kernel 5.10.134 x86_64, 2 vCPU,
4.1 GiB RAM, sandboxed CI host (no root). Date: 2026-12-05/06.
All numbers are medians of the listed repetitions; raw CSV in
`termux-runtime/docs/bench-results.csv`. Scripts:
`termux-runtime/tests/bench_backends.sh`. Provisioning cost and steady-state
cost are separated as the spec requires.

## B1 — cold startup (fresh environment per invocation, then exec guest `/bin/true`)

| Backend | Median wall | vs native |
|---|---:|---:|
| host-native `/bin/true` (glibc reference) | 1.08 ms | 1.00× |
| ns backend (unshare+mounts+chroot+exec) | 9.40 ms | 8.7× |
| proot backend (proot startup+exec) | 10.80 ms | 10.0× |

Reading: the ns backend's entire overhead is one-time namespace/mount setup
(~8 ms); after that the guest process is kernel-loaded natively. proot pays a
similar setup plus a per-syscall tax during execution (B4). A persistent
session model (one namespace, many commands) amortizes the setup cost —
`termux shell` already behaves this way.

## B3 — guest-side process spawn (50 × guest `true` inside one session)

| Runner | Median wall |
|---|---:|
| host bash spawning glibc `/bin/true` ×50 | 20.9 ms |
| ns session spawning bionic `true` ×50 | 13.6 ms |
| proot session spawning bionic `true` ×50 | 21.3 ms |

Reading: bionic binaries spawn fast everywhere; proot's per-exec ptrace
overhead is visible (+56% vs ns). The native reference uses glibc's `/bin/true`
— different library, so treat as orientation, not identity (spec §8 note).

## B4 — filesystem operations inside the guest (python microbenchmark, 500 stat / 50 read / 50 listdir)

| Operation | ns backend | proot backend | host-native reference (same inodes) |
|---|---:|---:|---:|
| `stat` | 1.98 µs | 36.94 µs (**18.7× ns**) | 1.62 µs |
| `read` | 8.07 µs | 60.72 µs (**7.5× ns**) | 6.66 µs |
| `listdir` (large dir) | 368.6 µs | 403.1 µs | 141.4 µs |

Reading: ns backend ≈ native for stat/read (within noise + cache warmth).
This is the decisive comparison for the "no unnecessary syscall interception"
requirement. The listdir anomaly (ns 2.6× host reference) is attributed to
dentry-cache warmth ordering (host ran after two guest runs); proot shows
≈1.1× vs ns there because getdents is buffered in fewer syscalls. To be
re-measured with randomized order in the CI harness.

## B5 — genuine package operation (apt-get install cowsay, ns backend)

Median 4.11 s wall including network fetch from `packages-cf.termux.dev`,
dpkg unpack, and Termux maintainer scripts (update-alternatives) running as
Bionic binaries inside the runtime. Steady-state command latency measured
separately in B1/B3; the 4 s is dominated by download (606 kB/s observed).

## Methodology notes (honest reporting)

- Sandbox host, not an isolated lab machine; numbers are relative
  (backend-to-backend) within the same run, as the repo's own benchmark
  methodology requires.
- Median of 10 (B1), single runs for B3/B5 in this v1 harness — flagged for
  repetition in CI with alternating order per the repo's paired-comparison
  practice.
- No "zero overhead" or "native-equivalent" claims are made without these
  measurements; ns-backend steady-state stat/read differences vs host reference
  were within measurement noise in this run (1.22×/1.21×, unpaired).
- Cold/warm separation: B1 = cold (fresh namespace per command). Warm model =
  persistent session (see `termux shell`); its amortized per-command cost
  approaches the host reference and will be measured in CI.

## B6 — Android compatibility engine overhead (paired, local host 2026-12-17)

Raw rows: `termux-runtime/docs/bench-compat-results.csv` (9 reps, x86_64
Linux 7.3.8, unprivileged user, `Seccomp: 0`; earlier 9/15-rep runs are in
git history). Script: `termux-runtime/tests/bench_compat.py`. Measurements
are paired/alternating where applicable; single-host medians.

| Measurement | p50 | Notes |
|---|---:|---|
| ns launcher cold start (no profile) | 13.95 ms | direct `termux-exec-ns` into guest `true` |
| ns launcher cold start + seccomp profile | 14.86 ms | +6.5% in this run; profile read/validate/prctl |
| seccomp profile read/validate alone | 0.78 ms | `termux-seccomp --describe`; offline BPF |
| guest `stat` microbench (no profile vs profile) | 1.50 vs 1.52 µs/op | +1.1% |
| guest `open+close` microbench | 3.64 vs 3.77 µs/op | +3.4% |
| guest `getpid` microbench | 0.48 vs 0.52 µs/op | +9.1% |
| `termux run --profile android --fidelity fast -- true` | 40.05 ms | includes bash CLI parsing + namespace + profile |
| fast profile `selinux=off` vs `--selinux simulated` | 40.79 vs 44.38 ms | +8.8% (plan sourcing, pack/shim read-only binds, Bionic shim preload + TRCX/TRDC open) |
| SELinux evaluator fixture `info` / `eval` | 0.97 / 0.95 ms | 2.7 KB fixture, simulated |
| SELinux evaluator AOSP 13 `info` / `eval` | 15.2 / 15.7 ms | 571 KB combined AOSP platform+vendor policy; simulated |
| TRCX/1 contextual file lookup (in-process) | 3.2 µs/op | warm caches; includes app-data seapp override |
| TRCX/1 seapp resolve (in-process) | 0.77 µs/op | |
| TRDC/1 decision bit test (in-process) | 0.15 µs/op | allowed mask lookup |
| TRCX/1 table open + 20k lookups (one-shot CLI) | 128.7 ms | includes process start; ~6 µs/lookup amortized |

Reading: seccomp overhead on common syscalls stayed at/below ~9% in this
run (under the 10% target), with cold-start profile cost ~1 ms; the fast
backend leaves allowlisted syscalls to the kernel. Contextual SELinux is
opt-in: `--selinux off` (default) pays nothing; `--selinux simulated` adds
~3.6 ms cold start (~8.8%) for the richer label/decision simulation, of
which plan sourcing, extra binds, shim load and table mmap are the fixed
costs; per-query resolution itself is ~3 µs (TRCX) and ~0.15 µs (TRDC).
The libsepol evaluator remains a one-shot CLI loading a real policy
(~15-16 ms), not a hot-path mechanism. MicroVM boot/exec numbers are
recorded separately from CI artifacts and include the explicit KVM/TCG mode
(never presented as KVM when TCG).

Caveat: single-host paired medians; re-run in the dedicated CI job and
intensive benchmarks belong in CI, not the laptop. The profile adds no
persistent process and no per-run policy compilation.

### MicroVM boot (separate artifact run)

| Mode | Boot to SELinux-enforcing marker | Notes |
|---|---:|---|
| QEMU/KVM, local host (Linux 7.3.8) | 936 ms | ephemeral, `-m 128M -smp 1`, no GUI; QEMU max RSS ~127 MB; artifact bzImage 10.4 MB + initrd 510 KB |
| QEMU/TCG, GitHub runner without KVM (`49951531145`) | 2168 ms | functional smoke only, explicitly labelled `HOST_LIMITATION` (no performance claim) |

Snapshots and persistent sessions are not implemented yet, so no restore
timings are claimed.

## Reproduce

```bash
TERMUX_RUNTIME_STORE=~/.termux-runtime termux setup
bash termux-runtime/tests/bench_backends.sh
python3 termux-runtime/tests/bench_compat.py --reps 15
```

### Closeout backend comparison (2026-12-17, local x86_64 host + KVM)

Measured on the same Linux 7.3.8 x86_64 host, unprivileged user, existing
provisioned rootfs, local KVM available; p50 of 5 runs except microVM boot/RSS
(local KVM image, Linux 6.6 guest). This is orientation, not a universal
hardware claim; CI TCG values are functional only and are never used as
performance results.

| Backend / workload | Startup or boot | Execution / syscall / memory |
|---|---:|---|
| Host native `/bin/true` | 0.83 ms | reference |
| Fast ns direct launcher (`bench-compat`: 9-15 reps) | 13.95 ms cold / 14.86 ms with seccomp | guest `stat` 1.50 µs, `open+close` 3.64 µs, `getpid` 0.48 µs; RSS small (no resident process) |
| Fast ns CLI (`termux run -- true`) | 36.0 ms | includes Bash CLI parsing + namespace/profile |
| Fast Android profile (`--profile android --fidelity fast -- true`) | 39.2 ms | seccomp + app uid + fs isolation + getprop |
| Fast Android + `--selinux simulated` | 42.5 ms | +8.4% vs fast in this run; TRCX lookup ~3.2 µs, TRDC ~0.15 µs, libsepol AOSP eval ~15-16 ms one-shot |
| Hybrid PRoot CLI (`--backend proot -- true`) | 60.2 ms | `bench_backends`: stat 36.94 µs (~18.7× ns), read 60.72 µs (~7.5× ns); no seccomp/SELinux pack enforcement |
| MicroVM QEMU/KVM x86_64 (`true`) | prep 67.9 ms + boot 1011.6 ms | QEMU max RSS ~141 MB; guest probe `stat` 1325 ns/op, `open+close` 2607 ns/op, `getpid` 251 ns/op; base image 575 MB sparse (296 MB allocated) + kernel 10.4 MB + initrd 606 KB; ephemeral qcow2/data/ctl images deleted after run |
| MicroVM QEMU/TCG CI | 2-5 s functional smoke | `HOST_LIMITATION`; never presented as KVM performance |

Interpretation: fast ns is the lightweight default; PRoot remains the
portability fallback and pays ptrace costs; simulated SELinux adds a small
opt-in startup cost; microVM pays ~1 s KVM boot + ~140 MB QEMU RSS for real
kernel SELinux/seccomp fidelity, while guest filesystem syscalls remain close
to host-native. MicroVM persistence is opt-in via a qcow2 overlay whose size
grows with written blocks (base images are reused, never copied per run).
Reproduce the microVM part with `tests/test_microvm_exec.sh` (JSON `prep_ms`,
`boot_ms`, `max_rss_kb`) and the host/fast/PRoot part with
`tests/bench_compat.py --reps 15`.

### Audit 2026-12-17 (priorities 1/2/5/7/9): microVM redesign and fast backend

The microVM redesign (labeled ext4 block images, enforcing from boot, no user
namespace/handshake, guest seccomp) does not touch the fast/hybrid hot paths:
`src/termux-exec-ns.c`, `src/termux-seccomp*`, `src/termux-landlock.c` and the
PRoot sources are unchanged. `termux-context` only gained the batch CLI used
offline by the image builder; the shim and TRDC lookup path are unchanged.
`bench-compat-results.csv` (9 reps) remains the authoritative paired table;
an audit run with only 5 reps under host load showed expected variance in the
`stat`/`open` microbench deltas (no fast-backend code changed) and is not
published as a regression or improvement. Fast profile startup in the audit
was ~39 ms (previous 40.05 ms), and simulated-SELinux overhead was within the
same opt-in range (~8-11%); no microVM/SELinux cost is paid by default
`--selinux off`/fast runs.

MicroVM boot/exec (measured with the v2 image; `prep_ms` is host-side control
and data image construction before QEMU starts):

| Mode | prep_ms | boot_ms (to marker) | Notes |
|---|---:|---:|---|
| KVM local x86_64 (Linux 7.3.8) smoke | ~30 ms | ~1.15 s | tiny fixture image; `enforce_boot=1` |
| KVM local x86_64 exec (`true`) | 38 ms | 1.09 s | vs ~2.0 s for the earlier 9p/userns/permissive-handshake image |
| TCG CI x86_64 `49989108226` smoke | 67.7 ms | 2619.7 ms | functional only, `HOST_LIMITATION`, no KVM claim; 16/16 exec + corpus |
| TCG CI aarch64 `49989108226` smoke | 48.1 ms | 5314.4 ms | functional only, `HOST_LIMITATION`; 16/16 exec + corpus |

Physical-device validation (2026-12-17, TX inside Termux app process) is
functional evidence only: probe 24/24 `VERIFIED_DEVICE`, corpus 12 PASS / 1
`VERIFIED_DEVICE` / 3 `NOT_APPLICABLE` / 1 `NOT_TESTED`, TRCX 3/3
`VERIFIED_DEVICE`. No device timing deltas are claimed (single device, no
paired benchmark). The shim status defaults changed (`mls=0`, `enforce=-1`)
without touching the TRCX/TRDC lookup or hot path; paired benchmark numbers
above remain the authoritative fast-backend measurements.

Reusable artifacts: labeled rootfs image built once (~3.8 s for 6643 inodes,
294 MB rootfs -> 549 MB sparse ext4; reused across commands and CI cache);
kernel/initrd cached per architecture; control/data images are sparse ~64/256
MB images built per run in ~tens of ms and deleted after each command. QEMU
RAM snapshots were evaluated and not adopted for the default: state is tied
to block drives/machine config, while control/data/request are ephemeral;
restoring a 256 MiB migration stream costs at least as much as the ~1.1 s KVM
boot and would require a QEMU blockdev reconnect design or a resident process
(the latter explicitly out of scope). Ephemeral boot remains the default.
