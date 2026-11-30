# Benchmarks de rendimiento

Esta página reúne los benchmarks ejecutables actualmente disponibles en el
repositorio. Las cifras son específicas del dispositivo y deben compararse
entre modos dentro de una misma corrida.

## `termux-isolated` persistente

Script: [`test_termux_isolated_benchmark.sh`](../../tests/termux-isolated/performance/test_termux_isolated_benchmark.sh)

Mide, dentro de sesiones interactivas persistentes con pseudo-terminal, el
tiempo de ejecuciones de `/bin/true`. Por defecto realiza 100 ejecuciones por
muestra; el valor se puede ampliar con `TERMUX_ISOLATED_BENCH_ITERATIONS`. La comparación entre las dos
variantes aisladas usa 10 pares: el orden se aleatoriza de forma reproducible,
se descarta un par de calentamiento y se reportan las 10 parejas restantes.
Compara una shell Termux directa con
`termux-isolated --termux-paths`, activando y desactivando explícitamente
`--proc-isolated`.

Corrida histórica del 2026-08-26, en Termux/aarch64:

| Caso | Tiempo | Relación contra shell directa |
|---|---:|---:|
| Shell Termux directa | 0.013 s | 1.000x |
| `termux-isolated --proc-isolated` | 0.047 s | 3.557x |
| `termux-isolated --no-proc-isolated` | 0.060 s | 4.478x |

Repetición:

```bash
bash ./proot/tests/termux-isolated/performance/test_termux_isolated_benchmark.sh
```

El benchmark mide el intervalo de los comandos una vez establecida la sesión;
incluye la interacción con la shell persistente, pero no el arranque inicial
de cada sesión en el intervalo medido. El `sleep(0.5)` previo solo permite que
la sesión esté lista. En este launcher `--proc-isolated` no es el valor
predeterminado, por lo que ambos flags se pasan explícitamente para que la
comparación sea válida. La corrida observó `0.040–0.052 s` con proc isolation
y `0.049–0.071 s` sin ella. En las 10 parejas, proc isolation fue más rápido
en las 10; la prueba de signos pareada unilateral produjo `p=0.000977` para
la hipótesis de que `--no-proc-isolated` es más lento. Esto demuestra el efecto
en este workload y dispositivo, pero no prueba que proc isolation acelere
aplicaciones arbitrarias.

## Ejecuciones anidadas

Script: [`test_nested_benchmark.sh`](../../tests/proot/performance/test_nested_benchmark.sh)

Mide ejecuciones frías y repetidas de proot anidado. La profundidad 1 es la
invocación directa; las profundidades 2 y 3 agregan una capa adicional por
nivel mediante [`nested_helper.sh`](../../tests/proot/performance/nested_helper.sh).
Con `NESTED_BENCH_FULL=1` se prueban cuatro comandos (`true`, `sh`, `ls` y
`readlink`) en vez de solo `true`.

```bash
NESTED_BENCH_FULL=1 bash \
  ./proot/tests/proot/performance/test_nested_benchmark.sh
```

### Resultados observados

Corrida del 2026-08-26, en Termux/aarch64. Los tiempos están en segundos:

| Profundidad | Comando | Fría | Repetida |
|---:|---|---:|---:|
| 1 | `true` | 0.212995 | 0.168535 |
| 1 | `sh` | 0.142327 | 0.151838 |
| 1 | `ls` | 0.155642 | 0.162728 |
| 1 | `readlink` | 0.164084 | 0.163154 |
| 2 | `true` | 2.122117 | 2.712218 |
| 2 | `sh` | 1.846460 | 1.925618 |
| 2 | `ls` | 2.204659 | 2.190789 |
| 2 | `readlink` | 2.065308 | 2.052998 |

En esa corrida el script se detuvo al iniciar la profundidad 3, antes de
obtener una muestra válida de esa profundidad y antes de ejecutar el caso
`--supervise/--exec`. Por ello no se presenta un resultado inventado para
esas mediciones; el script usa `set -e` y aborta ante el primer caso fallido.

Estos tiempos incluyen crear las instancias de proot, sus binds y la shell del
guest. No son una medición de throughput ni de latencia de una aplicación
persistente.

## Lecturas bajo `--proc-isolated`

Bajo `--proc-isolated`, `read(2)`/`pread64(2)` y `readv(2)`/`preadv(2)` deben
tramitarse para poder filtrar `/proc/<pid>/maps`. El coste medido en un bucle
de un solo fd (Termux/aarch64) era:

