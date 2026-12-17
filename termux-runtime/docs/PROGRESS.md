# Android Compatibility Engine — progreso técnico

Última actualización: 2026-12-16. Documento de memoria persistente entre
compactaciones y sesiones. Mantener actualizado con cada avance real.

## Objetivos

- Motor de compatibilidad Android independiente del backend (`fast`/ns
  nativo, `hybrid`/PRoot, `kernel` opcional, `microvm` opcional).
- Seccomp nativo fiel a AOSP/Bionic + deltas medidos en dispositivo (M11).
- Evaluador SELinux en espacio de usuario sobre libsepol y policy packs
  versionados (simulación explícita, nunca enforcing falso).
- Restricciones de bajo overhead en el backend rápido (namespaces, seccomp,
  Landlock) conservando crear→ejecutar→destruir.
- Pruebas diferenciales, benchmarks, CI selectiva y documentación honesta.

## Entorno local (auditoría 2026-12-16)

- Linux 7.3.8-arch1-1 x86_64, 8 CPU, ~7 GiB RAM. `Seccomp: 0`, `CapEff: 0`.
- `unshare --user --map-root-user --mount` funciona. Landlock ABI 11.
- `/dev/kvm` presente (`qemu-system-x86_64` 11.1.4); BPF LSM listado en
  `/sys/kernel/security/lsm` pero `unprivileged_bpf_disabled=2` y
  `bpf(BPF_PROG_LOAD)` → EPERM.
- Rootfs `~/.termux-runtime/rootfs` (x86_64), `rootfs-aarch64` provisionados;
  PRoot nativo en `proot/src/proot`.
- libsepol/checkpolicy 3.12.1 compilados en prefijo privado
  `~/Develop/.tmp/selinux-prefix` (sin instalación global).
- Archivos locales sin trackear del usuario intactos: `proot/build-host/`,
  `proot/docs/operations/host-build.md`,
  `proot/tests/build/test_host_package.sh`,
  `termux-runtime/julia_1.12.6_aarch64.deb`,
  `termux-runtime/src/termux-landlock`.

## Hallazgos de investigación

### Regresión M11 (termux-nix)

- Teléfono físico SM-G781U, Android 13 (API 33), kernel 4.19.113, aarch64,
  targetSdk 28, SELinux Enforcing, `Seccomp: 2`, uid de app Termux.
- Letales (SIGSYS, sin ENOSYS): `openat2` (437), `fchmodat2` (452),
  `clone3` (435), `open_tree` (428), `move_mount` (429),
  `landlock_create_ruleset`/`add_rule`/`restrict_self` (444-446),
  `epoll_pwait2` (441), `io_uring_setup` (425), `rseq` (293/334),
  `futex_waitv` (449).
- Degradan sin matar: `close_range` (ENOSYS verificado en dispositivo),
  `statx`, `memfd_create`, `copy_file_range`, `membarrier`, `capget`,
  `renameat2`, `pidfd_open` (el errno exacto de estos 7 no consta en la
  documentación de dispositivo; el pack los modela como ENOSYS, marcados
  como aproximados en la referencia).
- Nix 2.36 probaba `openat2`/`fchmodat2` esperando ENOSYS; el parche 0007
  evita esas syscalls bajo `__ANDROID__`.
- Hardlink en app data: `EACCES` por SELinux `untrusted_app`; symlinks OK.

### AOSP / Bionic

- Bionic `android13-release` commit
  `0b981d1ec055efaef86d8a5d402cf1b3167ba10b`; `seccomp_policy.cpp` valida
  arquitectura y usa `SECCOMP_RET_ALLOW`/`SECCOMP_RET_TRAP`; la allowlist se
  genera de `SYSCALLS.TXT` menos blocklists más allowlists.
- Tablas de syscalls de Linux v6.6 commit
  `ffc253263a1375a65fa6c9f62a893e9767fbebfa`.
- Política `untrusted_app_27` permite `execute_no_trans` sobre
  `app_data_file` para targetApi ≤28; `link` no está permitido.

### PRoot

