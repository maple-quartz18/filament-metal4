# Experimental Metal 4 paths

`FILAMENT_METAL4_PURE=1` selects the experimental strict Metal 4 driver on a supported device and
OS. It does not create a Metal 3 command queue; an unmigrated Metal 3 command-buffer path fails
explicitly instead of silently falling back. MSL libraries and render/compute pipeline states use
`MTL4Compiler`; resource objects, argument encoders, and specialized `MTLFunction` objects still
use their common Metal interfaces. This is **not yet a complete production Metal 4 backend**.

`FILAMENT_METAL4_HYBRID=1` selects the older mixed-queue path. Without either switch, the existing
Metal 3 backend remains the default. The individual hybrid switches
`FILAMENT_METAL4_HYBRID_RENDER`, `FILAMENT_METAL4_HYBRID_UPLOADS`,
`FILAMENT_METAL4_HYBRID_MIPMAPS`, `FILAMENT_METAL4_HYBRID_BLITS`, and
`FILAMENT_METAL4_HYBRID_CV` each accept `1` and can be used independently for testing.
Enabling hybrid rendering also enables the Metal 4 CV path.

The hybrid driver retains its Metal 3 queue for ordering and fallback. An `MTLEvent` orders work
across its queues. The first occurrence of each remaining Metal 3 blit category is logged; a managed
descriptor resource disables hybrid rendering for that driver.

## Submission and completion

Metal 4 batches use a `MTLSharedEvent` timeline, with a conservative wait between batches.
The queue event reports GPU progress; it does **not** guarantee that commit feedback handlers
have run or that a workload succeeded. Strict `finish()` waits for event retirement first and then
feedback under `FILAMENT_METAL4_FINISH_TIMEOUT_MS` (default 5000 ms); a timeout is not interpreted
as GPU retirement.
Feedback callbacks are not promised to execute in submission order, but the completed-feedback
watermark advances only after every earlier callback has returned. A reported Metal 4 GPU error
marks the driver unrecoverable and wakes feedback waiters. Host-side injected errors have been
tested in disposable processes; recovery from an actual GPU failure has not been validated.

Consecutive driver-thread buffer uploads share one compute encoder and residency set, with
intra-encoder device-visible barriers for overlapping writes. The batch is submitted before other
GPU operations and on driver flush, or when it reaches 128 uploads or 16 MiB of staging data.
The strict mode uses a separate Metal 4 worker queue and waits on the main queue's shared event
before async uploads. Hybrid worker-thread uploads still use Metal 3, and pending driver uploads
and their Metal 3 wait are submitted before the worker job is launched.

Eligible texture readbacks use Metal 4 feedback; a separate empty marker is currently submitted
for each. The readback waits for successful feedback through the preceding copy as well as the
marker; a reported copy or marker error leaves the CPU output unchanged. The descriptor release
callback does not carry an error status, so it must not by itself be interpreted as proof of valid
output after a driver error. Fences also use a Metal 4 marker; hybrid fences still cross the Metal
3 bridge.
These markers favor correctness over throughput. Native drawable blits/readbacks use the
`CAMetalLayer.residencySet` and drawable wait/signal contract. On the tested M6/macOS 27.2, the
drawable reported managed storage even though the layer-managed residency path passed Metal
validation; this exception is not applied to ordinary managed textures. Strict mode tracks native
drawables acquired during the frame even after `makeCurrent` switches swap chains, and releases any
still held at frame end or when their swap chain is destroyed.

Strict-mode timer queries use per-measurement `MTL4CounterHeap` entries and the device's
`queryTimestampFrequency`, not an assumed GPU clock. `FrameScheduledCallback` is scheduled after
CPU submission; with `CALLBACK_DEFAULT_USE_METAL_COMPLETION_HANDLER`, it runs from Metal 4
feedback after GPU completion.

The backend `Program` accepts an explicit `computeThreadgroupSize`; callers must match the shader's
local workgroup size. Programs that omit it keep the previous `16x1x1` default. The compute material
runtime is not implemented upstream and does not yet propagate material `groupSize` to `Program`.

