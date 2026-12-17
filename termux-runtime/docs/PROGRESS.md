# Android Compatibility Engine — progreso técnico

Última actualización: 2026-12-16/17. Memoria persistente entre compactaciones
y sesiones. Mantener actualizado con cada avance real.

## Objetivos

- Motor de compatibilidad Android independiente del backend (`fast`/ns
  nativo, `hybrid`/PRoot, `kernel` opcional, `microvm` opcional).
- Seccomp nativo fiel a AOSP/Bionic + diferencias de versión de kernel.
- Evaluador SELinux en espacio de usuario sobre libsepol y policy packs
  auténticos de AOSP (simulación explícita; enforcing real solo en microVM).
- Integración progresiva de las decisiones SELinux en los backends.
- Pruebas diferenciales, benchmarks reproducibles, CI selectiva y matriz de
  cobertura honesta.

## Entorno local

- Linux 7.3.8-arch1-1 x86_64, 8 CPU, ~7 GiB RAM. `Seccomp: 0`, `CapEff: 0`.
- `unshare --user --map-root-user --mount` funciona. Landlock ABI 11.
- `/dev/kvm` presente (`qemu-system-x86_64` 11.1.4).
- `/sys/kernel/security/lsm` = `capability,landlock,lockdown,yama,bpf`;
  `unprivileged_bpf_disabled=2`; `bpf(BPF_PROG_LOAD)` → EPERM (también como
  root en user namespace). Clasificado `HOST_LIMITATION`.
- Rootfs x86_64/aarch64 provisionados; PRoot nativo en `proot/src/proot`.
- libsepol/checkpolicy 3.12.1 y AOSP external/selinux 3.3 compilados en
  prefijos privados bajo `~/Develop/.tmp` / `~/.cache/termux-runtime` (nunca
  instalación global).
- Archivos sin trackear del usuario intactos: `proot/build-host/`,
  `proot/docs/operations/host-build.md`,
  `proot/tests/build/test_host_package.sh`,
  `termux-runtime/julia_1.12.6_aarch64.deb`,
  `termux-runtime/src/termux-landlock`.

## Estado CI (GitHub Actions, rama `feat/android-compat-engine`)

| RUN_ID | Workflow | Resultado |
|---|---|---|
| `49944263548` | Termux runtime architecture matrix | PASS 4/4 (x86_64, aarch64, armv7, i686) |
| `49944263958` | Android compatibility engine | FAIL en `policy-packs`: HTTP 429 al bajar fuentes seccomp; corregido con reintentos/espejos en `7b61f0b57c` |
| `49944651670` | Android compatibility engine | PASS 5/5 jobs |
| `49947036715` | Termux runtime architecture matrix | PASS 4/4 |
| `49947036806` | Android compatibility engine | FAIL solo en `aosp-selinux-pack`: el job no compilaba `termux-seccomp` y el test exigía `host-seccomp`; corregido en `58e66a14ad` (build.sh + skip honesto si falta helper) |
| `49948013165` | Android compatibility engine | PASS 6/6 (policy-packs, host-seccomp x86_64/aarch64, selinux-evaluator, aosp-selinux-pack, fast-runtime-x86_64) |
| `49948013148` | Termux runtime microVM image | kernel 6.6 construido, boot falló: initramfs `newc` con header de 112 bytes (magic 8) -> panic VFS; corregido en `3db815b65c` |
| `49948582185` | Android compatibility engine | PASS 6/6 |
| `49948582047` | Termux runtime architecture matrix | PASS 4/4 |
| `49949460060` | Android compatibility engine | PASS 6/6 (incluye Android 14 pack en `aosp-selinux-pack`) |
| `49949673986` | Termux runtime microVM image | cancelado para corregir montaje de selinuxfs |
| `49949877028` | Termux runtime microVM image | kernel cacheado; boot llegó a `MICROVM_STAGE1`; falló `selinuxfs/load` por escritura en trozos (`ebitmap: truncated map`); corregido a una sola escritura |
| `49950932353` | Termux runtime microVM image | boot + política + init domain OK; exit 4 por prefijo de contexto de 22 chars vs 21; corregido |
| `49951276732` | Termux runtime microVM image | contexto `untrusted_app_27` y enforce=1 OK; exit 6 al leer `enforce` como app (denegado correctamente por SELinux); verificación movida a init domain |
| `49951531145` | Termux runtime microVM image | **PASS** (TCG en CI sin KVM: `boot_ms=2168`, `enforce=1`, `child_exit=95 ok=1`, `HOST_LIMITATION` explícito) |
| `49950932636` | Android compatibility engine | PASS 6/6 |
| `49948582185` | Android compatibility engine | PASS 6/6 |
| `49948582047` | Termux runtime architecture matrix | PASS 4/4 |
| `49951858287` | Android compatibility engine | PASS 6/6 (host-seccomp x86_64/aarch64; runner sin userns => guest tests SKIP/HOST_LIMITATION, nunca PASS falso) |
| `49951858203` | Termux runtime architecture matrix | x86_64/aarch64/i686 PASS; armv7 falló en preflight QEMU (flake del runner) y **pasó al rerun**: 4/4 PASS |
| `49952138573` | Android compatibility engine | PASS final 6/6 (commit `e3e1a3e60b`) |

