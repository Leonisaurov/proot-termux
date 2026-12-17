# Android Compatibility Engine — progreso técnico

Última actualización: 2026-12-17. Memoria persistente entre compactaciones
y sesiones. Mantener actualizado con cada avance real.

## Objetivos

- Motor de compatibilidad Android independiente del backend (`fast`/ns
  nativo, `hybrid`/PRoot, `kernel` opcional, `microvm` opcional).

## Cierre técnico v0.2.0 (2026-12-17)

- **Auditoría final**: revisados todos los cambios de la rama respecto a
  `main` (85 archivos), incluyendo CLI, backend fast/ns, PRoot híbrido,
  microVM, shim libselinux, packs de políticas, workflows y documentación.
  Se corrigieron los problemas reales de esta fase (PTY/overlay/red/Nix,
  mensajes de estado, desinstalación segura, sanitización de identificadores
  del dispositivo, contradicciones documentales y tests offline). No se
  hicieron refactorizaciones amplias del núcleo PRoot.
- **MicroVM**:
  - PTY interactiva real: `init.c` monta `devpts` antes de cargar la política,
    crea un par PTY en el dominio `untrusted_app_27`, usa
    `/dev/trvm-console` (label `owntty_device`) como relé serie, `setsid`/
    `TIOCSCTTY`, modo raw en el host, Ctrl+C/SIGINT real, Ctrl+D y job
    control; `SIGWINCH` del host se traduce a marcador fuera de banda y
    `TIOCSWINSZ` en el invitado. `run-microvm.py` activa PTY automáticamente
    cuando stdin/stdout son TTYs (`--pty`/`--no-pty`); el modo archivo sigue
    siendo byte-exacto para no-TTY. `termux shell --profile android
    --fidelity microvm` funciona interactivo.
  - Rootfs escribible: overlay qcow2 copy-on-write por invocación (efímero por
    defecto, imagen base reutilizable/read-only); `--persistent-overlay FILE`
    conserva estado seleccionado; sin `qemu-img` se reporta
    `writable_rootfs=false` y no se finge escritura. Campo `max_rss_kb` en el
    JSON del runner.
  - Red opcional `--network`: QEMU user networking 10.0.2.0/24, gateway
    10.0.2.2, DNS 10.0.2.3, interfaz virtio-net estática configurada antes de
    cargar la política y `resolv.conf` del invitado.
  - Kernel 6.6 con `VIRTIO_NET`, `UNIX98_PTYS` y `DEVPTS_MULTIPLE_INSTANCES`
    además de SELinux/EXT4_FS_SECURITY/VIRTIO ya existentes.
  - Pruebas microVM ampliadas de 16 a **20** (overlay efímero, persistencia
    opcional, PTY input/Ctrl+C exit 42, resize 40x120); `microvm_pty_test.py`
    reproduce los casos PTY con un PTY real del host.
- **Termux Nix M13**: suite funcional PRoot ampliada con `nix flake show
  termux`, `nix build termux#hello` (reutilización de store firmado),
  `nix shell termux#hello --command hello`, ciclo `nix profile
  add/list/remove/rollback` en perfil desechable y `pkg rollback` (42 PASS).
  Nuevo job CI `nix-functional-microvm-x86_64` ejecuta una aceptación M13
  acotada (`tests/nix/guest_microvm.sh`, 26 checks) dentro del backend
  microVM con overlay escribible y `--network` (reporte `backend=microvm`),
  separado del workflow Nix de PRoot; verificado localmente con KVM:
  `PASS=26 FAIL=0` en ~8.6 s. Motivo del alcance: los runners GitHub no tienen
  KVM (TCG funcional); un intento con la suite completa de 42 pruebas llegó a
  35 PASS y agotó 40 min en las activaciones repetidas del perfil `pkg`, por
  eso el ciclo pesado queda en PRoot y el microVM valida bootstrap/firma,
  flake/search/show/build/shell, perfil desechable y consultas de catálogo
  firmado. Se habilitó MTTCG x86_64 (`-smp 2`) para el TCG funcional sin
  cambiar la etiqueta `HOST_LIMITATION`. La red microVM requirió elegir `eth0`
  en lugar de `sit0` (pseudo-túnel que aparecía primero en sysfs).
- **Reproducibilidad Nix M13**: el release `m13` de termux-nix fue
  republicado el 2026-12-17 con nuevo manifiesto firmado; el pin antiguo
  (`d452fbf8…`) ya no validaba en caché limpia. Pin actualizado al asset
  firmado vigente (`79e88527…`, 113,328,863 bytes) en
  `prepare-nix-rootfs.py`, workflows y docs (clave de caché nueva).
- **CLI/UX**: `termux update`, `termux uninstall --yes` con validación de
  ruta, `termux doctor` informa PTY/overlay/`qemu-img`, `termux microvm
  status` describe consola/overlay/red, opciones `--persistent-overlay` y
  `--network` en `run`/`microvm run`; ayuda y README reescritos para usuario
  nuevo (instalación, backends, microVM, Nix, fidelidad, límites).
- **Privacidad/docs**: eliminados modelo/identificadores y categorías MCS
  exactas del dispositivo físico de README/docs/referencia/manifests; la
  referencia física queda genérica y reutilizable. Contradicciones de
  rootfs read-only/PTY obsoletas corregidas en `COMPATIBILITY`,
  `KERNEL_ACCELERATION`, `LIMITATIONS`, `ANDROID_COMPAT_ENGINE`,
  `SELINUX_CONTEXT_RESOLUTION`.
- **Rendimiento**: comparativa de cierre en `BENCHMARKS.md` (nativo, fast ns,
  fast Android, +SELinux sim, PRoot, microVM KVM local con boot/`prep_ms`/
  RSS/almacenamiento y microbench de filesystem); TCG sigue etiquetado
  `HOST_LIMITATION` y no se presenta como KVM.
