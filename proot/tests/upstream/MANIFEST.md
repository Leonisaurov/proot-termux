# Regresiones upstream vendorizadas

Esta carpeta contiene las pruebas y auxiliares de `termux/proot` afectados por
el rango auditado en [`../../docs/UPSTREAM.md`](../../docs/UPSTREAM.md). Los
helpers se conservan como fuente de upstream; el runner local vive en
`tests/proot/upstream/test_upstream_suite.sh`.

## Contenido

- 19 scripts `test-*.sh` de regresión.
- 10 programas C auxiliares, incluido `puts_proc_self_exe.c`.
- No es la batería completa de upstream. Se incluyen los tests vinculados a
  commits del rango portado.

## Ejecución en Linux nativo

```bash
TMPDIR=/tmp bash proot/tests/proot/upstream/test_upstream_suite.sh
```

El runner construye los helpers estáticos que requieren los casos de rootfs en
un rootfs mínimo temporal. No escribe en `/bin` del host y no necesita una
imagen Alpine. `ROOTFS=/ruta/a/rootfs` permite proporcionar otro rootfs; sus
helpers esperados deben estar bajo `bin/`.

Resultado Linux x86_64 (2026-11-30): **19 PASS, 0 SKIP, 0 FAIL**. Cada prueba se ejecuta con timeout configurable por
`UPSTREAM_TEST_TIMEOUT_SECONDS` (90 segundos por defecto). El resultado final
se separa en PASS, SKIP (código 125 porque el kernel/arquitectura no soporta el
caso) y FAIL.
