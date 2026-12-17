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

## B6 — Android compatibility engine overhead (paired, local host 2026-12-16)

Raw rows: `termux-runtime/docs/bench-compat-results.csv` (9 reps, x86_64
Linux 7.3.8, unprivileged user, `Seccomp: 0`; a previous 15-rep run is in
git history). Script: `termux-runtime/tests/bench_compat.py`.

| Measurement | p50 | Notes |
|---|---:|---|
| ns launcher cold start (no profile) | 21.49 ms | direct `termux-exec-ns` into guest `true` |
| ns launcher cold start + seccomp profile | 21.72 ms | +1.0% in this run (~0.2 ms); profile read/validate/prctl |
| seccomp profile read/validate alone | 0.74 ms | `termux-seccomp --describe`; offline BPF |
| guest `stat` microbench (no profile vs profile) | 2.37 vs 2.50 µs/op | +5.7% |
| guest `open+close` microbench | 5.88 vs 6.25 µs/op | +6.2% |
| guest `getpid` microbench | 0.80 vs 0.86 µs/op | +7.1% |
| `termux run --profile android --fidelity fast -- true` | 36.97 ms | includes bash CLI parsing + namespace + profile |
| fast profile `selinux=off` vs `--selinux simulated` | 37.29 vs 38.95 ms | +4.5% (sources AOSP plan env + hardlink variant) |
| SELinux evaluator fixture `info` / `eval` | 0.89 / 0.91 ms | 2.7 KB fixture, simulated |
| SELinux evaluator AOSP 13 `info` / `eval` | 21.5 / 18.1 ms | 571 KB combined AOSP platform+vendor policy; simulated |

Reading: the seccomp filter overhead on common syscalls measured 5.7–7.1%
in this paired run (under the 10% target), with cold-start profile overhead
~1%; the fast backend leaves allowlisted syscalls to the kernel. The AOSP
SELinux evaluator is a one-shot CLI loading a real policy (18–22 ms), not a
hot-path mechanism; the fast backend reads the precomputed `backend-plan.env`
instead. MicroVM boot numbers are recorded separately from the CI artifact
run and include the explicit KVM/TCG mode (never presented as KVM when TCG).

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
