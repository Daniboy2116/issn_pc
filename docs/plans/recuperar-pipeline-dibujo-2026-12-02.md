> **Nota de revisión (Claude, 2026-12-02):** plan redactado por Gemini 4 Neon. Corrección: el perfil de CUSA00223 (`scripts/game_profiles.py`) **ya activa** casi todos los flags que las fases 1, 3 y 4 dan por "apagados" (`CP_SPLIT_POST_*`, `DEPTH=1024`, `WRM_PARTIAL`, `FENCE_FORWARD`, `FRONT_DERIVE`, `RENDER_STATE_MEMO`, `VIEWPORT_MEMO`, `POP_FASTPATH`, `GPU_MOD_RELAXED`, `READ_BIND_MEMO=3`, `LEAN_BIND`, `TEX_BIND_MEMO`, `A2`, `PAR_REC=2`). Lo realmente nuevo es: medir (fase 0), ignorar `DmaData` no-op en FRONT, despertar con `WaitOnAddress`, el **Constant Ring en FRONT (fase 2)** y quizá el Texture Set Memo (comprobar antes si `TEX_BIND_MEMO`/`TEX_MEMO_HASH` ya lo cubren). Las ganancias estimadas de las fases 1, 3 y 4 son por tanto optimistas. Los parches del pipeline antiguo están en los commits 13486e5, f455837, bddfdcb, 18bd5ad, 542f2d4, 584f6a2 y 0211962 (anteriores a 52e664d).

# Plan de recuperación del pipeline de dibujo y descarga de BACK sobre `CP_SPLIT`

## 1. Mapeo: `ISSN_DRAW_PIPE` (antiguo) frente a `CP_SPLIT` (actual)

**Conclusión clave:** el hilo **BACK actual ya equivale al antiguo Stage B**, no a Stage A+B juntos. `CP_SPLIT` (`SHADPS4_CP_SPLIT=2`) ya reproduce la división estructural de dos etapas que tenía `ISSN_DRAW_PIPE`; lo que hoy falta (o está desactivado por defecto) son las optimizaciones de *segunda y tercera ronda* que descargaban trabajo de Stage B hacia Stage A y eliminaban bloqueos y drenajes.

