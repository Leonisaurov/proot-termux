- [x] Auditar y documentar ownership proot/consumer/harness
- [x] Quitar rutas Termux compiladas del núcleo y usar `TMPDIR` como fallback
- [x] Quitar excepciones de política PRCT específicas del consumidor
- [x] Ajustar `control-api`: preset Termux opt-in y configuración genérica sin
      bindings implícitos; documentar el rol del harness
- [x] Ejecutar sintaxis, build x86_64, preflight genérico y validaciones
      proporcionales. El preflight Android/Termux requiere ese entorno.
- [x] Portar y revisar los cambios de runtime de 76 commits upstream, hasta
      `c0b2d098469a64a88c0a7e240b1a1dc252988cdb`; validar el manifiesto y
      conservar las adaptaciones de seguridad del fork.
- [x] Compilar y ejecutar PRoot de forma nativa en Linux x86_64; corregir el
      seguimiento de hijos bajo seccomp, `readlink` de `/proc/self/exe` y las
      rutas `link2symlink`/`readlink` afectadas por el port.
- [x] Completar las regresiones locales y upstream: 19/19 upstream en Linux
      x86_64, sin skips ni fallos.
- [x] Auditar rendimiento con 12 pares en ocho cargas; corregir la métrica de
      CPU del comparador y documentar CPU y reloj de pared.
- [x] Cerrar D6 con MRU medida; descartar el prototipo D7 por coste y riesgo de
      coherencia; retirar `mktemp()` de las rutas temporales de sockets.
- [x] Alinear la documentación de port, rendimiento y hardening con los
      resultados actuales, quitar estados obsoletos y corregir las instrucciones
      de build Linux.
- [x] Validar la suite completa sobre rootfs Alpine x86_64 y ejecutar el smoke
      test Alpine aarch64 bajo QEMU user-mode.
- [x] Descargar y verificar los bootstrap Termux x86_64/aarch64; documentar el
      límite del linker bionic ausente en el host Linux.

El trabajo del repositorio queda completo para Linux x86_64, incluido el port,
la auditoría de rendimiento y las regresiones. El paquete y runtime Android/
Termux requieren un dispositivo o CI Android; la rootfs Alpine aarch64 tuvo un
smoke test, pero no una corrida completa ni un build cruzado de PRoot.
