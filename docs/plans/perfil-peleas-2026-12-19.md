# Dónde se va el tiempo en las peleas (2026-12-19)

Medido con `tools/issn_sampler` durante 15 minutos de partida (RTX 5050 Laptop, Ryzen 7 250, DLSS Calidad
720p → 1080p, distancia de dibujado 0.60, Mailbox). Reparto por muestreo: los ms son aproximados.
"Lento" es por debajo de 50 FPS (media 45); "fluido", 57 FPS o más (media 58). No se apuntó qué parte era pelea.

| Hilo principal del juego, ms por fotograma | Fluido | Lento |
|---|---|---|
| Esperar datos: la GPU aún no ha terminado | 3,9 | 6,4 |
| Esperar datos: el hilo de comandos (`GpuCommandProcessor`) está ocupado | 2,6 | 5,3 |
| Código del juego | 4,3 | 4,7 |
| Esperar la etiqueta de la cola de cálculo (`0x1695e0`) | 4,2 | 3,1 |
| Resto | 2,2 | 2,5 |
| **Total** | **17,2** | **22,0** |

- La espera de datos sube 5,2 ms y el fotograma entero 4,8: explica toda la caída.
- El código del juego casi no cambia.
- Ejemplo de 5 s a 43,8 FPS: 1889 lecturas de la GPU (667,6 MB) y 145.602 fallos de escritura.

## Quién pide los datos (corregido)

La primera versión de este documento señalaba a `0x5d3c7e` y `0x17164c`: era un error, eran restos viejos de
la pila. El medidor lee ahora el registro de la excepción (instrucción y dirección exactas). Muestra de 40 s
a 40 FPS, en % del tiempo del hilo principal:

| Instrucción | Qué hace | % |
|---|---|---|
| `0x3f3eff` (`mov eax,[rax+4]`, función `0x3f3ed0`) | lee el contador del primer efecto de partículas, siempre en el desplazamiento `0xd01e04` de la mitad de la zona de partículas del fotograma anterior | 39 |
| `memcpy` | escribe al principio de `0x26a848000` / `0x269e48000` (se alternan por fotograma) | 23 |
| `0x3ff6d0` | otra lectura de partículas (colisiones) | 4 |

- En la lectura, dos tercios de la espera son la GPU y un tercio es el hilo de comandos.
- En la copia, unos dos tercios son el hilo de comandos. Falta saber qué trabajo de la GPU escribe esa página.
- `SHADPS4_ARENA_READ_PREFETCH` (activo) adelanta esa lectura, pero se salta la página si el lote que la
  produce no se ha enviado aún. `SHADPS4_ARENA_PREFETCH_RETRY` + `SHADPS4_ARENA_RETRY_QUEUE` lo reintentan
  en cuanto se envía; estaban sin activar.
- Leer el contador atrasado **no** sirve aquí: es el número de partículas vivas que usa el fotograma
  siguiente, y uno viejo dejaría partículas fantasma o las haría desaparecer.

## Prueba del reintento (12 minutos): no llegó a ejecutarse

- Las lecturas anticipadas (`PrefetchArenaReads` y `PrefetchHotPages`) exigen que no haya cola de cálculo
  aparte (`!scheduler.HasLane()`). `SHADPS4_ASC_LANE=1` está puesta como variable de usuario de Windows desde
  el 1-12 (prueba "D2"), así que ambas están apagadas aunque el perfil las active.
- Comprobado en la memoria del juego: `g_lane_on=1`, `usable=0` en las dos, todos los contadores de trabajo a 0.
- Los datos de esta partida (media 54,0 FPS; tramos lentos a 41) no miden el reintento.
- Otras variables de usuario que cambian el perfil: `SHADPS4_ASC_TEXEL=1`, `SHADPS4_ASC_LABEL_WAIT=1`,
  `SHADPS4_PARTICLE_LIGHT_ONE_SUBMIT=1` y `SHADPS4_FLUSH_EVERY_OPS=32` (el perfil pone 256).
- Siguiente prueba: la misma instalación con `SHADPS4_ASC_LANE` y `SHADPS4_ASC_TEXEL` quitadas.
