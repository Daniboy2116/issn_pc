# Mejoras de rendimiento posibles — lista completa (2026-11-30)

Lista de candidatas reunida a partir del perfil de la partida del usuario y de otros ports de PS4.
Todavía **no se ha implementado nada** de esta lista.

## De qué partimos (medido en el equipo del usuario)

Equipo: Ryzen 7 250 (8 núcleos / 16 hilos), RTX 5050 Laptop de 8 GB, TV a 1080p con DLSS Calidad y preset K.

**Ciudad tranquila:** 58–60 FPS.

**Peleas:** unos 44 FPS constantes (fotograma mediano de 22 ms; 1 % low de 19–34 FPS). La GPU va al 68 % y el `GpuCommandProcessor` al ~50 %.

El **hilo principal del juego** está al 75–90 % y es el cuello de botella. Su tiempo se va en:
- **~35–40 %:** espera activa en `0x1695e0` → `delay(us)` `0x53b2b0` (un bucle `rdtsc`), esperando la etiqueta de la cola de cálculo asíncrono.
- **~15–20 %:** lecturas síncronas de la GPU. Cada una sigue el camino fallo → `BufferCache::ReadMemory` → `MasterSemaphore::Wait`. Son unas 200 lecturas por segundo, alrededor de 55 MB/s.

Además hay **unos 24.000 fallos de escritura por segundo** en las peleas.

## Fuentes y licencias

