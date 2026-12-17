# Android Compatibility Engine — progreso técnico

Última actualización: 2026-12-16. Este documento es la memoria persistente
entre compactaciones y sesiones. Mantenerlo actualizado con cada avance real.

## Objetivos

- Motor de compatibilidad Android independiente del backend de ejecución
  (`fast`/ns nativo, `hybrid`/PRoot, `kernel` opcional, `microvm` opcional).
- Seccomp nativo fiel a los perfiles AOSP/Bionic + deltas medidos en
  dispositivo (regresión Termux Nix M11).
- Evaluador SELinux en espacio de usuario sobre libsepol y policy packs
  versionados (sin presentar simulación como SELinux enforcing real).
- Restricciones de bajo overhead en el backend rápido (namespaces, seccomp,
  Landlock) sin perder la filosofía crear→ejecutar→destruir.
- Pruebas diferenciales reutilizables, CI selectiva y documentación honesta
  de cobertura/limitaciones.

## Estado del entorno local (auditoría 2026-12-16)

- Host: Linux 7.3.8-arch1-1 x86_64, 8 CPU, ~7 GiB RAM, sin SELinux activo.
- `unshare --user --map-root-user --mount` funciona. Landlock ABI 11.
- `/dev/kvm` presente; `qemu-system-x86_64`, `docker`, `gh` disponibles.
- `Seccomp: 0` en el shell del agente.
- PRoot nativo presente en `proot/src/proot`; `termux run` (ns) y
  `termux run --profile android --backend proot` funcionan.
- Rootfs `~/.termux-runtime/rootfs` (x86_64) y `rootfs-aarch64` provisionados.
- libsepol/libselinux **no** instalados en el host; se compilarán desde
  tarball en `~/Develop/.tmp` (sin instalación global) o en CI.
- Archivos locales sin trackear del usuario que NO se deben tocar:
  `proot/build-host/`, `proot/docs/operations/host-build.md`,
  `proot/tests/build/test_host_package.sh`,
  `termux-runtime/julia_1.12.6_aarch64.deb`,
  `termux-runtime/src/termux-landlock` (binario).

## Hallazgos de investigación

### Regresión M11 (termux-nix)

- `termux-nix` documenta en `docs/ANDROID-CONSTRAINTS.md` y
  `packages/nix/0007-android-seccomp-syscalls.patch`:
  - Teléfono físico SM-G781U, Android 13, kernel 4.19.113, aarch64,
    targetSdk 28, SELinux Enforcing, `Seccomp: 2`, Termux app uid de app.
  - Syscalls letales (SIGSYS, sin ENOSYS): `openat2` (437), `fchmodat2` (452),
    `clone3` (435), `open_tree` (428), `move_mount` (429),
    `landlock_create_ruleset`/`add_rule`/`restrict_self` (444-446),
    `epoll_pwait2` (441), `io_uring_setup` (425), `rseq` (293/334),
    `futex_waitv` (449).
  - Degradan con error normal (no SIGSYS): `close_range`, `statx`,
    `memfd_create`, `copy_file_range`, `membarrier`, `capget`, `renameat2`,
    `pidfd_open` (el documento cita ENOSYS explícitamente para close_range;
    el resto no fija errno exacto en el texto, se modela ENOSYS y se marca
    como aproximado hasta medirlo en dispositivo).
  - Nix 2.36 probaba `openat2`/`fchmodat2` esperando ENOSYS; el parche 0007
    evita esas syscalls bajo `__ANDROID__`.
- SELinux `untrusted_app` (targetSdk 27/28, `private/untrusted_app_27.te`)
  permite `execute_no_trans` sobre `app_data_file` para targetApi ≤28 y
  deniega hardlinks en app data (EACCES) en dispositivo con SELinux enforcing.
- AOSP Bionic (`system/bionic/libc`):
  - `SYSCALLS.TXT` genera la allowlist base; `SECCOMP_ALLOWLIST_*` y
    `SECCOMP_BLOCKLIST_*` la ajustan; `seccomp_policy.cpp` instala filtro
    con `SECCOMP_RET_ALLOW` / `SECCOMP_RET_TRAP` (disallow) y comprueba
    arquitectura. Pin de investigación: rama `android13-release`,
    commit `0b981d1ec055efaef86d8a5d402cf1b3167ba10b`.
  - En el filtro de app, syscalls fuera de allowlist terminan en `TRAP`
    (SIGSYS) — de ahí que syscalls "modernas" maten en vez de devolver ENOSYS.
  - Deltas de dispositivo medidos difieren de la allowlist AOSP 13 en
    algunos nombres (close_range/copy_file_range/membarrier degradan):
    se modelan como overrides explícitos del policy pack con evidencia.

### PRoot

- El perfil Android usa `PROOT_NO_SECCOMP=1` porque el filtro seccomp de
  PRoot usa `SECCOMP_RET_TRACE`, y un filtro seccomp heredado del host con
  `SECCOMP_RET_ERRNO` tiene mayor precedencia que `TRACE` (la syscall se
  resuelve sin parada ptrace y las extensiones no pueden emularla).
- En hosts sin filtro seccomp activo (`Seccomp: 0`) la vía rápida podría
  habilitarse si las extensiones del perfil añaden sus syscalls al filtro.
  Hay que probarlo y medir antes de cambiar el comportamiento por defecto.
- PRoot también desactiva seccomp para 32-bit nativo (ABI) en el perfil
  actual; no tocar sin prueba.

## Decisiones arquitectónicas

1. Seccomp nativo: perfiles compilados offline a BPF clásico (formato `.bpf`
   versionado + manifiesto con hashes y procedencia). El cargador C sólo lee,
   valida y llama `prctl(PR_SET_NO_NEW_PRIVS/PR_SET_SECCOMP)`; cero compilación
   en tiempo de ejecución.
2. Integración rápida: `termux-exec-ns` instala el filtro justo antes de
   `execvpe` (tras chroot y drop de uid), sin proceso extra.
3. El perfil Android en backend rápido se aplica sólo en arquitectura nativa
   coincidente; nunca se aplica un filtro de otra arquitectura (QEMU).
4. SELinux: el evaluador usa libsepol en espacio de usuario. Sus decisiones se
   etiquetan `simulated`, nunca `real`. La restricción de hardlink se emula
   con seccomp `RET_ERRNO(EACCES)` sólo bajo el perfil simulado explícito.
5. Se preserva el comportamiento existente de `--profile android` (PRoot) por
   defecto; la nueva selección se expone con `--fidelity fast|hybrid|...` y
   `--selinux off|simulated|real`.

## Componentes implementados

- (en curso) Seccomp nativo y policy packs.
- (en curso) Evaluador SELinux.

## Componentes pendientes

- Integración CLI `--fidelity`, `--selinux`, `doctor --json` extendido.
- Pruebas diferenciales multi-backend y referencia de dispositivo.
- Benchmark de overhead del motor.
- PRoot híbrido con seccomp seguro.
- Aceleración kernel (evaluación BPF LSM).
- MicroVM opcional.
- CI selectiva y workflows por componente.

## Próxima acción concreta

Implementar `scripts/build-seccomp-policy-pack.py`, `termux-seccomp`/integración
en `termux-exec-ns.c`, perfiles `.bpf` y test M11; integrar evaluador SELinux
del subagente y conectar la CLI.
