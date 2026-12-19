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
- Quién pide los datos (dirección de retorno más cercana; puede haber restos viejos en la pila), ms por
  fotograma en lento: `0x5d3c7e` 2,1; `0x17164c` 2,0; `0x11efa3` 1,2; `0x244923` 1,0; `0x637cb7` 0,9;
  `0x63ac39` 0,7; `0x5d355e` 0,6; `0x96b3f8` 0,6.

Siguiente paso: averiguar qué datos leen `0x5d3c7e` y `0x17164c`, y si se pueden leer con un fotograma de
retraso, como ya hace `SHADPS4_PARTICLE_LATE_READ`.