- **CI de cierre**: ver tabla de RUN_IDs al final de este documento.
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
| `49957886312` / `49957886232` | Android compatibility engine / Architecture matrix | PASS 6/6 y PASS 4/4 (commit `21fc97d648`, packs TRCX + shim) |
| `49958503881` | Android compatibility engine | PASS 6/6 (commit `c7b060fe1c`, microVM exec + primera versión TRDC) |
| `49958503941` | Termux runtime architecture matrix | FAIL por espejo apt de Termux desincronizado (`File has unexpected size` en `Packages.bz2`, ajeno al cambio); rerun posterior `49960830259` PASS 4/4 |
| `49960830320` | Android compatibility engine | PASS 6/6 (commit `368b909781`; `fast-runtime-x86_64` incluyó el corpus Termux/Nix) |
| `49960830259` | Termux runtime architecture matrix | PASS 4/4 (x86_64, i686, aarch64, armv7) |
| `49960942196` … `49966176772` | Termux runtime microVM image | iteraciones de microVM exec; fallos en mapeo uid/userns, labels 9p y handshake de enforcing; `49966176772` falló de forma intermitente en `read()` del pipe heredado (ver bugs) |
| `49967423643` | Termux runtime microVM image | cancelado por `concurrency` al publicar el fix del handshake |
| `49967638030` | Termux runtime microVM image | **PASS** (commit `1cb963cbbe`): smoke + `test_microvm_exec.sh` 7/7 + corpus con `VERIFIED_KERNEL`; KVM ausente en runner => TCG `HOST_LIMITATION` |
| `49979171596` | Termux runtime microVM image | **PASS** (commit `5a1278c4f1`): arranque enforcing=1 sin ventana permisiva (`enforce_boot=1`), 14/14 exec tests previos, per-inode labels ext4, seccomp en microVM, corpus microVM |
| `49979959059` | Android compatibility engine | **PASS 6/6** (commit `1742c56409`; CLI/microVM previos) |
| `49982427530` | Android compatibility engine | **PASS 6/6** (commit `2bab487df2`): `test_selinux_context.sh` 48/48 (batch, AOSP14, 155 decisiones TRDC vs libsepol), probe de shim ampliado, 36/36 compat |
| `49982427554` | Termux runtime architecture matrix | **PASS 4/4** (x86_64, aarch64, i686, armv7) |
| `49982427544` | Termux runtime Nix functional suite | **PASS** (commit `2bab487df2`): bootstrap `m13` firmado verificado, unit tests termux-nix 46/46, suite funcional real **PASS=30 FAIL=0** (`elapsed=804.6s`) |
| `49982427669` | Termux runtime microVM image | job x86_64 **PASS** (16/16 exec + corpus); job aarch64 falló en smoke por `mount_selinuxfs ENODEV` (defconfig arm64 sin `selinux` en `CONFIG_LSM`/`SECURITY_NETWORK`); corregido en `97ba07b952` |
| `49983827483` | Termux runtime microVM image | aarch64 smoke falló tras activar SELinux con kernel sin `EXT4_FS_SECURITY` (`has no security xattr handler`, labels unlabeled); corregido en `c28a3ad7d8` |
| `49986242774` | Termux runtime microVM image | aarch64: smoke PASS (enforcing=1), exec 10/16: falló el probe freestanding por `_start` aarch64 GCC (`naked` ignorado → SIGSEGV); corregido a asm superior (`8731b025a3`) y build clang/lld (`0a7148441c`) |
| `49987774520` | Android compatibility engine | **PASS 6/6** (commit `8731b025a3`; probe aarch64 corregido) |
| `49988529300` | Termux runtime microVM image | **PASS x86_64 + aarch64**: smoke `enforce_boot=1` (`boot_ms` TCG 2.33 s / 5.22 s, `prep_ms` 93/44 ms), 16/16 exec tests en ambas, per-inode labels, seccomp, señales/cleanup y corpus microVM 10 PASS/1 VERIFIED_KERNEL/3 NOT_TESTED (corpus aarch64 aún sin `microvm` por binario QEMU hardcodeado) |
| `49989108068` | Android compatibility engine | **PASS 6/6** (commit `e6f86c500e`; corpus `microvm` arreglado para QEMU aarch64) |
| `49989108226` | Termux runtime microVM image | **PASS x86_64 + aarch64** final: smoke `enforce_boot=1`, **16/16** tests exec en ambas, corpus con `microvm` PASS 10 / `VERIFIED_KERNEL` 1 / `NOT_TESTED` 3 también en aarch64 (`failed=false`), fast envs `HOST_LIMITATION` 14/14 |
| `50003506358` | Android compatibility engine | **PASS 6/6** (commit `858c411a56`): validación TX/dispositivo físico, shim status device-compatible (`mls=0`, `enforce=-1`), casos `nix_*`/`NOT_APPLICABLE`, regresiones offline 39/39 |
| `50003506414` | Termux runtime microVM image | **PASS x86_64 + aarch64** (commit `858c411a56`): 16/16 exec tests en ambas, corpus microVM con casos `nix_*` en `NOT_TESTED` (rootfs APT sin Nix), smoke enforcing=1 y artefactos subidos |
| `50011326097` | Termux runtime Nix functional suite | **PASS** (commit `b7ac26655a`): suite ampliada `PASS=42 FAIL=0` en 1302 s (flake show/build/shell, profile add/remove/rollback, pkg rollback) |
| `50011326323` | Termux runtime architecture matrix | **PASS 4/4** (x86_64, aarch64, i686, armv7) |
| `50015341138` | Termux runtime architecture matrix | **PASS 4/4** (commit `b5ad0bcf29`) |
| `50015341213` | Android compatibility engine | **PASS 6/6** (commit `b5ad0bcf29`; incluye regeneración/validación de packs AOSP tras sanitizar el manifest) |
| `50011465618` | Termux runtime microVM image | x86_64 + aarch64 **PASS** con kernel 6.6 `VIRTIO_NET`/`UNIX98_PTYS`, 20/20 exec tests (PTY/overlay/persistencia/seccomp) en ambas; job `nix-functional-microvm-x86_64` falló en `apt-get update` por repo externo Microsoft 403 (corregido en workflow) |
| `50037229975` | Android compatibility engine | **PASS 6/6** (commit `189c82e404`, incluye packs AOSP y pin Nix actualizado) |
| `50037230108` | Termux runtime microVM image | **PASS x86_64 + aarch64 + Nix microVM**: 20/20 exec tests en ambas, smoke Nix M13 acotado `PASS=26 FAIL=0` en 60.7 s (`backend=microvm`, overlay escribible + red `eth0`) |
| `50037230281` | Termux runtime Nix functional suite | **PASS** (commit `189c82e404`, pin firmado m13 `79e88527…`): suite completa **PASS=42 FAIL=0** en 300.9 s |
| `50038500329` | Android compatibility engine (`main`) | **PASS 6/6** (commit `ceca145708`, post-integración) |
| `50038500135` | Termux runtime microVM image (`main`) | **PASS x86_64 + aarch64 + Nix microVM** (commit `ceca145708`; kernel 6.6, 20/20 tests en ambas, Nix smoke `PASS=26`) |
| `50038500284` | Termux runtime Nix functional suite (`main`) | **PASS** (commit `ceca145708`; suite completa M13 `PASS=42` con pin `79e88527…`, 8m3s) |
| `50038500127` | Termux runtime architecture matrix (`main`) | **PASS 4/4** tras relanzar `armv7` (fallo transitorio de preflight QEMU; x86_64/aarch64/i686 pasaron al primer intento) |
| `50040982817` | Build proot (`main`) | **PASS build + release**; publicada release `proot-5.1.107.99-127` con `proot-5.1.107.99-127-aarch64.pkg.tar.xz`, `termux-runtime-0.2.0.tar.gz` y `SHA256SUMS` |