## Hallazgos verificados

### Termux Nix M11 y seccomp

- Referencia física SM-G781U (Android 13/API 33, targetSdk 28, kernel 4.19,
  aarch64, SELinux Enforcing, `Seccomp: 2`).
- 12 syscalls letales medidos (SIGSYS): `openat2`, `fchmodat2`, `clone3`,
  `open_tree`, `move_mount`, `landlock_create_ruleset`/`add_rule`/
  `restrict_self`, `epoll_pwait2`, `io_uring_setup`, `rseq`, `futex_waitv`.
  Las 12 están fuera de la allowlist AOSP y trapean por defecto.
- **Corrección importante**: los 8 syscalls "graceful" (`close_range`,
  `statx`, `memfd_create`, `copy_file_range`, `membarrier`, `capget`,
  `renameat2`, `pidfd_open`) SÍ están en la allowlist AOSP
  (`SECCOMP_ALLOWLIST_COMMON.TXT` / `SYSCALLS.TXT`). El perfil fiel los deja
  llegar al kernel; en Linux 4.19 `close_range` y `pidfd_open` no existen y
  devuelven ENOSYS, mientras que en kernels nuevos pueden triunfar. Variante
  `-kernel419` emula explícitamente esos dos huecos (ENOSYS).
- Perfiles generados (8): base, `-simulated-selinux`, `-kernel419`,
  `-kernel419-simulated-selinux` × {x86_64 (+i686), aarch64 (+arm)}.
- M11 verificado: `m11_rev1` muere SIGSYS (`rc=159`); `m11_rev2` (fallback
  portable) pasa.

### SELinux auténtico AOSP 13

- Fuentes pinneadas: `system/sepolicy`
  `6f6029407a5e7059e2ae2ac2e6cfd0c9b4e00509`; `external/selinux` v3.3
  `485bf1839c176d68f2552912afee391de83c9714`; digests de árbol en el manifest.
- AOSP checkpolicy trunca constantes ioctl xperm de 32 bits a 16 (driver+func)
  como espera el kernel; checkpolicy 3.12 upstream rechaza valores >0xffff.
  Por eso se compila el checkpolicy de AOSP 3.3 (caché privada).
- Policy pack `aosp-android13-plat-vendor-ts28`:
  - `plat_sepolicy.policy` (public+private, 519 KB, policy versión 30, MLS).
  - `plat_vendor_sepolicy.policy` (+ vendor AOSP genérico, 571 KB).
  - Decisiones evaluadas para targetSdk 28 (`untrusted_app_27`), 29, 30, 32:
    targetSdk 28 permite `execute_no_trans` en `app_data_file` y deniega
    `link` (TE); targetSdk 30 deniega `execute_no_trans` (W^X).
  - Contextos derivados de `private/seapp_contexts` y `file_contexts`;
    ejemplo Termux `u:r:untrusted_app_27:s0:c512,c768`.
  - `backend-plan.env/.json` consumido por el backend fast para
    `--selinux simulated` (hardlink EACCES derivado de política AOSP).
  - Reproducible byte a byte (`--check`) y validado por el evaluador en CI job
    `aosp-selinux-pack` (RUN_ID 49948013165 PASS).
- **Android 14**: pack `aosp-android14-plat-vendor-ts28` generado con
  `system/sepolicy` `7595d4f4...`, `external/selinux` v3.5
  `48691508...`; dominios targetSdk 28/29/30/32 (`untrusted_app_32`)/34
  (`untrusted_app`); decisiones reevaluadas por el evaluador; CI job
  `aosp-selinux-pack` verifica ambos releases (`--release 13/14 --check`).

### MicroVM (primera imagen mínima)

- `microvm/build-microvm.sh`: kernel Linux 6.6 independiente (tarball
  sha256 `d926a06c...`, `x86_64_defconfig` + SELinux/SELINUX_DEVELOP/
  TMPFS_XATTR/initramfs), init estático `microvm/init.c`, initramfs cpio+gz
  determinista con la política AOSP combinada.
- Flujo: kernel domain → `init_exec` → `u:r:init:s0` → `zygote_exec` →
  `u:r:zygote:s0` → dyntransition `u:r:untrusted_app_27:s0:c512,c768` →
  `enforce=1` → pruebas reales de kernel (read/create app_data_file OK,
  `link()` EACCES). Resultado vía exit status al proceso init (dominio init
  tiene console write; untrusted_app_27 no).
- `microvm/run-microvm.py`: QEMU `-m 128M -smp 1`, sin GUI, KVM si existe;
  si no, TCG etiquetado `HOST_LIMITATION` (smoke funcional, sin claims de
  rendimiento). `termux microvm test --image DIR` lo envuelve (probado con
  el artefacto de CI).