| Bucle | Antes | Después (REV 98-99) | Mejora |
|---|---:|---:|---:|
| 150k `pread` | ~27-30 s | ~11.5-12.3 s | ~2.3x |
| 100k `preadv` | ~12 s | ~8 s | ~1.5x |

La mejora proviene de clasificar cada descriptor una sola vez (tabla por fd
compartida con los fds sintetizados) y pedir la parada de salida únicamente
para fds `maps`/synth, en lugar de hacer un `readlink(2)` y dos paradas ptrace
por cada lectura. El filtrado se verifica con
[`test_proc_maps_filter.sh`](../../tests/proot/proc/test_proc_maps_filter.sh)
(read, pread, preadv, dup, reuso de fd, saturación de tabla, maps de otro
tracee, `status` sintético, PID host).

Reproducción: compilar un bucle de `pread`/`preadv` sobre un fd normal y
medirlo bajo proot con y sin `--proc-isolated`. El coste restante son las
paradas `ptrace`/`wait4` inherentes y, en la ruta por defecto sin flags, el
`lstat` por componente de `canonicalize()`. El prototipo D7 se midió y se
descartó: aumentó 2,8% la CPU de `find`; una caché entre syscalls arriesga
devolver rutas obsoletas después de mutaciones externas del filesystem.

## Política de red

La medición específica de `net_policy`, con `off`, `allow` y `deny`, está en
[`net-policy-benchmark.md`](net-policy-benchmark.md).

## Comparación pareada entre dos builds (`AUDIT_BASELINE`)

Script: [`test_audit_comparison.sh`](../../tests/proot/performance/test_audit_comparison.sh) — opt-in,
con `AUDIT_BASELINE=<ruta a un proot>` construye el par contra `$PREFIX/bin/proot`, alterna los lados
en cada par y mide **CPU-segundos** con `getrusage`, no reloj de pared.

```bash
AUDIT_BASELINE=/ruta/pre-port/proot/src/proot AUDIT_PAIRS=8 \
	AUDIT_REPORT="$TMPDIR/audit.json" PREFIX="$PREFIX" \
	bash proot/tests/proot/performance/test_audit_comparison.sh
```

### 2026-10-24 — pre-port (`1f6ef25e5c`, REV 105) frente al port a `v5.1.107.99`, 8 pares

| caso | antes (s) | después (s) | ratio |
|---|---|---|---|
| `plain` | 0.0808 | 0.0805 | 0.997 |
| `proc` | 0.0897 | 0.0863 | 0.961 |
| `prct` | 0.0902 | 0.0897 | 0.995 |
| `net_off` | 0.3050 | 0.3214 | 1.054 |
| `net_allow` | 0.3462 | 0.3504 | 1.012 |
| `net_deny` | 0.3448 | 0.3388 | 0.983 |
| `nested_2` | 1.0498 | 1.0567 | 1.007 |
| `nested_3` | 12.0962 | 11.9269 | 0.986 |

Ratios entre 0.96 y 1.05 con signos mezclados: **no hay regresión sistemática de rendimiento** tras el
port de 47 commits. El único caso por encima del 5% (`net_off`) va acompañado de `net_allow` (1.01) y
`net_deny` (0.98) sobre el mismo trabajo, así que se lee como dispersión y no como coste del port.

Advertencia metodológica, medida en la misma sesión: con el teléfono en `load average ≈ 13`, las
mediciones de **reloj de pared sin alternar lados** produjeron cifras absurdas y contradictorias
(+0,6 %, +74 %, +1098 %, −31 % según el intento). La dispersión intra-lado superaba a la diferencia
entre lados. Los números de esta tabla son comparables porque vienen del arnés pareado y porque la
unidad es CPU-segundos.

## Auditoría y mejoras de rendimiento (2026-11-29)

El rango upstream posterior a `v5.1.107.99` contiene varias mejoras de arranque y
de mediación que se portaron al fork:

- `execve/auxv.c` lee el stack inicial en bloques de hasta 1 KiB y escribe los
  vectores auxiliares con una sola llamada. Upstream reportó 30k lecturas y
  10k escrituras entre procesos para un bucle de 100 `fork+exec`; tras el
  cambio fueron 2.1k y 1.2k. La mejora del 19% reportada corresponde al
  workload x86_64 de upstream; ese workload no se reprodujo en este fork ni en
  Termux. La comparación local posterior cubre ocho cargas distintas en Linux
  x86_64.
- `execve/elf.c` lee hasta 16 encabezados ELF por `pread`, reduciendo las
  llamadas durante la inspección del ejecutable y su intérprete.
- En `-0`, el evento `HOST_PATH` reutiliza el resultado de `lstat` para
  componentes que no son symlinks; solo los symlinks necesitan además `stat`.
