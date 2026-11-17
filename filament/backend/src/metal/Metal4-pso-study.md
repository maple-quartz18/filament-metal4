# Metal 4 render pipeline study: Apple M6

Date: 2026-11-17. Host: Mac mini, 12-core Apple M6 GPU, 16 GB unified memory, macOS 27.2
(`26B123`), Xcode 27.2 (`27B52`), `MacOSX27.2.sdk`. This is an experimental measurement,
not a production benchmark or a guarantee for other devices.

## Current Filament path

- `MetalShaderCompiler::init` starts one compiler worker. Material `compilePrograms` waits for
  shader program compilation, not creation of every render pipeline state.
- `MetalDriver::bindPipeline` constructs a `MetalPipelineState` using the program, vertex layout,
  attachment formats, sample count, blend state, and write masks. On a state change it calls
  `pipelineStateCache.getOrCreateState`.
- `StateCache` returns a cached pipeline on a hit. On a miss it creates outside its mutex and then
  inserts; simultaneous misses for the same key can therefore perform duplicate work.
- Strict Metal 4's `PipelineStateCreator` calls the synchronous
  `newRenderPipelineStateWithDescriptor:compilerTaskOptions:error:` selector. The complete
  render PSO key is not available when the material program alone is created.

## Target scene, warm system cache

Two instrumented strict-mode `gltf_viewer` runs loaded `kdr_godot/scene/kdr_scene.glb`, rendered
60 headless frames at 800x600 and a fixed 1/60 s timestep. The macOS system shader cache was **not
cleared** and had been exercised by previous runs. API and shader validation were not enabled.
Temporary timers surrounded render PSO creation and the driver's `getOrCreateState` call. They
were removed after the measurement; timing and per-call logging add overhead.

| Metric | Run A | Run B |
|---|---:|---:|
| Driver render state lookups | 1,764 | 1,701 |
| All render PSO creation calls | 21 | 21 |
| Creation sum, all threads | 32.09 ms | 2.77 ms |
| Creation median / max | 0.163 / 28.38 ms | 0.149 / 0.200 ms |
| Driver lookup P95 / max | 0.001 / 0.439 ms | 0.001 / 0.216 ms |

In run B, 20 creation logs were immediately followed by a driver lookup for the same shader
function pair; one creation had no corresponding driver lookup. This is consistent with roughly
1,681 of 1,701 driver lookups reusing a cached state, but the probe did not directly instrument
the hit branch. These lookups are only the calls made after `StateTracker` reports a change, **not
the total draw count**. The extra creation also uses the shared cache, but the probe did not
identify its call site. Run A's 28.38 ms creation did not have a matching driver lookup log; it
must not be attributed to a render-thread stall without a call stack.

In a separate warm 60-frame run, 181 shader-program compilation jobs logged a sum of 140.96 ms
of individual wall durations (median 0.366 ms, max 11.81 ms). The 18 instrumented `getProgram`
calls took at most 0.0011 ms each. Job wall durations can overlap and must not be summed as elapsed
startup time. All three instrumented scene runs showed the existing handle-arena fallback warning.
The run B image and the program-study image matched the earlier non-validation Metal 4 60-frame
image pixel-for-pixel.

## Controlled render PSO experiment

The workload used the vertex and fragment MSL captured for `rps20` in the prior target-scene
GPU trace, with an approximately matching 4x MSAA, RGBA16Float render descriptor and three
vertex attributes. Each fragment variant adds a different live output multiplier so that its
source is semantically distinct. The variants are not the original identical scene shader and
the resulting pipelines were **not drawn**. Metal libraries were created before timing PSOs;
their compilation time is excluded. Validation was disabled for these timing runs.

Each mode received its own set of new variants. The test did not clear system caches or prove
that all internal compiler cache layers missed. Changing submission order reduces but does not
eliminate cache, frequency, and scheduling effects. `sync_parallel` uses `dispatch_apply` to
call the synchronous Metal API from multiple host threads. `async` submits completion-handler
requests and waits for all callbacks; no archive serializer was attached.