| Proyecto | Juego | Licencia | Qué podemos usar |
|---|---|---|---|
| [kam0n4ik/inFAMOUS-Second-Son-PC-Edition](https://github.com/kam0n4ik/inFAMOUS-Second-Son-PC-Edition) | inFAMOUS Second Son (mismo ejecutable 01.07) | sin licencia | solo ideas, reimplementadas y con crédito |
| [Castlesea/infamous-second-son-pc-port](https://github.com/Castlesea/infamous-second-son-pc-port) | inFAMOUS Second Son | GPL-2.0 (en una subcarpeta) | código reutilizable, citando la fuente |
| [HayatoG/tlg_pc](https://github.com/HayatoG/tlg_pc) | The Last Guardian | GPL-2.0 (en una subcarpeta) | código reutilizable, citando la fuente |
| [AjncSystem/ShadowOfTheColossus-PC](https://github.com/AjncSystem/ShadowOfTheColossus-PC) | Shadow of the Colossus | GPL-2.0 | código reutilizable, citando la fuente |
| [FelipePrado0/SpartanPort](https://github.com/FelipePrado0/SpartanPort) | God of War III Remastered | GPL-2.0 | código reutilizable, citando la fuente |
| [Supermedo/uncharted_pc](https://github.com/Supermedo/uncharted_pc) | Uncharted Collection | GPL-2.0 | código reutilizable, citando la fuente |
| [BlackLineInteractive/Driveclub-Port](https://github.com/BlackLineInteractive/Driveclub-Port) | Driveclub | GPL-2.0 | código reutilizable, citando la fuente |
| [junminlee2004/GR2fork](https://github.com/junminlee2004/GR2fork) | Gravity Rush 2 | GPL-2.0 | código reutilizable, citando la fuente |

Las cifras que aparecen abajo son **las que publica cada proyecto en su propio equipo**. En este port no se ha medido ninguna.

---

## A. Ya está en el port: solo falta activarlo y medirlo

### A1. Un solo envío por fotograma para las luces de las partículas
- **Interruptor:** `SHADPS4_PARTICLE_LIGHT_ONE_SUBMIT=1`.
- **Qué hace:** quita la llamada de envío que se hace por cada luz en `0x3f4036`. En una pelea típica son unas 25 por fotograma, y hasta 74 en el peor caso.
- **Requisito:** necesita `PARTICLE_LATE_READ`, que ya está activo en el perfil del juego.
- **Origen:** está en `memory_patcher.cpp` pero no figura en el perfil de CUSA00223. Castlesea lo trae activado de serie, y en sus notas indica que `0x3f3e00` causaba ~58 % de las esperas de lectura en una pelea contra el D.U.P.
- **Ganancia esperada:** en peleas. **Dificultad:** ninguna. **Riesgo:** bajo.

### A2. Modo rendimiento «Equilibrado»
- **Qué hace:** reduce el detalle lejano y las partículas, y con ello también el trabajo del hilo principal.
- **Ganancia:** según el launcher, ~13 % en la ciudad. Cuesta algo de calidad.

### A3. Ajustar los umbrales de envío temprano
- **Qué hay hoy:** el perfil fija `SHADPS4_FLUSH_EVERY_DRAWS=1000` y `SHADPS4_FLUSH_EVERY_OPS=64`.
- **Qué hacen otros ports:** envían trabajo antes cuando la GPU está ociosa.
  - kam0n4ik `R11_EARLY_SUBMIT=256`: en Neon Dash, los fotogramas de más de 33 ms bajaron de 566 a 100 por minuto.
  - SotC `FLUSH_US=1000`: +10–15 %.
  - Uncharted `BB_EARLY_SUBMIT`: de 56,3 a 67,9 FPS en una RTX 4070 Laptop. En AMD, en cambio, −15 %.
- **Plan:** probar valores más bajos y medirlo en peleas.
- **Dificultad:** solo interruptores. **Riesgo:** bajo.

---

## B. Cambios pequeños (de unas horas a un día)

### B1. Opciones gráficas del propio juego mediante ganchos
Origen: kam0n4ik, sin licencia, así que hay que reimplementarlo.
- **Desenfoque de movimiento apagado** (`0x193810`, `MotionBlurPass`): en peleas, de 47,4 a 48,5 FPS; en Neon Dash, de 53,0 a 63,6.
- **Reflejos de pantalla bajos** (`0x45a690`, `SsrPass`): ~0,4 ms de GPU; +1,7 % y +6 % en Neon Dash.
- **Sombras de lluvia apagadas** (`0x43b7b0`): la ciudad mojada cuesta un 4,5–9,8 % de FPS, sobre todo por unos 1.000 draws por fotograma (~1,6 ms del procesador de comandos).
- **Partículas a media resolución** (`0x3ed7b0`) y **menos humo** (`0x3f3580`): no han medido el efecto.

Todas son opcionales y cuestan algo de calidad. **Dificultad:** fácil o media.

### B2. Saltarse las esperas triviales de `WAIT_REG_MEM`
- **Qué hace:** cuando la condición de la espera siempre se cumple (por ejemplo `>= 0` en las consultas de oclusión), no la procesa.
- **Origen:** kam0n4ik `R6_CP_POLL_TRIVIAL`. En la ciudad, junto con otro cambio, pasó de 28,8 a 32,8 FPS.
- **Antes de empezar:** comprobar si el procesador de comandos de shadPS4 ya lo hace. **Dificultad:** fácil.

### B3. Dormir en vez de girar mientras se espera a la GPU
- **Qué hace:** sustituye el giro de `0x1695e0` por una pausa corta seguida de `WaitOnAddress`. La escritura de la valla de la GPU despierta al hilo.
- **Origen:** kam0n4ik `R11_LABEL_WAIT`. En peleas ganó +3,3 %, y en Neon Dash perdió −3,4 %.
- **Valor:** sobre todo libera un núcleo; el cambio de FPS es poco. **Dificultad:** fácil o media.

### B4. Fijar los hilos de la GPU a núcleos físicos
- **Qué hace:** fija el procesador de comandos y los hilos de grabación a núcleos físicos y deja libre su hilo hermano de SMT.
- **Origen:**
  - SotC `SOTC_PIN`: en un Ryzen 5600X, de 59 a 65 FPS.
  - GR2fork `one_core_gpu_thread_pin` (GPL): sin medir.
  - kam0n4ik `R10_SPREAD`: sin ganancia, y el 1 % low bajó.
- **Datos:** contradictorios, así que es una prueba A/B barata. **Dificultad:** fácil.

---

## C. Cambios medianos (varios días; de aquí sale la mayor ganancia en peleas)

### C1. Esperar solo la página que falla
- **Qué hace:** limita la espera de una lectura a la página que provocó el fallo, en lugar de la ventana entera.
- **Situación actual:** el perfil usa `SHADPS4_READ_FAULT_WIDEN_SIZE=1048576` (1 MB), justo el enfoque contrario.
- **Origen:**
  - Castlesea `ISS_READBACK_REQUEST_PAGES`: en la pelea «Aftermath», la espera bajó de 4,06 a 0,76 ms por fotograma, y en «Parting» de 4,93 a 1,39.
  - SotC `SOTC_RB_NARROW`, que pasó de 512 a 64 KiB: de 46,0 a ~48,5 FPS.
- **Dificultad:** media. **Riesgo:** medio, porque toca la sincronización.
- **Comprobado (2026-11-30):** el tamaño de la ventana solo cambia cuántos bytes se copian. La espera depende del tick de la copia, que va en orden en su cola, así que ventanas más pequeñas no esperan menos. En la última partida, `Frame stats` mide 0,0 ms de espera de la GPU con unos 59 FPS. No merece la pena hasta ver esperas reales en una pelea.

### C2. Descargas por una cola de transferencia aparte
- **Qué hace:** las lecturas viajan por su propia cola, así que no esperan al trabajo de gráficos.
- **Origen:**
  - Castlesea `ISS_READBACK_FAMILY`: ~2,5 ms por fotograma menos en el hilo principal.
  - Uncharted `BB_SIDE_DOWNLOAD` (GPL): eliminó unos 70 parones por segundo de 5–20 ms.
  - GR2fork `readback_lane.*` (GPL).
- **Comprobado (2026-11-30): ya existe.** El perfil activa `SHADPS4_READBACK_QUEUE=3`, `READBACK_FAST_LANE` y `READBACK_OFFLOAD`. Las lecturas que fallan van por su propia cola (`JobSemaphore` en `BufferCache::ReadMemory`). No queda nada que implementar.

### C3. Menos fallos de escritura
- **Qué hace:** al fallar, desprotege una ventana más grande o marca por adelantado las páginas siguientes.
- **Origen:**
  - SpartanPort y Uncharted (GPL), ventana de 256 KiB: los fallos bajaron de ~115.000/s a 16.000/s, y de 66,4 a 81,0 FPS.
  - SotC `WRITE_AHEAD_PAGES=15`.
- **Situación actual:** nuestro `WRITE_FAULT_WIDEN=2` solo cubre la memoria que ha modificado la GPU. Hay que ver de dónde salen los 24.000 fallos por segundo.
- **Dificultad:** media.

### C4. Reemplazar el shader que ordena las partículas
- **Qué hace:** sustituye el shader de ordenación de partículas (`0x2edaa0c00`) por una versión que no emula las máscaras de 64 carriles.
- **Origen:** kam0n4ik `R12_PSORT`: de 8,5 a 1,5 ms de GPU por fotograma.
- **Por qué ayuda aunque la GPU no sea el límite:** acortaría lo que tarda la cola de cálculo, que es precisamente lo que espera `0x1695e0`.
- **Dificultad:** media. Hay que escribir nuestra propia versión, porque su SPIR-V no tiene licencia.
- **Comprobado (2026-11-30):** ya tenemos un shader propio para la ordenación de partículas (`pgm_hash 0xa16fa93a`, `SHADPS4_SMOKE_SORT_SYNC=1`, activo en el perfil). Lo hicimos para corregir parpadeos, no para ganar velocidad. Antes de seguir hay que medir lo que tarda en la GPU y confirmar que es el mismo shader que reemplaza kam0n4ik.

---

## D. Cambios grandes (más ganancia y más riesgo)

### D1. Pasar a la GPU la segunda espera del fotograma (REA-3)
- **Qué hace:** la segunda espera por fotograma (`0x3ee470` → `0x1695e0`, que espera la DMA de luces de las partículas) deja de hacerla la CPU. En su lugar se pone una barrera en la GPU al principio del siguiente envío de gráficos, con un «reinicio seguro» al final del fotograma.
- **Origen:** kam0n4ik `REA_DEFER_WAIT_B` + `R9_REA3_SAFE_RESET`.
- **Resultados de su autor:** por sí solo produce pares de fotogramas de 17/43 ms. Sin el reinicio seguro, el juego se cuelga a los ~16 minutos.

### D2. Cola de cálculo asíncrono real
- **Qué hace:** manda el cálculo a una cola Vulkan propia y solo espera cuando hay un conflicto real (`MAIN_FREE`, `AQ_IMAGES`).
- **Origen:** kam0n4ik `FB_ASYNC_COMPUTE`. Junto con D1, las peleas pasaron **de 46,6 a 53,0 FPS (+14 %)**.
- **Riesgo:** tuvieron cuelgues por agotamiento de vallas hasta que lo arreglaron.
- **Dificultad:** alta, porque el núcleo shadPS4 da por hecho que todo va por una sola cola.

D1 y D2 son la apuesta de mayor ganancia en peleas, pero exigen semanas de trabajo y muchas pruebas largas.

---

## Descartadas (con el motivo)

| Idea | Motivo |
|---|---|
| Devolver datos a la CPU solo cuando se leen (`FB_LAZY_WB`) | Este port ya funciona así. Además, a su autor no le mejoró las peleas. |
| `GetWriteWatch` en lugar de fallos de página | La memoria del juego son vistas de sección (`MapViewOfFile3`) y Windows no lo admite ahí. |
| Parche de TLS (Castlesea `ISS_TLS_PATCH`) | Ya está hecho: `patch_tcb_loads` en `src/probe.c`. |
| Memoria unificada (`ISS_UNIFIED_MEMORY`) | En NVIDIA bajaba de 117 a 22 FPS. |
| Vallas asíncronas (TLG `ASYNC_FENCES`) | Medidas más lentas: 79 frente a 83 FPS. |
| Ventanas de heap y fusión de tramos (`R9_HEAP_WINDOW`, `REA_MERGE_RUNS`) | Resuelven problemas de su arquitectura, que no son los nuestros. |

## Orden propuesto

1. **A1 y A3:** coste cero. Medir en peleas con el log ampliado.
2. **C1 y C2:** atacan el 15–20 % de lecturas. Primero hay que analizar el log de los medidores de lecturas.
3. **B1:** opciones gráficas para quien prefiera rendimiento.
4. **C4 y B3.**
5. **D1 + D2:** solo si después sigue haciendo falta.

## Agradecimientos

Las ideas de esta lista vienen del trabajo de **kam0n4ik**, **Castlesea**, **HayatoG** (tlg_pc), **AjncSystem**, **FelipePrado0**, **Supermedo**, **BlackLineInteractive** y **junminlee2004**. Cada cambio que se implemente a partir de ellas lo indicará en el código y en el README.