- La ruta de salida de `statx` reutiliza la ruta host ya traducida cuando el
  kernel completó la llamada con éxito.
- `setrlimit` y `prlimit64` solo solicitan una parada ptrace de salida cuando
  fijan un nuevo `RLIMIT_STACK`.
- `close()` sale del filtro base. Los pipes se sombrean al crearse, y auxv y
  netlink validan la identidad del fd antes de volver a usarlo. `proc_isolated`
  y el proxy conservan el filtro de `close()` mientras esas extensiones están
  activas porque actualizan sus propias tablas de descriptores.
- `fake_id0` ya no espera la parada de salida para cada consulta de UID/GID,
  y solo la solicita para `PR_SET_KEEPCAPS`, `SO_PEERCRED` y sockets audit
  netlink.
- El filtro seccomp usa un árbol equilibrado en lugar de probar syscalls en
  una lista lineal. Los alias por ABI se agrupan y combinan sus flags al
  construirlo.

### Comparación local x86_64

Se comparó `79a708e7` (HEAD inicial) con el árbol portado (REV 116) en Linux
x86_64, con GCC, `-O3 -flto` y seccomp activado. El 2026-11-30 se hicieron 12
pares alternados por carga, además de un par de calentamiento. Se reportan las
medianas de CPU (`getrusage`) y reloj de pared (`wait4`); ambos binarios
ejecutaron los mismos comandos y el mismo usuario.

| Carga | Antes CPU | Ahora CPU | Ratio CPU | Antes pared | Ahora pared | Ratio pared |
|---|---:|---:|---:|---:|---:|---:|
| `plain` (`/bin/true`) | 4,091 ms | 4,096 ms | 1,001× | 4,381 ms | 4,380 ms | 1,000× |
| `proc` (`--proc-isolated`) | 4,190 ms | 4,211 ms | 1,005× | 4,531 ms | 4,599 ms | 1,015× |
| `prct` (control fd) | 4,948 ms | 4,783 ms | 0,967× | 5,272 ms | 5,176 ms | 0,982× |
| `net_off` (50 UDP locales) | 28,917 ms | 27,140 ms | 0,939× | 32,473 ms | 29,783 ms | 0,917× |
| `net_allow` (50 UDP locales) | 33,277 ms | 32,458 ms | 0,975× | 38,423 ms | 37,142 ms | 0,967× |
| `net_deny` (50 UDP locales) | 31,742 ms | 30,946 ms | 0,975× | 36,087 ms | 34,675 ms | 0,961× |
| `nested_2` | 29,242 ms | 28,081 ms | 0,960× | 36,960 ms | 34,754 ms | 0,940× |
| `nested_3` | 452,162 ms | 434,744 ms | 0,961× | 597,537 ms | 579,647 ms | 0,970× |

No se observa una regresión sistemática: los ratios de CPU van de 0,939× a
1,005× y los de pared de 0,917× a 1,015×. `proc` fue el caso más lento (1,5%
de pared y 0,5% de CPU), dentro de la variación observada. Estas cargas cortas
no sustituyen un perfil de aplicaciones Android/Termux, que requiere ejecutar
la misma comparación en ese dispositivo y arquitectura.

### Evaluación de cachés D6/D7, x86_64

Se compararon builds nativos con y sin la caché, alternando el orden y
ejecutando `find /usr/include -maxdepth 3 -type f` en el mismo host. D6 usó 12
pares y D7 16; los valores son medianas de CPU y reloj de pared del proceso
`proot`:

| Cambio | Sin caché CPU / pared | Con caché CPU / pared | Relación CPU |
|---|---:|---:|---:|
| D6: MRU de bindings | 15,22 / 18,19 ms | 14,73 / 17,68 ms | 0,967× |
| D7: `lstat` dentro de una canonicalización | 15,42 / 18,31 ms | 15,85 / 18,95 ms | 1,028× |

D6 se mantiene: guarda rutas completas, valida también el espacio de nombres y
se invalida ante cualquier mutación de las listas de bindings. D7 se descartó:
la caché de `lstat` por llamada no mejoró `find`, y una caché entre llamadas
necesitaría invalidación fiable ante escrituras externas al proceso guest. El
reuso de `lstat` para las extensiones `fake_id0`/`link2symlink` continúa activo
y conserva todas las notificaciones `HOST_PATH`.

## Reglas de ejecución

Todos estos scripts resuelven temporales mediante `$TMPDIR`; en Termux debe
ser una ruta escribible del entorno nativo. Los benchmarks que ejecutan proot
deben lanzarse en el entorno Termux real, no dentro del sandbox del agente.