- Verificación real: CI `49951531145` PASS con TCG (sin KVM en runner,
  `boot_ms=2168`, `MICROVM_RESULT child_exit=95 expected=95 enforce=1 ok=1`).
  El mismo artefacto descargado y probado localmente con KVM: `boot_ms≈936 ms`,
  RSS máximo del proceso QEMU ~127 MB (`-m 128M`, 1 vCPU), misma línea de
  resultado (`enforce=1`, contexto `untrusted_app_27`, read/create OK,
  `link()` EACCES). Kernel 6.6 `bzImage` 10.4 MB, initramfs 510 KB,
  kernel cacheado en Actions (`microvm-kernel-6.6-v2-…`, 150 MB con tarball).
- Pendiente: transporte de comandos Termux/Bionic, rootfs, snapshots y sesión
  persistente; `--fidelity microvm` sigue fallando cerrado.

## Componentes implementados

- Seccomp packs + generador (`scripts/build-seccomp-policy-pack.py`,
  `policies/seccomp/`, `src/termux-seccomp*`, integración en
  `src/termux-exec-ns.c`).
- Backend fast Android (`--fidelity fast`, app uid 10001, dispositivos
  mínimos, sin `/sys`, fs isolation, getprop read-only, seccomp, Landlock
  interno, `--android-kernel host|4.19`, `--selinux off|simulated`).
- SELinux evaluator libsepol (`src/termux-selinux.c`, info/eval/
  validate-context/allowed/transition) + fixture + AOSP pack + validador
  con reevaluación en vivo.
- CLI `termux policy info|validate|plan|eval`, `termux microvm status|test`,
  `termux compatibility report`, `doctor --json` extendido.
- PRoot híbrido con seccomp fast path si host `Seccomp: 0` (verificado en
  CI y local; extensiones emulan bpf/perf/handle/swap).
- Diferencial (`tests/android_compat/`), regresión `test_android_compat.sh`,
  benchmark `bench_compat.py`, probe kernel `test_kernel_accel_probe.sh`.
- CI selectiva `termux-runtime-compat.yml` y `termux-runtime-microvm.yml`.
- Documentación: ANDROID_COMPAT_ENGINE, POLICY_PACKS, DIFFERENTIAL_TESTS,
  KERNEL_ACCELERATION, PROGRESS y actualizaciones de README/ARCHITECTURE/
  COMPATIBILITY/LIMITATIONS/BENCHMARKS/RESEARCH.

## Resultados locales (2026-12-16/17)

- `bash tests/test_android_compat.sh`: **33 passed, 0 failed, 0 skipped**
  (incluye probe kernel accel, M11, kernel419 close_range/pidfd_open ENOSYS,
  hardlink estándar vs simulado, AOSP 13/14 link denegado + execute
  permitido/denegado, plan fast, PRoot híbrido, fails-closed).
- `bash tests/test_selinux_evaluator.sh`: **14 passed, 0 failed**.
- `python3 scripts/termux_policy.py validate --evaluator ...`: todos los
  packs, plan y decisiones AOSP targetSdk 28/29/30/32 reproducidos por el
  evaluador (PASS).
- `bash tests/test_kernel_accel_probe.sh`: clasificación
  `HOST_LIMITATION` (BPF LSM listado, CAP_BPF/SYS_ADMIN ausentes,
  `BPF_PROG_LOAD` EPERM también en userns); incluido en
  `test_android_compat.sh`.
- Bench (`docs/bench-compat-results.csv`, 9 reps): seccomp overhead
  5.7–7.1% en stat/open+close/getpid (bajo objetivo 10%), +1.0% cold start,
  plan SELinux simulado +4.5% en CLI fast, evaluador AOSP one-shot 18–22 ms
  (carga de 571 KB; no hot path). PRoot híbrido con fast path ~22 vs ~30 ms.
- Landlock ns verificado (rootfs/storage rw sí; ro denegado).

## Bugs corregidos

- Header `.bpf` 28 vs 32 bytes; generador sin `?format=TEXT`; marcador de
  cherry-pick en `build.sh`; manifest SELinux con ruta fuera del pack;
  `termux policy eval` sin subcomando; remount RO en userns sin flags;
  HTTP 429 en fuentes seccomp (reintentos + espejos); `host-seccomp` ausente
  en job AOSP (build.sh + skip honesto); perfil seccomp forzaba ENOSYS a
  syscalls allowlisted (corregido a permitir kernel; variante `-kernel419`).

## Próximos pasos concretos

1. ~~Confirmar resultado del workflow microVM y probar la imagen con KVM en
   local descargando el artefacto~~ (hecho: `49951531145` PASS; KVM local
   `boot_ms≈936`, RSS ~127 MB).
2. Implementar transporte de comandos/rootfs Termux en la microVM (9p/virtio
   o initramfs con Bionic rootfs) y snapshots; conectar `--fidelity microvm`.
3. Ampliar policy packs AOSP a otras versiones Android (14/15) con fuentes
   pinneadas y validar diferencias targetSdk.
4. Integrar más decisiones SELinux en fast/PRoot (p. ej. W^X targetSdk≥29
   modelado con Landlock o transporte controlado), documentando aproximaciones.
5. Medir microVM en KVM (arranque, memoria, snapshot restore) y publicar CSV.
6. Evaluar caché de decisiones SELinux si se usa en bucle; hoy one-shot.
