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

## Sin la cola aparte (20-12, 8 minutos): lecturas anticipadas activas

Quitadas `SHADPS4_ASC_LANE` y `SHADPS4_ASC_TEXEL` de las variables de usuario. Comprobado en memoria: `g_lane_on=0`,
`usable=1` en las dos lecturas anticipadas. FPS por cálculos (dispatches) por fotograma, sin las escenas quietas;
"con cola" es la partida del 19-12. Son peleas distintas:

| Cálculos | Con cola | Sin cola |
|---|---|---|
| 300-450 | 55,6 (n=79) | 58,3 (n=21) |
| 450-550 | 53,6 (72) | 54,7 (13) |
| 550-700 | 49,6 (74) | 51,0 (20) |
| 700-850 | 44,6 (46) | 51,6 (22) |
| 850-1000 | 41,9 (22) | 42,8 (9) |
| más de 1000 | 38,4 (21) | 36,6 (6) |

- Mejora clara solo en 700-850; en las más pesadas (más de 850) no se ve ganancia.
- Tramos de menos de 50 FPS (23,9 ms): esperar datos 12,7 ms (GPU sin terminar 10,7; hilo de comandos 2,0, antes 5,0).
  Se quita la parte del hilo de comandos; la de la GPU no baja.
- Partículas: 3,1 ms. La mayor espera es ahora `0x1717c0`, que lee `0x24bfde000` / `0x24bfe0000`: 6,1 ms. Productor
  visto para la segunda página: cs `0xa8b68717`.
- Falta que el usuario confirme que las partículas se ven bien antes de pasar el reintento al perfil del repositorio.