- El perfil Android usaba siempre `PROOT_NO_SECCOMP=1` porque un filtro
  seccomp del host con `SECCOMP_RET_ERRNO` tiene precedencia sobre
  `SECCOMP_RET_TRACE` de PRoot. Ahora solo se fuerza cuando
  `/proc/self/status` reporta `Seccomp != 0`; con `Seccomp: 0` se usa la vía
  rápida. Medido localmente: ~22 ms vs ~30 ms de arranque del perfil Android
  (5 repeticiones alternadas, no es garantía universal). Las extensiones
  (`--sysvipc`, swap/bpf/perf/handle) siguen emulando correctamente con la
  vía rápida (verificado con probe).

### SELinux (libsepol)

- Versión fijada: selinux userspace v3.12.1 (URLs con `v3.12.1`, sha256
  verificados en `scripts/build-selinux-tools.sh`).
- El evaluador enlaza `libsepol.a` estáticamente (usa APIs internas de
  policydb/sidtab para counts y versión) y devuelve siempre
  `classification:"simulated"`. No toca política del kernel.
- Fixture sintético (no AOSP) con MLS/MCS; 14/14 checks del evaluador.

## Decisiones arquitectónicas

1. Seccomp: perfiles compilados offline a BPF clásico (formato `TRBP` v1 +
   manifiesto con hashes/procedencia). El runtime solo lee, valida y llama
   `prctl`; cero compilación en ejecución.
2. `termux-exec-ns` instala el filtro tras chroot y drop de uid, antes de
   `execvpe`, sin proceso extra. `--fidelity fast` corre como app uid 10001,
   usa dispositivos mínimos, `--no-host-sys`, `--no-host-bind`, getprop
   read-only ligado por bind y perfil seccomp.
3. `--selinux simulated` en fast añade `RET_ERRNO(EACCES)` a `link`/`linkat`
   (aproximación global, no consciente de etiquetas). `--selinux real` y
   `--fidelity microvm` fallan cerrado.
4. `--profile android` sin `--fidelity` conserva el comportamiento PRoot
   existente (compatibilidad).
5. Landlock para ns se aplica dentro de `termux-exec-ns` tras chroot/uid
   (el wrapper externo no puede montar userns con `no_new_privs`).
6. Policy packs SELinux referencian el binario dentro del propio pack
   (autocontenido); el evaluador es un CLI de simulación, no enforcement.

## Componentes implementados

- **Seccomp** (`policies/seccomp/`, `scripts/build-seccomp-policy-pack.py`,
  `src/termux-seccomp-load.h`, `src/termux-seccomp.c`): 4 packs
  (`android13-app-target28-{x86_64,aarch64}` + variantes
  `-simulated-selinux`), verificados reproducibles contra fuentes pinneadas.
- **Integración ns** (`src/termux-exec-ns.c`, `termux`):
  `--seccomp-profile`, `--minimal-devices`, `--no-host-sys`, `--bind`,
  `--landlock-write`; fix de remount RO de storage (faltaban
  `MS_NOSUID|MS_NODEV|MS_NOEXEC`); CLI `--fidelity`, `--selinux`, reporte
  `android-compat:` en stderr.
- **SELinux** (`src/termux-selinux.c`, `scripts/build-selinux-{tools,evaluator}.sh`,
  `tests/selinux/`, `tests/test_selinux_evaluator.sh`,
  `policies/selinux/fixture-pack/`): evaluador libsepol + fixture + pack.
- **CLI** (`scripts/termux_policy.py`, `termux`): `policy info|validate|eval`,
  `compatibility report`, `doctor --json` con campos `seccomp_filter`,
  `selinux_evaluator`, `android_fast_profile`, `kvm`, `bpf_lsm`.
- **PRoot híbrido** (`termux`): seccomp fast path condicional en host sin
  filtro seccomp.
- **Diferencial** (`tests/android_compat/`): probe C raw-syscall, runner
  Python, referencia SM-G781U; 24 casos; M11 rev1/rev2.
- **Tests/bench** (`tests/test_android_compat.sh`, `tests/bench_compat.py`,
  `docs/bench-compat-results.csv`).
- **CI selectiva** (`.github/workflows/termux-runtime-compat.yml`, filtros
  acotados en `termux-runtime-qemu.yml`). Añadida pero **no ejecutada en
  GitHub** todavía (requiere push/PR; no autorizado en esta sesión).
