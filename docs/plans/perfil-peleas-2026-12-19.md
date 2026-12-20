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

## `0x1717c0`: el medidor de exposición (20-12)

Suma por CPU el brillo por losetas que escribe cs `0xa8b68717` (función `0x171610`; dos búferes de 8 KB que se
alternan: `0x24bfde000` y `0x24bfe0000`). `SHADPS4_EXPOSURE_STALE_READ` ya permitía no esperar, pero casi no se
aplicaba. `SHADPS4_EXPOSURE_EXACT_WINDOW=1` copia solo el rango del medidor y crea la copia en el fallo si no había.

Resultado (8 minutos; tramos de menos de 50 FPS):

| ms por fotograma | Antes | Con la opción |
|---|---|---|
| `0x1717c0` | 6,1 | 0,9 |
| Lectura de partículas | 3,1 | 6,3 |
| Etiqueta de cálculo | 3,0 | 4,7 |
| Total | 23,9 | 23,0 |

FPS por cálculos por fotograma, sin escenas quietas, con la partida completa sin cola (32 minutos) como referencia:

| Cálculos | 19-12, con cola | Sin cola | Sin cola + exposición |
|---|---|---|---|
| 450-550 | 53,6 (n=72) | 57,3 (54) | 57,4 (28) |
| 550-700 | 49,6 (74) | 55,2 (81) | 54,4 (31) |
| 700-850 | 44,6 (46) | 51,1 (71) | 50,6 (19) |
| 850-1000 | 41,9 (22) | 50,4 (33) | 50,3 (4) |
| más de 1000 | 38,4 (21) | 40,4 (21) | - |

- La espera de la exposición desaparece pero se traslada a la siguiente lectura: los FPS no cambian. Se queda
  apagada por defecto.
- Quitar la cola sí mejora, también por encima de 850 (la muestra corta de antes no lo dejaba ver).
- El límite es cuándo termina la GPU la cadena de partículas, no quién la lee primero. Siguiente paso: medir qué
  ejecuta la GPU antes de esa cadena y los huecos entre envíos.

### 20-12, 11:40: caída a 17-30 FPS con la memoria de vídeo casi llena

Misma partida del arreglo de la exposición, tras unos 90 min. Muestreo de 40 s en la pelea: fotograma de 44,4 ms,
28,1 ms esperando datos de GPU sin terminar; GPU al 96-100 % con solo 22-46 W.
Al empezar la pelea el uso pasó de 6135 a 6647 MB (límite del driver 6935) y no bajó hasta el final de la pelea,
aunque la limpieza de emergencia de texturas estuvo activa. FPS de esta sesión (sin filtrar escenas quietas):

| Cálculos por fotograma | Margen >= 384 MB | Margen < 384 MB |
|---|---|---|
| 700-850 | 56,9 (77) | 29,9 (8) |
| 850-1000 | 52,8 (21) | 25,4 (24) |
| > 1000 | 50,1 (43) | 30,5 (29) |

Después de la pelea: juego 6390 MB + 794 compartidos; dwm 1258, NVIDIA Overlay 696, ProtonVPN 190. La suma
por procesos (unos 8,5 GB) supera los 8151 MB de la tarjeta (puede contar superficies compartidas dos veces).
Es correlación, no prueba: en la sesión anterior hubo 3 líneas con 6822 MB a 54,5 FPS.
Por probar: cerrar el overlay y la VPN; `SHADPS4_VMA_BLOCK_MB=64` (bloques menores que los 256 MB por defecto).
Sin separar: cuánto es paso de VRAM a RAM y cuánto texturas liberadas que se vuelven a subir.