## Hallazgos verificados

### Termux Nix M11 y seccomp

- Referencia física Android 13 (API 33, targetSdk 28, kernel 4.19,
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

### Contextual SELinux / libselinux simulado (2026-12-17)

- **TRCX/1 `contexts.bin`** generado offline desde AOSP `private/file_contexts`
  + `vendor/file_contexts` + `private/seapp_contexts` (AOSP 13: 978 reglas de
  archivo, 36 reglas seapp, 529 tipos, 94.5 KB; AOSP 14: 1040/43/542, 100.9 KB).
  Semántica de `libselinux` (`label_file.c`/`android_platform.c`): match
  anclado de ruta completa, última regla gana, prioridad exacta sobre regex,
  filtro por modo, stem prefilter, expansión de alternancias iniciales
  `/(a|b)rest` conservando `hasMetaChars` original para el orden, `\d` PCRE
  traducido a POSIX ERE, regex compiladas perezosamente con prefilter de
  prefijo literal, precedencia de `seapp_contexts` y niveles MCS
  `levelFrom=app|user|all` (uid 10001 -> `s0:c1,c256,c512,c768`), override de
  rutas app-data (equivalente a `pkgdir_selabel_lookup`).
- **TRDC/1 `decisions.bin`**: máscaras de acceso precomputadas vía nuevo modo
  `termux-selinux batch` (una carga de política por pack) y `class-perms`.
  AOSP 13: 4 dominios × 500 tipos × 6 clases = 12000 máscaras (63.3 KB);
  AOSP 14: 5 × 509 × 6 = 15270 (76.7 KB). Dominios targetSdk de cada release,
  tipos de file_contexts/seapp, clases `file,dir,lnk_file,chr_file,sock_file,fifo_file`.
  Dominio/tipo/clase/permiso no listado o desajuste MLS -> `EOPNOTSUPP`,
  nunca allow implícito. `termux_policy.py validate --context-resolver`
  verifica hash/header TRCX y TRDC, reproduce los 12 ejemplos de resolución
  vía C y compara TRDC contra libsepol para targetSdk 28/30.
- **Shim Bionic `libtermux-selinux-sim-<arch>.so`** (opt-in sólo con
  `--selinux simulated`): preload sobre `libandroid-selinux.so` que responde
  `is_selinux_enabled`, `security_getenforce`, `getcon/getpidcon`, `*getfilecon`,
  `selabel_*`, `matchpathcon_*`, `security_check_context`, `setcon`,
  `selinux_check_access` (TRDC: allow/deny `EACCES`/`EOPNOTSUPP`),
  `selinux_android_*` (file_context_handle/setcontext/context_with_level/
  restorecon/restorecon_pkgdir). `setfilecon`/restorecon escriben sólo un
  overlay TSV privado por invocación en `$PREFIX/tmp` (limpiado al terminar),
  nunca `security.selinux` ni selinuxfs. Probe Bionic local verificado:
  labels correctos, `ENOENT` en archivo ausente y `<<none>>`, `EINVAL`
  contexto inválido, `EACCES` en `link` app-data, `EOPNOTSUPP` tipo no listado,
  overlay `tmp_after_set=shell_data_file`.
- **`termux-context` CLI**: `info`, `file`, `seapp`, `restorecon`,
  `selabel` (parser de `file_contexts` de texto con semántica APKC), `decide`,
  `bench`. `termux policy resolve ...` y `termux policy decide ...` los
  exponen. `restorecon` simulado es idempotente y `--dry-run` no escribe.
- **Reutilización APKC**: inspeccionado `apkc-web` rama
  `integracion-apkc-web`, workflow `aosp-l612-selinux.yml` y su probe
  diferencial (API 26/AArch64 `libselinux.so` desde fuentes pinneadas, PCRE2/
  crypto/packagelistparser, `fgets_unlocked`, `selabel_lookup` ENOENT/
  exact/regex). Se reutilizaron contratos/semántica/pruebas; no se reutilizó
  el binario antiguo (ABI/versión/dependencias incompatibles). Detalle en
  `docs/SELINUX_CONTEXT_RESOLUTION.md`.
- **Coste**: `--selinux simulated` frente a `off` ~+8.8% en arranque en frío
  (40.79 -> 44.38 ms p50) incluyendo plan, binds read-only, preload Bionic y
  mmap TRCX/TRDC; resolución in-process TRCX ~3.2 µs, seapp ~0.77 µs, TRDC
  ~0.15 µs. `--selinux off` sigue siendo el default y no paga shim/binds.

### MicroVM exec mode (2026-12-17)

- Kernel 6.6 con `PCI/VIRTIO/VIRTIO_PCI/9P_FS/NET_9P_VIRTIO/BINFMT_SCRIPT`
  built-in (cacheado en Actions por hash de `build-microvm.sh`).
- `microvm/init.c --stage3-exec`: rootfs 9p read-only con
  `fscontext="u:object_r:rootfs:s0"` y
  `context="u:object_r:app_data_file:s0:c1,c256,c512,c768"` (comillas para que
  el parser SELinux de opciones de montaje conserve las categorías MLS),
  devtmpfs con labels AOSP reales (`null_device`, `zero_device`,
  `random_device`), tmpfs efímero con `fscontext=tmpfs` y context
  `app_data_file:s0:c1,...` sobre `/tmp`, home y `$PREFIX/tmp`, proc, share de
  control 9p (`shell_data_file:s0`, dir 0777/archivos 0666); el padre init no
  hace chroot y conserva `zygote_exec` etiquetado en el initramfs. El hijo
  (dominio zygote) baja al uid/gid host del QEMU, crea un user namespace no
  privilegiado **antes** del chroot (`create_user_ns` rechaza `current_chrooted`)
  mapeando el uid/gid 10001 al del usuario host, restaura `PR_SET_DUMPABLE`,
  hace chroot, dyntransition a `u:r:untrusted_app_27:s0:c1,c256,c512,c768`;
  handshake por pipes (el padre espera a que `/proc/<pid>/syscall` muestre
  `read(fd 11)` bloqueado antes de escribir `enforce=1` y liberar); protocolo
  de archivos precreados `trvm-request/stdin/stdout/stderr/result`
  (argv/env/cwd binario con magic `TRREQ1`, `done=1`,
  exit/signal/errno/context). `argv[0]` se resuelve con el `PATH` del request
  mediante `execve` propio (glibc `execvpe` ignora el `envp` del llamador).
- `run-microvm.py` exec mode: crea mountpoints vacíos idempotentes en el
  rootfs host (`tmp,home,proc,dev,sys`, home/usr-tmp), espera `done=1`,
  verifica serial `MICROVM_ENFORCE value=1` y `context=u:r:untrusted_app_27:*`,
  propaga stdout/stderr bytes y exit/signal, timeout 124 con kill/cleanup,
  `json-out` con `context_check_ok`/`enforce_check_ok`. `--fidelity microvm`
  del CLI despacha a este runner y falla cerrado si falta imagen/rootfs.
- `tests/test_microvm_exec.sh`: stdio/exit/env/cwd/args, stdin, bytes binarios,
  Bionic `true`, hardlink denegado por SELinux real, timeout, CLI fidelity.
  Verificado 7/7 en local (KVM y TCG; `id -u` = 10001, `enforce=1`) y en CI
  `49967638030` (`test_microvm_exec.sh` 7/7, corpus microVM con
  `VERIFIED_KERNEL`).
- Limitaciones explícitas: sólo x86_64; labels rootfs por mount context (no
  por archivo); stdio por archivos (no streaming interactivo); seccomp BPF no
  aplicado dentro de la microVM todavía; sin snapshots/sesión persistente;
  `boot_ms≈2.0–2.1 s` con KVM local y `≈3.6 s` en TCG CI (sin claim de
  rendimiento TCG).

### Corpus consumidor Termux/Nix

- `tests/android_compat/corpus.py`: 14 casos (Bionic, pipeline/subproceso,
  archivos, symlink, hardlink/SELinux, dpkg-query/apt-get, uid app, Nix
  version/eval si está instalado) + policy checks (TRCX/TRDC/libsepol) y
  matriz VERIFIED_KERNEL/VERIFIED_SIMULATION/POLICY_EVALUATED/APPROXIMATE/
  UNSUPPORTED/HOST_LIMITATION/NOT_TESTED. Física `NOT_TESTED` (sin acceso a
  dispositivo en esta ejecución; referencia física documentada).
- Local base rootfs (sin Nix): `ns-fast` 10 PASS/1 UNSUPPORTED(SELinux)/3
  NOT_TESTED; `ns-fast-selinux-sim` 10 PASS/1 VERIFIED_SIMULATION/3 NOT_TESTED;
  `proot-android` 10 PASS/1 UNSUPPORTED/3 NOT_TESTED; `microvm` 10 PASS/1
  VERIFIED_KERNEL(hardlink)/3 NOT_TESTED; 6 policy checks PASS.
  En CI `49967638030` (sin userns en runner) los entornos fast reportan
  `HOST_LIMITATION` 14/14 (nunca PASS) y `microvm` 10 PASS/1 VERIFIED_KERNEL/
  3 NOT_TESTED.

## Componentes implementados

- Seccomp packs + generador (`scripts/build-seccomp-policy-pack.py`,
  `policies/seccomp/`, `src/termux-seccomp*`, integración en
  `src/termux-exec-ns.c`).
- Backend fast Android (`--fidelity fast`, app uid 10001, dispositivos
  mínimos, sin `/sys`, fs isolation, getprop read-only, seccomp, Landlock
  interno, `--android-kernel host|4.19`, `--selinux off|simulated`).
- SELinux evaluator libsepol (`src/termux-selinux.c`, info/eval/
  validate-context/allowed/transition/class-perms/batch) + fixture + AOSP
  packs (TRCX/1 `contexts.bin`, TRDC/1 `decisions.bin`, plan) + validador con
  reevaluación en vivo y cross-check TRCX/TRDC.
- Resolvedor contextual `src/termux-context*` + shim Bionic
  `src/selinux-shim.c` (`scripts/build-selinux-shim.sh`) + `restorecon`
  simulado + CLI `termux policy resolve|decide`.
- MicroVM exec: `microvm/init.c` + `run-microvm.py` + `tests/test_microvm_exec.sh`;
  `termux microvm run` y `--fidelity microvm`.
- CLI `termux policy info|validate|plan|resolve|decide|eval`,
  `termux microvm status|test|run`, `termux compatibility report`,
  `doctor --json` extendido.
- PRoot híbrido con seccomp fast path si host `Seccomp: 0` (verificado en
  CI y local; extensiones emulan bpf/perf/handle/swap).
- Diferencial (`tests/android_compat/` + `corpus.py`), regresión
  `test_android_compat.sh`, `test_selinux_context.sh` (42 checks),
  benchmark `bench_compat.py`, probe kernel `test_kernel_accel_probe.sh`.
- CI selectiva `termux-runtime-compat.yml` y `termux-runtime-microvm.yml`.
- Documentación: ANDROID_COMPAT_ENGINE, POLICY_PACKS, DIFFERENTIAL_TESTS,
  KERNEL_ACCELERATION, PROGRESS y actualizaciones de README/ARCHITECTURE/
  COMPATIBILITY/LIMITATIONS/BENCHMARKS/RESEARCH.

## Resultados locales (2026-12-16/17)

- `bash tests/test_android_compat.sh`: **36 passed, 0 failed, 0 skipped**
  (incluye probe kernel accel, M11, kernel419, hardlink estándar vs simulado,
  AOSP 13/14, plan fast, PRoot híbrido, fails-closed y probe Bionic del shim
  simulado con labels/decisiones/overlay).
- `bash tests/test_selinux_context.sh`: **42 passed, 0 failed** (TRCX/1
  AOSP 13/14, file_contexts/seapp/app-data/MCS, selabel texto APKC, TRDC/1,
  restorecon idempotente/dry-run).
- `bash tests/test_selinux_evaluator.sh`: **14 passed, 0 failed**.
- `python3 scripts/termux_policy.py validate --evaluator ... --context-resolver ...`:
  todos los packs, plan, TRCX/TRDC, decisiones AOSP targetSdk 28/29/30/32
  (13) y 28/29/30/32/34 (14) reproducidos por el evaluador (PASS).
- `bash tests/test_kernel_accel_probe.sh`: `HOST_LIMITATION` sin cambios.
- Corpus local: ver sección anterior; 0 FAIL.
- Bench (`docs/bench-compat-results.csv`, 9 reps, 2026-12-17): seccomp
  +1.1% stat, +3.4% open+close, +9.1% getpid (≤10%); cold start profile
  +6.5% (ruido de esta corrida); fast `--selinux simulated` +8.8%; evaluador
  AOSP one-shot 15–16 ms; TRCX ~3.2 µs, seapp ~0.77 µs, TRDC ~0.15 µs.
- Landlock ns verificado (rootfs/storage rw sí; ro denegado).

## Fase de consolidación y fidelidad (2026-12-17)

### Prioridad 1 — arranque microVM sin ventana permisiva

- Rediseño completo de `microvm/init.c`: el kernel arranca con
  `selinux=1 enforcing=1`; **no hay `setenforce(0)` ni bypass de permisos tras
  cargar la política**. Antes de cargar la política solo se montan
  proc/sysfs/selinuxfs/devtmpfs y las imágenes ext4; al cargar la política el
  kernel pasa a enforcing de inmediato. La única operación posterior del
  bootstrap es el `label_file("/init", init_exec)` permitido por `kernel.te` y
  el `exec` que dispara `domain_auto_trans(kernel, init_exec, init)` (verificado
  bajo enforcing). El padre init abre `/rootfs/dev/console`
  (`console_device`), el hijo hace chroot, baja a uid/gid 10001 y ejecuta
  `/run/trvm-zygote-exec` (`zygote_exec`) -> transición `init -> zygote`; el
  zygote verifica `u:r:zygote:s0` y hace `dyntransition` a
  `u:r:untrusted_app_27:s0:c1,c256,c512,c768`.
- Se eliminaron el user namespace (`class user_namespace` no existe en la
  política AOSP 13 y enforcing lo denegaría), el mapeo de uid al host, los
  pipes `fd 10/11` y el handshake basado en ventana permisiva. El padre solo
  espera y registra `MICROVM_ENFORCE value=1`; el estado se verifica además con
  `MICROVM_ENFORCE_BOOT value=1` (`enforce_boot=1` en el JSON del runner, que
  exige ambos valores en `ok`).
- Regresiones: smoke y ejecución (`test_microvm_exec.sh`) exigen
  `enforce_boot=1`, `enforce=1`, contexto exacto y fallos reales del kernel;
  `check_meta` rechaza el caso sin `enforce_boot=1`.

### Prioridad 2 — seccomp dentro de la microVM y regresiones Termux Nix

- `run-microvm.py --seccomp-profile ID` (por defecto
  `android13-app-target28-<arch>`) pasa el ID por cmdline; la imagen raíz lleva
  los packs TRBP en `/seccomp`; el hijo de comando de `init` resuelve `argv[0]`
  con el `PATH` del request e instala el filtro (`PR_SET_NO_NEW_PRIVS` +
  `PR_SET_SECCOMP`) inmediatamente antes de `execve`. El programa invitado
  arranca filtrado desde su primera instrucción.
- Verificado localmente y en CI (`49979171596`): `openat2` letal muere SIGSYS
  (signal 31, rc 159); `close_range` allowlisted llega al kernel Linux 6.6
  (`rc=0`); `-kernel419` devuelve `ENOSYS` (errno 38); `off` deja `openat2`
  sin filtrar (`ENOENT`); regresión Nix M11: `rev1` muere SIGSYS y `rev2`
  portable fallback funciona bajo el mismo perfil.

### Prioridad 3 — entorno reproducible termux-nix real

- Script `scripts/prepare-nix-rootfs.py`: bootstrap publicado por
  `Leonisaurov/termux-nix` release `m13` (SHA-256 fijado
  `79e88527…`, manifiesto `.json`+`.json.sig` verificado contra
  `keys/catalog-metadata.pub.pem`, repo fijado en
  `b69de7fa8cfd23fc55d63917c65284b40cebd866`), validación estructural y swap de
  prefijo con el workaround TR-007 (`opt/aosp` y shims del runtime) documentado.
- Workflow `.github/workflows/termux-runtime-nix.yml`: descarga/cachea y
  verifica el bootstrap firmado, ejecuta los tests unitarios del repo
  termux-nix (46/46 PASS local y en CI antes del paso funcional) y crea el env.
- Suite funcional real (`tests/test_nix_runtime.sh` +
  `tests/nix/guest_functional.sh`) vía proot: ambiente, Nix 2.36.0 m13 marker,
  config `require-sigs`/HTTPS, `nix eval --json 1+1`, `nix store
  prefetch-file`, búsqueda flake firmada `termux`, `pkg update`, `pkg install
  hello` desde cache firmada, ejecución `Hello, world!`, `pkg info/files`,
  `pkg reinstall` (nueva generación), `pkg rollback` (vuelve a la generación
  anterior), `pkg upgrade`, `pkg remove` + verificación de ausencia y `pkg
  clean`. Estado de la última ejecución en la tabla CI; nunca se reporta como
  PASS sobre un rootfs sin Nix.

### Prioridad 4 — pruebas de resolución contextual e interfaces simuladas

- `test_selinux_context.sh` ampliado a **48/48 PASS**: `termux-context batch`
  (orden/errno por línea), AOSP 14 file_contexts/seapp, restorecon simulado y
  cross-check en vivo de **155 decisiones TRDC/1 vs libsepol** sobre AOSP 13/14
  (`classification:"simulated"`, engines `decision-table`/`libsepol`, 0
  mismatches).
- `selinux_sim_probe.c` y `test_android_compat.sh` ampliados: `selabel_lookup`
  y `matchpathcon` para linker/bash/libc, matriz TRDC allow/deny/EOPNOTSUPP
  (`access_write_data=0`, `access_exec_data=0`, `access_read_rootfs_dir=-1`,
  tipo/clase/permiso/dominio desconocidos `-1 errno=95`), `setfilecon` inválido
  y `selinux_android_restorecon` sobre overlay privado. 36/36 PASS local.
- Separación mantenida: simulación de API (`simulated`/`VERIFIED_SIMULATION`),
  evaluación libsepol (`POLICY_EVALUATED`/engine `libsepol`), y aplicación real
  en microVM (`VERIFIED_KERNEL`, kernel Linux 6.6 enforcing).

### Prioridad 5 — etiquetas SELinux por archivo en la microVM

- `microvm/build-rootfs-image.py` construye una imagen ext4 con **xattrs
  `security.selinux` por inodo** desde TRCX/1 (no contexto de montaje): todo el
  árbol propiedad de uid 10001, nodos `/dev` estáticos con tipos AOSP, raíz
  `/system` mapeada a `/system/...` para conservar `system_linker_exec`/
  `system_lib_file`, app-data Termux con MCS `c1,c256,c512,c768`, y fallbacks
  explícitos para rutas legacy. El proceso de construcción reporta inodos,
  etiquetas y fallbacks (6643 inodos, 549 MB sparse local, ~3.8 s).
- Verificación real: contexto exacto `/proc/self/attr/current`, `ls /` denegado
  por tipo `rootfs` pese a ser owner uid 10001 (prueba de que no hay un mount
  context uniforme), `/dev/null` y `/dev/urandom` usables, hardlink EACCES y
  ejecución Bionic; labels de archivos nuevos en `home`/`tmp` mediante
  transiciones ext4. Registrado como `VERIFIED_KERNEL` en microVM y contrastado
  con el evaluador libsepol y TRDC.

### Prioridad 6 — soporte AArch64 de la microVM

- `build-microvm.sh --arch aarch64` (kernel arm64 defconfig + SELinux/EXT4/
  VIRTIO_BLK/VIRTIO_MMIO/SERIAL_AMBA_PL011, init estático nativo/cross),
  `run-microvm.py --arch auto|aarch64` (`qemu-system-aarch64 -M virt`,
  `console=ttyAMA0`, `virtio-blk-device`, detección de imagen `Image` por
  manifest), perfiles `android13-app-target28-aarch64` y job CI
  `build-and-smoke-aarch64` en `ubuntu-24.04-arm` (build, smoke, exec 16 tests,
  corpus; TCG funcional etiquetado `HOST_LIMITATION`). Estado del run en la
  tabla CI.

### Prioridad 7 — optimización de arranque / snapshots

- Auditado y documentado en `KERNEL_ACCELERATION.md` y `BENCHMARKS.md`:
  arranque directo de kernel, sin firmware/red, imagen raíz ext4 reutilizable
  (cacheada) y prep host ~38 ms; KVM local v2 `boot_ms≈1.09 s` (vs ~2.0 s del
  diseño 9p/userns) y TCG CI funcional. Snapshots RAM de QEMU
  (`savevm`/migration) evaluados y no adoptados por defecto: estado ligado a
  drives/config de máquina, control/data/request efímeros por invocación,
  stream de 256 MiB mayor que el boot KVM que reemplazaría, y un pool residente
  violaría el carácter efímero obligatorio. Se conserva ejecución efímera por
  defecto y reutilización de imágenes/kernel; no se afirma snapshot RAM.

### Prioridad 8 — streaming, PTY, señales, cancelación y limpieza

- Evaluado y cubierto por pruebas: stdio es por archivos ext4 por invocación
  (stdin es regular file, no TTY; stdout/stderr no se entregan en streaming y
  se leen tras terminar); el death por señal del invitado se propaga como
  `signal=15` y rc `143` (SIGSYS probado también); timeout devuelve 124,
  termina QEMU, elimina imágenes control/data temporales y no deja procesos;
  sin PTY interactivo todavía (documentado como limitación). `prep_ms` y
  `boot_ms` se registran en el JSON del runner para medición separada.
- Preparación de dispositivo físico: `tests/android_compat/run_physical_device.py`
  detecta `adb devices`; sin dispositivo autorizado (estado actual) escribe
  `classification:"NOT_TESTED"` sin tocar nada; con serie autorizada empuja el
  probe raw-syscall al home de Termux vía `run-as` y compara la referencia
  referencia física documentada. **Device actual: VERIFIED_DEVICE vía TX (ver sección siguiente).**

### Dispositivo físico real vía TX (2026-12-17)

- **Entorno**: dispositivo Android 13/API 33 `arm64-v8a`, kernel Linux
  4.19.113 de fabricante, SELinux dominio `untrusted_app_27` con categorías
  MCS de la app, `Seccomp: 2`, targetSdk 28, Termux `0.119.0-beta.3` (release
  GITHUB no debuggable), termux-nix bootstrap `m11 revision 2` con Nix 2.36.0,
  `libandroid-selinux.so` presente. Todo se ejecutó con `tx exec` dentro del
  proceso real de Termux (no `adb shell`, sin root; no se desactivó SELinux ni
  seccomp). No se publican serial/modelo/fingerprint; evidencia cruda local
  fuera del repo.
- **Corrección de transporte**: el APK release no es debuggable, por lo que
  `adb shell run-as com.termux` no sirve. `run_physical_device.py` ahora usa
  TX por defecto (upload gzip+base64 del probe a `$PREFIX/tmp/trvm-device-*`,
  ejecución aislada por caso, cleanup de solo lo creado) y conserva `run-as`
  solo como fallback. `corpus.py --device-tx` ejecuta el corpus por TX.
- **Probe raw-syscall**: `run_physical_device.py` **VERIFIED_DEVICE 24/24**
  (12 letales + `m11_rev1` -> SIGSYS 31; `m11_rev2` ok fallback portable;
  `hardlink` EACCES 13; `symlink` ok). TRCX vs dispositivo **3/3
  VERIFIED_DEVICE**: `seapp` reproduce exactamente `/proc/self/attr/current`,
  `file` reproduce exactamente los labels de `getfilecon` (`linker64` ->
  `system_linker_exec`, app-data -> `app_data_file` con MCS de la app).
- **MicroVM vs dispositivo**: microVM local KVM (Linux 6.6) coincide en los
  24 casos salvo valores dependientes del kernel: `close_range` ok en 6.6 vs
  ENOSYS 38 en 4.19; `membarrier` máscara 1023 vs 127; `renameat2` EROFS 30
  en ambos (root read-only) vs ENOENT 2 en host; `pidfd_open` ok rc=3 en
  dispositivo **y** microVM/host (el kernel 4.19.113 de fabricante backporteó
  el syscall 434), mientras el perfil `-kernel419` devuelve ENOSYS 38 en
  ambos huecos genéricos. `close_range` del perfil `-kernel419` coincide con
  el dispositivo. Se corrigió el JSON de referencia (`pidfd_open` medido ok,
  no ENOSYS) sin generalizar el backport del fabricante.
- **Corpus consumidor** (`corpus.py --device-tx`, `failed=false`):
  physical-termux 12 PASS / 1 VERIFIED_DEVICE (hardlink) / 3 NOT_APPLICABLE
  (APT/dpkg ausentes porque el prefijo usa el frontend `pkg` de termux-nix) /
  1 NOT_TESTED (seccomp cubierto por probe). ns-fast 10 PASS/1 UNSUPPORTED/
  6 NOT_TESTED; ns-fast-selinux-sim 10 PASS/1 VERIFIED_SIMULATION/6 NOT_TESTED;
  proot-android 10 PASS/1 UNSUPPORTED/6 NOT_TESTED; microvm 10 PASS/1
  VERIFIED_KERNEL/6 NOT_TESTED. `nix_*` PASA en dispositivo real; en rootfs
  APT locales no hay Nix (cubierto por workflow Nix m13).
- **SELinux/libselinux físico**: `is_selinux_enabled=1`,
  `is_selinux_mls_enabled=0`, `security_getenforce=-1` (selinuxfs ilegible
  para la app), `getcon`/`getpidcon`/`getfilecon` exactos; `setfilecon` -1
  incluso mismo label; `chcon -t app_data_file` rc=0 no-op, `chcon -t
  system_file` denegado; `setfattr security.selinux` denegado; `selabel_open`/
  `matchpathcon_init` fallan porque `/system/etc/selinux/*` es ilegible
  (TRCX resuelve offline los mismos labels). Corregido el shim fast:
  `is_selinux_mls_enabled()`=0 y `security_getenforce()`=-1 por defecto
  (override `TERMUX_SELINUX_ENFORCE=1`); probe de shim actualizado
  (`enabled=1`, `mls=0`, `enforce=-1`). `test_android_compat.sh` **36/36**.
  Evaluador libsepol: targetSdk28 allow read/execute + deny link; targetSdk30
  deny execute_no_trans (W^X), todo `POLICY_EVALUATED`.
- **Termux Nix físico (no destructivo)**: bootstrap `m11 revision 2` vs `m13`
  en CI `49982427544`; Nix 2.36.0, manager `nix`, store DB/perfil, `nix.conf`
  con `require-sigs=true` y substituter HTTPS (layout m11 `$PREFIX/etc/nix`,
  m13 `$PREFIX/nix/etc/nix`), sin APT; `nix eval --json '1+1'`=2; `pkg list`
  (132), `pkg info/files/run hello` -> `Hello, world!`, `pkg search hello`,
  `pkg clean --dry-run` (0 paths) PASS. No se ejecutó update/install/remove/
  rollback para preservar perfil personal; sin flake `termux` en m11
  (diferencia de versión, no del runtime). Detalle en `NIX_ENVIRONMENT.md`.
- **Bug real corregido**: el caso de corpus `nix_eval` usaba
  `nix eval --raw --expr '1+1'`, inválido en Nix real (`cannot coerce an
  integer to a string`); corregido a `--json` y cubierto con regresión
  offline en `test_android_compat.sh` junto con clasificación
  `NOT_APPLICABLE`/`VERIFIED_DEVICE`.

### Estado CI y pendientes de esta fase

- MicroVM `49989108226` **PASS** x86_64 + aarch64: smoke con `enforce_boot=1`
  (TCG: x86_64 `boot_ms=2619.7`, `prep_ms=67.7`; aarch64 `boot_ms=5314.4`,
  `prep_ms=48.1`), **16/16** tests exec en ambas arquitecturas (incluyendo
  seccomp letal/allowlist/kernel419/off, M11 rev1/rev2, señales, stdio file
  based y cleanup), corpus `microvm` PASS 10 / `VERIFIED_KERNEL` 1 /
  `NOT_TESTED` 3 en ambas (`failed=false`); fast envs en runners sin userns
  reportan `HOST_LIMITATION` 14/14. Validación local adicional aarch64 con el
  `Image`/`initrd.gz` descargados y probe clang: `RESULT name=close_range rc=0
  errno=0`, contexto `untrusted_app_27`, `enforce_boot=1`, perfil aarch64.
- CI posterior a la validación física: compat `50003506358` **PASS 6/6** y
  microVM `50003506414` **PASS x86_64 + aarch64** (16/16 exec tests en ambas,
  corpus con `nix_*` = `NOT_TESTED` en rootfs APT sin Nix); sin regresiones
  por los cambios de shim/corpus/runner físico.
- Compat engine `49989108068` **PASS 6/6** (commit `e6f86c500e`): 48/48
  `test_selinux_context.sh`, 155 decisiones TRDC/libsepol, shim simulado
  ampliado, packs AOSP 13/14, matriz de arquitecturas `49982427554` 4/4.
- Nix `49982427544` **PASS**: ver resumen en Prioridad 3 y
  `NIX_ENVIRONMENT.md`.
- Dispositivo físico: `adb devices` sin dispositivos conectados;
  `run_physical_device.py` reporta `NOT_TESTED` (sin tocar el dispositivo).
  Se deja listo para ejecución cuando haya acceso autorizado.
- Nix funcional CI `49982427544` **PASS** (commit `2bab487df2`): descarga
  firmada m13 SHA fijado, build PRoot/runtime, rootfs, tests unitarios del
  repo termux-nix **46/46 OK**, prepare del entorno y suite funcional real
  **30 PASS / 0 FAIL** en 804.6 s (`nix eval`, prefetch local, flake `termux`,
  `pkg update/install/run/info/files/upgrade/remove/clean --dry-run`,
  generaciones verificadas). El primer intento `49979959148` fue cancelado
  tras 18 min por incluir reinstall+rollback pesados (cada activación de
  perfil recorre ~4k enlaces); la suite acotada install+remove cubre el ciclo
  de vida real sin exceder el timeout.

### Release estable v0.2.0 (2026-12-17)

- Integración en `main`: fast-forward limpio `d81abeff17..ceca145708`
  (87 archivos, +20.570/-216).
- Release: [`proot-5.1.107.99-127`](https://github.com/Leonisaurov/proot-termux/releases/tag/proot-5.1.107.99-127)
  (`Latest`, publicada 2026-12-17T11:22:57Z) con:
  - `proot-5.1.107.99-127-aarch64.pkg.tar.xz` (152 KB, xz verificado,
    `.PKGINFO`: `pname=proot`, `pkgver=5.1.107.99-127`, `arch=aarch64`);
  - `termux-runtime-0.2.0.tar.gz` (1000 KB, `git archive` desde `main`);
  - `SHA256SUMS` (verificado con `sha256sum -c`, ambos OK).
- Verificación del artefacto runtime descargado de la release: extraído,
  `bash build.sh` OK, `./termux doctor --json` reporta `version=0.2.0`,
  backend `ns`; `./termux run -- true` rc=0; `./termux microvm test` con
  imagen local `ok=true enforce_boot=1`.
- `main` workflows post-integración: compat `50038500329` PASS 6/6,
  microVM `50038500135` PASS (x86_64/aarch64/Nix), Nix `50038500284` PASS
  (M13 `PASS=42`), matriz `50038500127` PASS 4/4 (armv7 relanzado por fallo
  transitorio de QEMU preflight).

## Bugs corregidos

- Header `.bpf` 28 vs 32 bytes; generador sin `?format=TEXT`; marcador de
  cherry-pick en `build.sh`; manifest SELinux con ruta fuera del pack;
  `termux policy eval` sin subcomando; remount RO en userns sin flags;
  HTTP 429 en fuentes seccomp (reintentos + espejos); `host-seccomp` ausente
  en job AOSP (build.sh + skip honesto); perfil seccomp forzaba ENOSYS a
  syscalls allowlisted (corregido a permitir kernel; variante `-kernel419`).
- TRDC `split_context`/máscara de modo (`flags & 7` colisionaba con bit de
  modo), `prefix_len` de regex traducida (`\d`), filtro de tipos inválidos
  (`<<none>>`), selectores Android 14 en seapp, `aosp14` parseo; corregidos y
  cubiertos por tests.
- MicroVM exec: mountpoints ausentes en rootfs recién provisionado
  (`mount_tmp errno=2`) -> `run-microvm.py` crea directorios vacíos
  idempotentes; workflow con paso duplicado (YAML inválido) corregido;
  `setgroups EACCES` por `/proc` inservible tras `setresuid` -> `unshare`
  movido antes del chroot (`create_user_ns` rechaza chroot) y
  `PR_SET_DUMPABLE` restaurado; `fstatfs`/Bionic fallaba en 9p por superbloque
  sin `fscontext=rootfs` y categorías MLS perdidas sin comillas en
  `context=`; `bash` no se encontraba porque glibc `execvpe` ignoraba el
  `PATH` del request -> resolución explícita por `execve`; fallo intermitente
  `child_exit=5 errno=13` en CI: los pipes creados por init quedan etiquetados
  `u:r:init:s0` (`fs_use_task pipefs`) y `untrusted_app_27` no tiene
  `fifo_file read`, así que el `read` del hijo debe evaluarse en permisivo; el
  padre ahora espera a `/proc/<pid>/syscall` con `SYS_read`/fd 11 (argumento
  hex) antes de activar enforcing. Probado también con retraso adversarial de
  50 ms en el hijo.
- Shim: `security_check_context` rechazaba niveles con `:` (`s0:c...`);
  corregido. `--selinux simulated` fast pasó de 4 binds+mktemp a 2 binds y
  estado en `$PREFIX/tmp` (overhead 14.6% -> 8.8%).

## Próximos pasos concretos

1. ~~Transporte de comandos/rootfs Termux en microVM y `--fidelity microvm`~~
   (hecho: 9p + archivos de control + probe SELinux real; ver PROGRESS/results).
2. Snapshots/restauración rápida y sesión persistente opcional de la
   microVM; streaming interactivo real de stdio (pty/virtio-serial).
3. Aplicar el perfil seccomp AOSP dentro de la microVM (hoy sólo SELinux real
   del kernel) y labels por archivo (en lugar de mount context) si se añade
   transporte con xattrs/overlay.
4. Extender TRDC a más clases/dominios/versiones AOSP (15+) y añadir caché
   acotada por invocación si un consumidor consulta labels en bucle.
5. ~~Validar corpus Termux/Nix en dispositivo físico autorizado~~ (hecho
   vía TX: probe 24/24, corpus y TRCX VERIFIED_DEVICE; Nix físico m11
   no destructivo). Pendiente: dispositivo con m13/flake o entorno aislado
   autorizado para el ciclo install/remove/rollback completo, y Nix en
   rootfs/CI ya cubierto por `49982427544`.
6. Medir microVM exec y snapshots en KVM local/CI y publicar CSV separado
   KVM vs TCG (`HOST_LIMITATION`).