| N | Order | Serial sync, total | Async, total | Parallel sync, total |
|---:|---|---:|---:|---:|
| 8 | sync, async, parallel | 363.73 ms | 173.55 ms | 101.92 ms |
| 8 | parallel, async, sync | 362.27 ms | 173.81 ms | 105.26 ms |
| 16 | async, sync, parallel | 730.96 ms | 319.24 ms | 163.54 ms |
| 16 | parallel, async, sync | 722.81 ms | 317.00 ms | 170.89 ms |

Async submission itself took 0.04–0.08 ms for these batches, but the completion times shown
above are much longer. In these samples the async API finished about 2.1–2.3x faster than serial
sync; parallel sync finished sooner than async. This does not prove a general ordering across
shaders or prove which cores ran the compiler. One N=1 trial was 44.26 ms sync versus 52.55 ms
async; one N=32 trial was 1,574.06 ms sync versus 652.55 ms async, without a parallel-sync
control. The trials are too few for reliable population-level P95 claims.

Within the same process, repeating the exact descriptors through sync or async was much faster
than the new variants. For example, N=16 warm serial sync took 2.59–2.73 ms total. In both
N=8 and N=16 samples, submitting an async-built descriptor later through sync, and vice versa,
also took the warm path. These are Metal-level repeated creation measurements, not a measurement
of Filament's in-process `StateCache`.

## Archive observation: not ready for integration

Separate pilot runs attached an `MTL4PipelineDataSetSerializer` configured with
`CaptureBinaries` to the compiler. After all async completion callbacks and
`MTL4CompilerTask::waitUntilCompleted`, the serializer was flushed.

- In two N=2 runs, the archive returned both synchronously created variants through the direct
  `MTL4Archive` API, but returned `Failed to find fragment function main0` for both asynchronously
  created variants. A fresh process reopened the first archive and reproduced the same hit/miss
  pattern.
- After recreating the async variants through the synchronous API and flushing a second archive,
  both variants were retrievable. A fresh process retrieved those two and failed to find the
  first archive's sync variants in the second archive, providing a negative control.
- With the serializer attached, the synchronous recreation of two previously async-created
  variants took 70–81 ms total in those two runs. In the non-serializer N=8 cross-mode runs,
  the synchronous recreation of eight async-created variants took approximately 1.3 ms total.
  The variant sets and process states differ, so this is a diagnostic contrast, not a causal
  proof about the serializer.
- Some serializer-enabled async pilot processes crashed. An LLDB stack stopped inside Metal's
  `MTLCompilerFunctionRequest::serializedRequest` / `MTLHashKey::getHashTools`. One validation
  pilot also failed to reopen its archive with a deployment-target compatibility error.

These observations are specific to this harness and OS build. They do not establish whether the
cause is application misuse, an API constraint not yet understood, or a system defect. Do not
enable serializer plus asynchronous render PSO creation in the production backend until a smaller
reproducer, descriptor/object lifetime audit, and archive round-trip tests resolve this.

## Proposed next implementation step

1. Add opt-in measurements of cache hits, misses, duplicate concurrent requests and render-thread
   wait time, including separate program-library and PSO timings. Avoid clearing user caches.
2. Introduce a single-flight pending entry per complete PSO key. Retain its descriptors/functions
   while compiling, publish exactly one success or error, and make destruction/shutdown safe.
   Do not hold the cache mutex during compilation or while invoking callbacks.
3. Queue known full PSO keys ahead of first use with bounded concurrency. For an incomplete key or
   a PSO not ready when drawing, preserve the existing blocking/correctness behavior; do not
   silently skip draws. Merely replacing a synchronous call with an async call followed immediately
   by a wait does not provide the measured batching benefit.
4. Test program destruction while a compile is pending, repeated requests for the same key,
   error delivery, teardown, descriptor lifetime, and Metal 3 / hybrid regressions. Benchmark
   real scene startup and frame-time percentiles before declaring an improvement.
5. Investigate binary archives separately; use stable shader-content and specialization keys
   rather than process-local Objective-C pointers, and verify compatibility and invalidation.

The temporary benchmark source, shader extracts, raw logs and archives are under
`/private/var/folders/pj/pmvfnh412s70xx88r_ynh0dm0000gn/T/opencode/pso-study-real-shaders/`.
They were not added to `kdr_godot`. The standalone harness accepts captured vertex/fragment source,
batch size, order and archive path; `-` disables archive capture.