| Responsabilidad | Core antiguo (`ISSN_DRAW_PIPE`) | Core actual (`CP_SPLIT`) |
|---|---|---|
| Decodificación PM4 (DCB/CCB/ACB), `regs`, motor de constantes | Stage A (`ProcessGraphics`/`ProcessCompute`) | **FRONT** (`shadPS4:GpuCommandFront`): [liverpool.cpp](../../gpu/shadps4/video_core/amdgpu/liverpool.cpp#L3186-L3194) `FrontProcess` → `ProcessLoop` (~L10649) |
| Clasificación y búsqueda de pipeline + captura de `user_data`/`flattened_ud_buf` | Stage A (`FilterDraw`, `GetGraphicsPipeline`, `PostDraw`) | **FRONT**: [vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp#L2945-L3008) `PrepareDrawFront`/`PrepareDispatchFront`, `Liverpool::EmitDraw`/`EmitDispatch` (~L9879, ~L10289), `StagePayload` ([cp_split.h](../../gpu/shadps4/video_core/amdgpu/cp_split.h#L345-L353)) |
| Cola y deltas de registros | Ring SPSC de 16 MiB ([vk_draw_pipe.h](../parallel_gpu.md)), bloques sucios de 32 dwords | Ring SPSC de **4 MiB** ([cp_split.h](../../gpu/shadps4/video_core/amdgpu/cp_split.h#L448-L452)), `JournalRegs` → `EmitRegWrite`, límite `Depth()=64` |
| Espejo de registros, cachés, render state, barreras y grabación Vulkan | Stage B (`bb:DrawRec`, `RunDrawPacket` → `DrawRecord`/`DispatchRecord`) | **BACK** (`shadPS4:GpuCommandProcessor`): `BackLoop` ([liverpool.cpp](../../gpu/shadps4/video_core/amdgpu/liverpool.cpp#L3200-L3496)) → `ExecuteRecordImpl` → `ExecuteDrawRecord`/`ExecuteDispatchRecord` → `Rasterizer::ExecuteDraw` → `DrawTail`/`DrawIndirectTail` (`PrepareRenderState`, `BindBuffers`, `BindTextures`, `UpdateDynamicState`) |

### Qué tenía el diseño antiguo y hoy falta (o está apagado)

1. **Constant Ring en Stage A / FRONT (`+11%` FPS aislado; llevó el pipeline de `+19%` a `+32%`)**: en [f455837.patch](../parallel_gpu.md) y [vk_constant_ring.h](../parallel_gpu.md), Stage A copiaba `Flatbuf` y buffers pequeños de solo lectura (`<= STREAM_THRESHOLD`) a un ring host-visible de 32 MiB y Stage B solo enlazaba el descriptor. Hoy **no existe**: `BindBuffers` ([vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp#L13155-L13235)) y `BufferCache::ObtainBuffer` ([buffer_cache.cpp](../../gpu/shadps4/video_core/buffer_cache/buffer_cache.cpp#L6407-L6421)) ejecutan `stream_buffer.Copy` en BACK (~6,6 copias/draw, ~2,3 µs/draw según comentario interno; `ObtainBuffer` representa ~61% del coste por draw).
2. **Eliminación de drenajes por defecto (`79.8 → 103.5 FPS` en el core viejo)**: hoy `CP_SPLIT` tiene `POST_DMA`, `POST_ASC`, `POST_TASK_DONE`, `TASK_GUARD`, `POST_FENCE`, `POST_WDATA`, `POST_FLIP`, `POST_ORDER`, `WRM_PARTIAL`, `FENCE_FORWARD` y `FRONT_DERIVE` **todos apagados por defecto**, `Depth=64` (corto para 3500–4000 draws/frame), y `RunGfxDma` aún reserva registro en ring para los ~70k/s `DmaData` no-op a `0x3022C` en lugar de ignorarlos en FRONT.
3. **Señalización diferida de fences tras copias de host (`SignalAfterHostCopies`, `+9%` en el core viejo)** y **despertar nativo en Windows (`WaitOnAddress`, [0211962.patch](../parallel_gpu.md))**: [cp_split.cpp](../../gpu/shadps4/video_core/amdgpu/cp_split.cpp#L688) usa `std::atomic::wait`/`notify_one`, que bajo libc++ en Windows provocó un ~26% de bloqueo en Stage A.
4. **Memos de BACK**: hoy existen `SHADPS4_RENDER_STATE_MEMO`, `SHADPS4_READ_BIND_MEMO`, `SHADPS4_LEAN_BIND`, `SHADPS4_GPU_MOD_RELAXED` y `SHADPS4_POP_FASTPATH` (equivalente a [bddfdcb.patch](../parallel_gpu.md)), todos apagados por defecto, pero **falta el Texture Set Memo por etapa** (32768 entradas en el core viejo, `+5,6% + 1,3%` FPS).

---

## 2. Enfoque recomendado

**Recomendación: opción (b) — mover carga de buffers/constantes y pre-derivación desde BACK hacia FRONT (Constant Ring + activación segura de flags de `CP_SPLIT` + memos de BACK), descartando la opción (a) de una tercera etapa serial (`back-A` / `back-B`).**

### Justificación basada en mediciones históricas y datos actuales

- **Holgura real en FRONT:** con FRONT al 35–45% y BACK al 75–84%, existe un 55–65% de margen ocioso en FRONT. Desplazar 15–25% del trabajo de BACK a FRONT equilibra ambos hilos (~55–65%) sin introducir otro hilo serial ni latencia adicional.
- **Por qué falla una 3.ª etapa serial (a):**
  1. En [parallel_gpu.md](../parallel_gpu.md), el experimento `bb:TexBind` demostró que partir trabajo acoplado por draw entre hilos cuesta más por rebotes de caché que lo que ahorra (~6200 vs ~4600 ciclos + ~2500 de sincronización: **0% ganancia**).
  2. En este árbol `BufferCache` y `TextureCache` están entrelazados: `BindBuffers` consulta `texture_cache.FindImageFromRange` e `InvalidateMemoryFromGPU` ([vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp#L12949-L13296)), y ambos emiten copias/barreras al mismo `Scheduler` de productor único. Separarlos en `back-A`/`back-B` exigiría un segundo `BackMirror`, un segundo ring SPSC, serializar barreras/subidas y duplicar puntos de drenaje (riesgo alto de carreras de orden como `542f2d4`).
  3. Además, el árbol ya cuenta con paralelismo **horizontal** (`SHADPS4_A2` en [vk_a2.h](../../gpu/shadps4/video_core/renderer_vulkan/vk_a2.h), `SHADPS4_PAR_REC` en [vk_scheduler.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp#L67-L82), `SHADPS4_LEAN=2` en [lean_parse.h](../../gpu/shadps4/video_core/amdgpu/lean_parse.h)). Si tras (b) BACK sigue siendo cuello de botella con >10 hilos libres, escalar horizontalmente rinde mucho mejor que añadir una 3.ª etapa serial.
- **Por qué (b) tiene retorno probado:** el Constant Ring en Stage A dio `+11%` FPS sobre un pipeline de dos etapas ya maduro, reduciendo drenajes dio hasta `+29%`, y los memos de RenderState + TextureSet aportaron `+9%` y `+5,6%` adicionales.

---

## 3. Paso 0 (medición obligatoria antes de cambiar nada)

El 75–84% de uso de BACK observado en el sistema operativo **incluye spin-wait**: `Channel::WaitForWork` ([cp_split.cpp](../../gpu/shadps4/video_core/amdgpu/cp_split.cpp#L782-L815)) gira con `_mm_pause()` durante `SHADPS4_CP_SPLIT_SPIN_US` (50 µs por defecto) antes de aparcar en `doorbell.wait`. En cambio, `back_idle_ticks` suma **tanto spin como aparcado**.

### Qué activar y leer en una escena pesada (~43 FPS, 3500–4000 draws/frame)

1. **Habilitar métricas ya existentes (sin recompilar):**
   ```text
   SHADPS4_CP_SPLIT=2
   SHADPS4_DRAW_COST=1
   SHADPS4_CP_WAIT_STATS=1
   ```
   Asegurar que el filtro de log incluye `Render:Info` y `Render_Vulkan:Info`. `Channel::MaybeLog()` ([cp_split.cpp](../../gpu/shadps4/video_core/amdgpu/cp_split.cpp#L828-L897)) se ejecuta automáticamente cada ~10 s cuando `SHADPS4_CP_SPLIT>0` (`quiet=false` en el canal principal, invocado desde `EmitDraw`/`EmitDispatch`/`RunAscPacket`).
2. **Métricas clave a extraer:**
   - De `CpSplit:`: `back_idle_ms`, `window_s`, `front_wait_ms` (`drain_ms` + `depth_wait_ms`), `full_wait_ms`, `max_lead`, `front_parks`.
     - **Trabajo real de BACK (%)** $= 100 \times (1 - \frac{\text{back\_idle\_ms}}{\text{window\_s}\cdot 1000})$.
     - **Spin de BACK (%)** $\approx \text{CPU\% OS de BACK} - \text{Trabajo real de BACK (\%)}$.
   - De `CpSplit drains (n/waited/ms):`: qué `DrainReason` (`pkt_fence`, `pkt_wdata`, `pkt_dma`, `wait_reg_mem`, `task_done`, `idle_tail`, `call_asc_*`) domina las esperas.
   - De `DrawCost:` ([vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp#L495-L545)): `back idle (WaitForWork) %`, `draw time %`, ns/draw por fase (`Prepare`, `BindBuffers`, `BindTextures`, `BeginRendering`, `VertexIndex`, `DynamicState`) y el desglose de `buffer bindings read/written` (`find`, `walk`, `sync_rest`, `obtain_other`, `barrier_written`).
   - De `CpWait:` ([liverpool.cpp](../../gpu/shadps4/video_core/amdgpu/liverpool.cpp#L1060)): tiempo de FRONT esperando al guest vs `WaitRegMem`.
3. **A/B rápido de spin (0 código):** repetir 30 s con `SHADPS4_CP_SPLIT_SPIN_US=0` frente a `50`. La caída directa en CPU% de BACK en Task Manager/profiler confirma el porcentaje de spin.
4. **Instrumentación mínima opcional (~5 líneas en `cp_split.cpp:WaitForWork` y `MaybeLog`):** separar `back_spin_ticks` (bucle `_mm_pause`) y `back_park_ticks` (`doorbell.wait`) + `back_parks` para tener la cifra exacta en cada ejecución futura.

**Criterio de decisión:** si `back_idle_ms` supera el 25% y dominan los drains, Fase 1 dará el mayor salto inmediato; si el trabajo real de BACK es >70% con `BindBuffers`/`ObtainBuffer` a la cabeza, Fase 2 (Constant Ring) y Fase 3 atacan el cuello real.

---

## 4. Plan por fases (entregables pequeños detrás de flags, apagados por defecto)

### Fase 1: Perfil de drenajes reducidos, ring ampliado y endurecimiento de `CP_SPLIT`

- **Flags (off por defecto):** `SHADPS4_CP_SPLIT_RING_MB` (default 4, probar 16), `SHADPS4_CP_SPLIT_SKIP_NOOP_DMA=1`, `SHADPS4_CP_SPLIT_WIN_FUTEX=1`, más perfil combinado de flags existentes (`DEPTH=256`, `REG_BATCH=1`, `DONE_BATCH=8`, `POST_DMA=1`, `POST_ASC=1`, `POST_TASK_DONE=1`, `TASK_GUARD=3`, `POST_FENCE=1`, `POST_WDATA=1`, `POST_FLIP=1`, `POST_ORDER=1`, `WRM_PARTIAL=1`, `FENCE_FORWARD=1`, `FRONT_DERIVE=1`).
- **Archivos/funciones:** [cp_split.h](../../gpu/shadps4/video_core/amdgpu/cp_split.h)/[cp_split.cpp](../../gpu/shadps4/video_core/amdgpu/cp_split.cpp) (`Channel::Channel`, `WaitDone`, `WaitForWork`, `WakeBack`), [liverpool.cpp](../../gpu/shadps4/video_core/amdgpu/liverpool.cpp) (`RunGfxDma`, `ProcessLoop` ~L10727-L10805, `IsGpuIdle`/`WaitGpuIdle`, `ProcessCompute`).
- **Cambios concretos:**
  1. Ignorar `DmaData` no-op (`dst_addr_lo == 0x3022C`) en FRONT sin emitir registro `Packet` (`RunGfxDma`).
  2. Permitir ring de 16 MiB y `Depth=256..512` para absorber ráfagas de 3500+ draws sin `depth_waits`/`full_waits`.
  3. En Windows con libc++, reemplazar `wait/notify_one` de `Channel` por `WaitOnAddress`/`WakeByAddressSingle` ([0211962.patch](../parallel_gpu.md)).
  4. **Blindaje anti-`542f2d4`:** verificar que `IrqC::Signal(GpuIdle)` en el `idle_tail` de `ProcessLoop` (y `WaitGpuIdle` vía `pending_retire`) nunca se dispare antes de que BACK haya ejecutado todos los `EventWriteEop`/`Eos`/`ReleaseMem` **y** `VkRecorder` haya completado cualquier señal o copia de host diferida; igual antes de `WriteData`/`ReleaseMem` de cómputo cuando haya trabajo gráfico pendiente.
- **Propiedad:** FRONT = PM4, `Liverpool::regs`, `PipelineCache` lookup, `DeriveVertexInputs`, `posted_writes`; BACK = `BackMirror`, `BufferCache`, `TextureCache`, `Scheduler`, `IrqC`, todas las escrituras en memoria guest.
- **Puntos de drenaje:** `WaitRegMem` no reenviable/no cubierto por `WrmPartial`, `CondExec`, `MemSemaphore`, solape en `TASK_GUARD` sobre command buffers activos, `DumpConstRam`, `DrainForFrontFault` en read faults de FRONT, `FrontExit`, e `IdleTail` síncrono (o `POST_ORDER` ordenado en BACK antes de `GpuIdle`). Draws/dispatches indirectos ya viajan asíncronos (`DrawIndirectTail` / `ExecuteDispatch`).
- **Verificación:** activar `SHADPS4_CP_SPLIT_VERIFY=1` (`VerifyMirror` + `VerifySnapshot` + `DrawRelookup`) y `SHADPS4_CP_SPLIT_FRONT_DERIVE=2` (0 discrepancias), revisar `CpSplit drains` (drains/frame < 15), soak test de 30 min en combate (sin corrupción de heap ni cuelgues en `WaitRegMem`), y A/B FPS en la misma ejecución alternando flags o builds.

### Fase 2: Constant Ring en FRONT (`SHADPS4_FRONT_CONST_RING=1`, `=2` verify)

- **Archivos/funciones:** nuevo `renderer_vulkan/vk_constant_ring.h` (portado desde [vk_constant_ring.h](../parallel_gpu.md) con stamps SPSC de [bddfdcb.patch](../parallel_gpu.md)); [cp_split.h](../../gpu/shadps4/video_core/amdgpu/cp_split.h) (`FrontRingBinding`, `ring_end`); [liverpool.cpp](../../gpu/shadps4/video_core/amdgpu/liverpool.cpp) (`EmitDraw`, `EmitDispatch`, `ExecuteDrawRecord`, `ExecuteDispatchRecord`); [vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp) (`CollectFrontRingBindings`, `BindBuffers` ~L13155 y ~L13208); [buffer_cache.h](../../gpu/shadps4/video_core/buffer_cache/buffer_cache.h)/[memory_tracker.h](../../gpu/shadps4/video_core/buffer_cache/memory_tracker.h).
- **Diseño:**
  1. FRONT asigna y copia en un `ConstantRing` de 32 MiB (`MemoryUsage::Stream`): (a) `Flatbuf` (`flattened_ud_buf`) y `ClipPlanes` activos; (b) bindings de buffer de solo lectura no formateados con `0 < size <= StreamCopyMaxSize()` que **no** estén marcados `GpuModified` ni solapen con escrituras GPU pendientes.
  2. Seguimiento de escrituras GPU pendientes en FRONT (`NotePendingGpuWrite`, fusionando rangos solapados y podando cada 64 consultas como en "Third round"): cubre storage buffers con `desc.is_written`, más `posted_writes` de DMA/`WriteData`/fences. Si hay solape, `GpuModified` o el ring está lleno, el binding se omite y cae limpiamente a BACK.
  3. BACK, en `BindBuffers`, comprueba si el slot trae `FrontRingBinding`: si existe, salta `FindBuffer`, `ObtainBuffer`, `stream_buffer.Copy` y `GetBarrier`, enlazando `(const_ring.Handle(), offset, size)` con ajuste 0. Al concluir el registro llama a `ConstantRing::Stamp(rec.ring_end)` con `scheduler.CurrentTick()`. FRONT retira marcas leyendo `MasterSemaphore::KnownGpuTick()`/`IsFree()`.
- **Propiedad:**
  - `ConstantRing`: escritura de datos + `position`/`retired` = **solo FRONT**; `Stamp` (`stamps_head`) = **solo BACK** (cola SPSC lock-free, sin mutex).
  - `BufferCache`, `TextureCache`, `Scheduler`, `BackMirror` = **exclusivos de BACK**. FRONT solo realiza lecturas atómicas lock-free (`MemoryTracker::GpuModifiedInRangeRelaxed` + `MasterSemaphore::KnownGpuTick`).
- **Riesgos históricos y mitigación:**
  - *Fallos de lectura en FRONT al copiar memoria guest:* FRONT **no** es `t_is_cp_thread`; ante un read fault sobre página protegida por GPU, `DrainForFrontFault` vacía BACK antes de descargar (evita carreras de descarga concurrente observadas al investigar `542f2d4`).
  - *Datos obsoletos por storage buffer/DMA previo en vuelo:* cualquier rango escrito en cola obliga al fallback a BACK.
  - *Reutilización prematura del ring:* el stamp usa el tick de envío real de BACK en `Scheduler` y se retira solo cuando `MasterSemaphore::IsFree(tick)` confirma fin en GPU.
- **Verificación:** `SHADPS4_FRONT_CONST_RING=2` (modo VERIFY): BACK obtiene los bytes por el camino normal (`ObtainBuffer`/guest) y hace `memcmp` contra el rango copiado en `ConstantRing` (más comprobación periódica de tablas SRT tipo `ISSN_PIPE_VERIFY`, protegida contra faults); log cada 10 s con `hits`, `bytes_mb_s`, `fb_gpu_mod`, `fb_pending_wr`, `fb_ring_full`, `mismatches` (debe ser 0); A/B FPS en una ejecución con toggle dinámico o env flag.

### Fase 3: Memos y reducción de coste por draw en BACK

- **Flags (off por defecto):** habilitar y validar en conjunto `SHADPS4_RENDER_STATE_MEMO=1` (`=2` verify), `SHADPS4_VIEWPORT_MEMO=1`, `SHADPS4_POP_FASTPATH=1`, `SHADPS4_GPU_MOD_RELAXED=1` (`=2` verify), `SHADPS4_READ_BIND_MEMO=3` + `SHADPS4_LEAN_BIND=1`; añadir **`SHADPS4_TEX_SET_MEMO=1` (`=2` verify)**.
- **Archivos/funciones:** [vk_rasterizer.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.cpp) (`BindTextures` ~L13438, `DrawTail` ~L8604), [vk_rasterizer.h](../../gpu/shadps4/video_core/renderer_vulkan/vk_rasterizer.h), [vk_scheduler.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp#L36).
- **Diseño del Texture Set Memo:** tabla directa de 32768 entradas por etapa (hasta 16 texturas muestreadas), indexada por hash de los T#/S#; válida si coinciden `texture_cache.StructGeneration()`, los `backing`s, imágenes limpias y sin feedback de render target ni redirección de upscaler. En acierto omite `FindImage`/`FindTexture` y ejecuta solo efectos por draw (transiciones, `bound_images`, escrituras de descriptores).
- **Propiedad y drenajes:** 100% interno a BACK; cero cambios de propiedad ni nuevos drains.
- **Verificación:** todos los modos `=2` activos simultáneamente (0 mismatches en 5–10 min de juego real), contadores de tasa de acierto (`RenderStateMemo`, `TexSetMemo`, `ReadBindMemo`) y A/B FPS frente a Fase 2.

### Fase 4 (condicional): Escalado horizontal si BACK sigue >75% real

- Solo si tras Fases 1–3 `DrawCost` confirma que BACK sigue limitado (>75% trabajo real) en escenas de 4000 draws.
- En lugar de una 3.ª etapa serial, auditar y habilitar las piezas horizontales ya presentes en el repositorio: `SHADPS4_A2=1` ([vk_a2.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_a2.cpp), stretches nativos en 2–3 workers con resolución diferida de materiales en BACK), `SHADPS4_PAR_REC=2..4` ([vk_scheduler.cpp](../../gpu/shadps4/video_core/renderer_vulkan/vk_scheduler.cpp#L67)) y, solo si FRONT supera ~75%, `SHADPS4_LEAN=2` ([lean_parse.h](../../gpu/shadps4/video_core/amdgpu/lean_parse.h)).

---

## 5. Estimación de esfuerzo y ganancia de FPS esperada

| Fase | Esfuerzo estimado | Ganancia FPS estimada (escena pesada ~43 FPS) | Incertidumbre y factor determinante |
|---|---|---|---|
| **Fase 0 (Medición)** | 0,5 días | 0% (diagnóstico) | Define cuánto del 75–84% de BACK es spin vs trabajo real. |
| **Fase 1 (Drains + ring + endurecimiento)** | 2–3 días (+ soak) | **+5% a +18%** (~45–51 FPS) | Alta si hoy `POST_FENCE`/`POST_DMA`/`TASK_GUARD` están apagados y hay >100 drains/frame; baja (~2–4%) si ya estaban activos en tu perfil actual. |
| **Fase 2 (Constant Ring en FRONT)** | 3–4 días | **+8% a +14%** acum. (~49–57 FPS) | Depende de la fracción real de `ObtainBuffer` que entra por `stream_buffer.Copy` en inFAMOUS Second Son (`DrawCost` de Fase 0 lo acotará antes de programar). |
| **Fase 3 (Memos de BACK + Texture Set Memo)** | 3–4 días | **+8% a +15%** acum. (~53–62+ FPS) | Depende de la tasa de acierto de `RenderStateMemo` y `TexSetMemo` en las pasadas de 3500–4000 draws; riesgo bajo de regresión gracias a modos `=2`. |
| **Fase 4 (Opcional: A2 / PAR_REC / LEAN)** | 4–7 días (estabilización) | **+10% a +25%** adicional | Solo rentable si tras Fase 3 BACK sigue >75% real y la GPU sigue sin saturarse; mayor superficie de bugs. |

**Rango global realista (Fases 1–3 combinadas):** **+20% a +40%** en escenas CPU-bound pesadas (pasar de ~43 FPS a **~52–60 FPS**), con la incertidumbre honesta de que: (1) si una parte grande del 75–84% de BACK en Paso 0 resulta ser spin esperando a la lógica del juego o a `WaitRegMem` de cómputo/CPU, el techo de FPS vendrá dictado por el hilo principal del guest o la latencia ASC, no por el throughput de draws de BACK; y (2) los porcentajes de cada fase no suman linealmente porque al aliviar BACK puede aparecer un nuevo límite (GPU, FRONT o latencia de readbacks en combate).