- **Docs**: `ANDROID_COMPAT_ENGINE.md`, `POLICY_PACKS.md`,
  `DIFFERENTIAL_TESTS.md`, `KERNEL_ACCELERATION.md`, actualizaciones de
  COMPATIBILITY/LIMITATIONS/ARCHITECTURE/BENCHMARKS/RESEARCH/README.

## Resultados de pruebas locales (2026-12-16)

- `bash termux-runtime/tests/test_android_compat.sh`:
  **26 passed, 0 failed, 0 skipped**. Incluye M11 (rev1 rc=159, rev2 ok),
  close_range ENOSYS, hardlink estándar permitido vs simulado EACCES,
  uid 10001 + getprop, emulación híbrida PRoot bpf/perf/handle/swapon,
  fails-closed de `--selinux real` y `--fidelity microvm`.
- `bash termux-runtime/tests/test_selinux_evaluator.sh`:
  **14 passed, 0 failed**.
- Diferencial: host 24 PASS; host-seccomp 23 PASS + 1 UNSUPPORTED
  (hardlink SELinux); ns-fast 23 PASS + 1 UNSUPPORTED;
  ns-fast-selinux-sim 24 PASS; proot-android 2 PASS + 22 UNSUPPORTED (gap
  conocido: no aplica seccomp/SELinux pack).
- Landlock ns verificado: escritura rootfs/storage rw permitida; storage ro
  denegada; fallback no silencioso.
- Bench (`docs/bench-compat-results.csv`, 15 reps): launcher base p50
  15.7 ms vs +seccomp 16.6 ms (~+6%, ~1 ms, incluye lectura/validación de
  perfil); carga de perfil aislada p50 0.78 ms; overhead por syscall en
  ruido (open+close ~+4%, stat/getpid dentro de ±ruido); CLI fast p50
  37.9 ms; evaluador SELinux one-shot p50 0.95 ms. Repetir en CI para
  significancia (p95 alto en microbench).

## Bugs corregidos durante la sesión

- `termux-seccomp` leía header de 32 bytes pero el generador emitía 28;
  corregido y regenerados los packs.
- `build-seccomp-policy-pack.py` no añadía `?format=TEXT` en googlesource
  (descargaba HTML); corregido y `--check` reproducible.
- Fix de cherry-pick dejó un marcador `>>>>>>>` en `build.sh`; detectado y
  eliminado antes de commit.
- Manifest SELinux apuntaba a `../../../tests/...` (roto al instalar en
  store); ahora el pack incluye `fixture.policy` autocontenido.
- `termux policy eval` no pasaba el subcomando `eval` al evaluador; corregido.
- ns read-only storage fallaba remount en userns; corregido con flags.

## Pendientes / próximos pasos concretos

1. Ejecutar workflow de CI tras autorización de push y recoger run IDs y
   resultados aarch64 (host-seccomp) y del runner para userns.
2. Construir policy pack SELinux real desde fuentes AOSP pinneadas en CI
   (formato ya listo; no se incluye policy propietaria de dispositivo).
3. Medir en dispositivo/DroidLoom los errno exactos del grupo graceful y
   validar el perfil aarch64 en hardware; guardar JSON de referencia.
4. MicroVM: implementar pipeline CI de kernel compatible Android + SELinux
   enforcing + initramfs/rootfs Termux y conectar contrato
   `$STORE/microvm/<arch>`; hoy `--fidelity microvm` falla cerrado.
5. BPF LSM queda documentado como no viable sin privilegios; retomar solo si
   se autoriza un backend privilegiado opcional.
6. Evaluar caché de decisiones SELinux keyed por sha256 de política si el
   evaluador se usa en bucle (hoy one-shot ~0.95 ms).
7. Añadir perfiles para más versiones Android/targetSdk (generador ya
   parametrizable por commit Bionic) cuando haya evidencia de dispositivo.

## Identificadores de workflows / artefactos

- Workflow nuevo: `.github/workflows/termux-runtime-compat.yml`
  (jobs: policy-packs, host-seccomp-matrix, selinux-evaluator,
  fast-runtime-x86_64). Sin RUN_ID todavía (no ejecutado).
- Bench local: `termux-runtime/docs/bench-compat-results.csv`.
- Reporte diferencial local: `/tmp/opencode/diff-report2.json` (no
  trackeado; regenerable con el runner).
