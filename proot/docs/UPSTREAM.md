# Estado del port de upstream

Este documento registra el port de `termux/proot` al árbol local `proot/src/`.
Las fuentes de referencia viven en `src/` del repositorio upstream.

## Pines auditados

```text
SYNC_FROM=968ae1be84c69a607dbcd43ee514ab04753d60c5
SYNC_FORK_BASE=8bd8ca99548f4e2cc9b2a6ee8cd0ce20e17f90d5
UPSTREAM_TIP=c0b2d098469a64a88c0a7e240b1a1dc252988cdb
```

`SYNC_FROM` identifica la última base formal registrada (`v5.1.107.99`). El
rango hasta `UPSTREAM_TIP` contiene 76 commits. El port manual actual incorpora
las correcciones de runtime compatibles de ese rango, incluidas las que
requieren adaptar el ciclo de vida local, el aislamiento y las extensiones del
fork. Los cambios de pruebas, CI o documentación que dependen del repositorio
completo no se copian automáticamente.

La auditoría del rango se conserva como historial. Al cerrar el port se
registrará `SYNC_FROM` en la punta validada de upstream y `SYNC_FORK_BASE` en el
commit que contiene la integración, y se volverá a comprobar `--verify`.

## Resultado de auditoría (2026-11-30)

- Build nativo: binario ELF Linux x86_64 con GCC, `-O3 -flto`.
- Rango auditado: 76 commits desde `SYNC_FROM` hasta `UPSTREAM_TIP`.
- `sync_upstream.sh --verify`: `OWN_LINES_MISSING=0`, `OWN_LOST_FILES=0`,
  `GATE=ok`.
- Cobertura textual: 6127 de 6734 líneas añadidas aparecen literalmente en el
  árbol actual (**90% según el entero truncado por `--coverage`**; 90,99% sin
  truncar). Es una heurística, no una medida de cobertura de
  comportamiento: los bloques reescritos, renombrados, divididos entre módulos
  o sustituidos por una solución más estricta se cuentan como ausentes aunque
  su intención esté implementada.
- Suite upstream adaptada para Linux nativo: última ejecución del 2026-11-30,
  **19 PASS, 0 SKIP, 0 FAIL**. Los helpers se compilan como binarios estáticos
  en un rootfs temporal; no se modifica el rootfs del host.
- Regresiones locales ejecutadas en x86_64: binding MRU, exec desde hilo,
  `fake_id0` con `statx/statfs` bajo seccomp, Netlink sintético, sockets UNIX de
  ruta larga, PRoot anidado hasta profundidad 3, symlinks, `unshare` de
  namespace de montaje y casos de `link2symlink`.

## Funciones integradas

- Syscalls de montaje por descriptor: sus rutas se traducen y se ocultan al
  guest con los errores de compatibilidad esperados.
- `unshare(CLONE_NEWNS)`: bindings y espacios de nombres se mantienen
  coherentes después del cambio de namespace.
- Ciclo de vida de procesos e hilos: seguimiento de `fork`, `clone`, `vfork`,
  `execve`, salida de hijos y procesos PRoot anidados.
- Netlink: registro por socket y descriptor, herencia por `fork`, limpieza al
  cerrar y al hacer `exec`, y respuestas sintéticas que solo revelan loopback.
  Las rutas, interfaces y direcciones del host no se enumeran.
- Sockets UNIX con rutas largas: el nombre temporal se crea y renombra sin
  truncar la ruta guest, y la ruta de origen se traduce correctamente.
- `link2symlink`: cadenas largas, nombres de descriptores, conteos de enlaces,
  enlaces rotos y directorio de almacenamiento alternativo.
- `fake_id0`: manejo de `statx`/`statfs` y recuperación de sus argumentos si
  seccomp los convierte en traps.
- Rendimiento: lecturas agrupadas de auxv y ELF, filtros seccomp equilibrados,
  fast paths de `close` y pipes, reutilización de resultados de metadatos y una
  MRU pequeña para bindings. Ver [benchmarks](performance/benchmarks.md).

Se eliminaron el handler sustituido `extension/fake_id0/chroot.c`, sus
referencias de build, la emulación Netlink global anterior y varias funciones
duplicadas que quedaron al integrar upstream. El Netlink actual usa el módulo
`syscall/netlink_fds` de ciclo de vida por descriptor, adaptado para responder
solo con datos sintéticos seguros.

## Validación y límites del entorno

El build nativo limpio se ejecutó en Linux x86_64 como paquete
`5.1.107.99-117`, y la suite completa terminó sin fallos usando una rootfs
Alpine 3.24.4 x86_64 descargada y verificada. Incluyó **19/19 pruebas
upstream**, las regresiones de hardening/syscalls y **39 pruebas Python** (8
integraciones opcionales omitidas por dependencias/entorno). La batería
pareada de rendimiento cubre ocho cargas y no muestra regresión de CPU; los
resultados están en [benchmarks.md](performance/benchmarks.md).

También se verificó un smoke test de Alpine 3.24.4 aarch64 ejecutando QEMU
user-mode dentro de PRoot x86_64. Los bootstrap Termux 2026-11-29 para x86_64 y
aarch64 se descargaron y validaron por checksum, pero no se pudieron ejecutar:
requieren `/system/bin/linker64` y la libc bionic de Android, que no forman
parte del host Linux. Por eso el paquete Android/Termux y la batería completa
de aarch64 quedan condicionados a CI o a un dispositivo Android/Termux; no se
declaran validados aquí.

## Sincronización futura

```bash
git fetch upstream --prune
bash proot/scripts/sync_upstream.sh --status
bash proot/scripts/sync_upstream.sh --check <sha|a..b>
bash proot/scripts/sync_upstream.sh --apply <sha|a..b>
bash proot/scripts/sync_upstream.sh --coverage <sha|a..b>
bash proot/scripts/sync_upstream.sh --verify
```

El script no hace `fetch`, commit ni push. `--apply` solo escribe bajo
`proot/src/`. `--verify` asegura que el trabajo propio identificado desde
`SYNC_FORK_BASE` no se perdió, pero no demuestra que cada cambio upstream esté
portado. `--coverage` compara texto y puede marcar líneas adaptadas como
ausentes. El filtro de reemplazos semánticos está limitado a casos conocidos y
solo se activa si detecta su implementación equivalente en el código.
