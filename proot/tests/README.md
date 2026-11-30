# Tests

Las pruebas están separadas por la capa que ejercitan:

| Área | Directorio | Qué valida |
|---|---|---|
| build | [`build/`](build/) | generación de dependencias y árbol de build local |
| PRoot | [`proot/`](proot/) | syscalls, aislamiento, red y hardening |
| `termux-isolated` | [`termux-isolated/`](termux-isolated/) | cwd, shell, storage, PTY, proc y políticas |
| control-api | [`control-api/`](control-api/) | protocolo PRCT, launcher y harness |
| harness | [`harness/`](harness/) | integración PTY/PRCT y `proot-exec` |
| rootfs | [`rootfs/`](rootfs/) | wrappers y fixtures Alpine |

Desde la raíz del repositorio, primero revisa y después ejecuta el script:

```bash
bash -n proot/tests/termux-isolated/cwd/test_termux_isolated_cwd.sh
git diff --check
```

En Linux x86_64, compila el PRoot nativo con
`bash proot/scripts/build-native.sh --skip-package -c` y ejecuta
`bash proot/tests/run.sh all`. El runner prepara un prefijo temporal con el
binario recién compilado y herramientas del host. En Termux, la misma batería
usa el prefijo activo; `termux-isolated` y las pruebas que requieren Android
se omiten en Linux. Las pruebas que necesitan Alpine hacen SKIP cuando no está
instalada la rootfs. Rust y Bun se ejecutan solo si `cargo` y `bun` están
disponibles. Los temporales deben estar bajo `$TMPDIR`.

Las pruebas no necesitan privilegios elevados. Los probes que mencionan
`/tmp` dentro del código guest usan rutas del guest o del contenedor CI; para
el host, configura `$TMPDIR` si el temporal del sistema no es adecuado.
Si tienes una rootfs Alpine descargada fuera de Termux, puedes pasar
`ALPINE_ROOTFS=/ruta/a/alpine` a `tests/run.sh`; las pruebas de hardening y
syscalls que dependen de Alpine usarán esa ruta.

La batería completa puede ser costosa. Ejecuta primero el caso mínimo sin
protocolo, después `control-fd` y finalmente el harness que atiende eventos
durante toda la vida del proceso.

La batería se puede seleccionar por capa desde la raíz del repositorio:

```bash
./proot/tests/run.sh proot
./proot/tests/run.sh termux-isolated
./proot/tests/run.sh harness
./proot/tests/run.sh control-api
./proot/tests/run.sh all
```

`run.sh` no aborta en el primer fallo: ejecuta toda la capa seleccionada y
resume los tests fallidos al final. En Linux, su `$TMPDIR` por omisión es
`/tmp`; en Termux es `$PREFIX/tmp`. Los tests que dependen del rootfs Alpine
hacen SKIP limpio (exit 0) cuando no está instalado.

Entre las regresiones relevantes de `termux-isolated` están
`shell/test_termux_isolated_shebang.sh` y
`shell/test_termux_isolated_shebang_fastpath.sh`; ambas cubren la ejecución de
shebangs, incluida la ruta rápida del launcher.

## Subdirectorios de `proot/`

| Subdirectorio | Qué cubre |
|---|---|
| `hardening/` | fases B/C del hardening, contrato de `fake_id0`, limpieza de temporales y protocolo `--supervise` |
| `syscalls/` | semántica de syscalls emuladas (`renameat2`, `uname`, `mknod`, `socket`) y gestión talloc |
| `proc/` | vista `/proc`: filtrado de `maps`, resúmenes de máquina, `mountinfo` de bindings |
| `resource/` | `--fd-limit` y `--proc-limit` (gate de fork con `EAGAIN`) |
| `compat/` | compatibilidad del kernel anfitrión: `--ashmem-memfd` y el camino `memfd_create` |
| `performance/` | benchmarks de anidación y clientes `--exec`, comparación entre builds y coste de `--net-policy` |
| `networking/` | `--proxy`, `--net-policy`, `--control-fd`, matriz de `accept` y scope de Unix sockets |
| `probes/` | programas C que compilan los tests anteriores |

`run.sh` descubre los tests con `find -name 'test_*.sh'`, así que añadir un
directorio temático nuevo basta para que entre en la batería.

Los probes de `probes/` siguen la convención de nombre del `.gitignore`: el
prefijo `p_` (`p_fs.c`, `p_sys.c`, …) está reservado a los probes del pentest
local y **no se trackea**. Un probe que forma parte de una regresión commiteada
debe llamarse sin ese prefijo (`fork_gate.c`, `memfd_probe.c`); si no, el test
que lo compila falla en un clone limpio.