Known gaps include the render adapter's limited selector coverage, resource/format combinations
that cannot create a shared staging texture, and actual GPU/device-loss recovery. Strict async
uploads now report `FAILED` when feedback carries an error. Shared terminal state interrupts strict
timeline waits on reported errors; production shutdown publishes `SHUTTING_DOWN`; and an expired
strict finish enters `WORKLOAD_STALLED` quarantine without fabricating an event signal or resetting
resource pools. The quarantine is process-lifetime when retirement is not proven, so it is safe but
not an in-process recovery mechanism. Some platform APIs and pre-existing Metal backend features
remain unimplemented. Do not treat the strict switch as proof that all Filament workloads or
platforms are supported.

## MetalFX Temporal Denoised

The ordinary Temporal opt-in path is enabled with:

```text
FILAMENT_METAL4_PURE=1
FILAMENT_METAL4_TEMPORAL=1
```

The Denoised variant uses:

```text
FILAMENT_METAL4_PURE=1
FILAMENT_METAL4_TEMPORAL_DENOISED=1
```

It reuses Filament's existing TAA `FrameHistory`, camera jitter, unjittered matrices and object
motion-vector pass. Each scaler is cached and encoded through `Metal4CommandBatch`; all input/output
allocations are resident on the existing Metal 4 timeline, with an `MTLFence` retained by the
batch. The first configuration forces `MSAA=0x` (`enabled=false`, `sampleCount=0`); removing both
environment variables restores the
existing TAA/MSAA fallback.

The Denoised path now builds a real material semantic MRT using internal `GBUF` and
`GBUF_OVERLAY` variants. Opaque/masked draws write normal, diffuse albedo, specular albedo and
perceptual roughness; alpha-blended draws write the reactive mask and linear transparency overlay.
The normal is world-space encoded to `[0,1]` and the roughness is the material's perceptual value
(`[INFERENCE]`; the public SDK header does not define these encodings). Old/custom `.filamat`
packages without the optional variants retain the clear fallback for their pixels. A
`TRANSLUCENT` view still uses the existing fallback.

The macOS viewer UI no longer exposes the implementation name `TAA`: its View panel exposes
`TEMPORAL` and `DENOISED`. The two controls are mutually exclusive and toggle the registered
`d.renderer.metal4_temporal` / `d.renderer.metal4_temporal_denoised` properties at runtime; they
are effective only on pure Metal 4 with a supported scaler. The UI disables the `MSAA 4x` control
while either MetalFX mode is active, while turning both modes off restores the normal TAA/MSAA
fallback settings.

## CoreVideo external images

The Metal 4 path requests `MTLStorageModeShared` when creating a `CVMetalTexture` using
`kCVMetalTextureStorageMode`. This retains CoreVideo's live mapping: the producer must follow
CoreVideo's locking rules and must not overwrite an image while the GPU is using it. The backend
retains the `CVMetalTexture` and pixel buffer through GPU completion.

The supported formats are the same as the existing backend:

* `kCVPixelFormatType_32BGRA`, including CVPixelBuffer-backed swap chains.
* `kCVPixelFormatType_420YpCbCr8BiPlanarFullRange`, as either individual planes or a converted
  RGBA texture. The conversion uses `MTL4Compiler`, `MTL4ArgumentTable`, and
  `MTL4ComputeCommandEncoder`, with the existing full-range conversion matrix.

If CoreVideo cannot create the requested shared mapping, the Metal 4 CV path reports an error
rather than passing a managed resource to Metal 4. Metal-incompatible CV buffers and formats not
already supported by the backend are not made compatible by this switch.

For a focused regression run on a Metal 4-capable macOS host:

```sh
MTL_DEBUG_LAYER=1 MTL_SHADER_VALIDATION=1 MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1 \
FILAMENT_METAL4_HYBRID=1 \
out/cmake-debug/filament/backend/backend_test_mac -a metal -k \
  --gtest_filter='BackendTest.RenderExternalImage*:BackendTest.ReadExternal420PlanesAfterDestroy:BackendTest.ExternalBGRAReflectsLaterCPUUpdate:BackendTest.ReadConverted420AfterDestroy:BackendTest.RenderToCVPixelBufferSwapChain'
```
