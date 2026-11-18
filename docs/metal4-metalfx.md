# Metal4 and MetalFX Validation

MetalFX integration 必须在 Metal4 command submission、residency 和同步路径上验证。
MetalFX Temporal／Denoised 是唯一的时域重建路径，关闭两者时不执行时域重建。

## 验证项目

- Temporal input/output texture residency；
- motion-vector texture 格式和坐标方向；
- reactive mask；
- transparency overlay；
- frame history；
- Metal4 timeline/fence ordering；
- drawable presentation ordering。

## 基础命令

```bash
ninja -C out/cmake-debug
FILAMENT_METAL4_PURE=1 \
  ./out/cmake-debug/filament/test/test_filament
```

## 调试

开发阶段可启用 Metal validation：

```bash
MTL_DEBUG_LAYER=1 \
MTL_SHADER_VALIDATION=1 \
MTL_SHADER_VALIDATION_REPORT_TO_STDERR=1 \
FILAMENT_METAL4_PURE=1 \
FILAMENT_METAL4_TEMPORAL=1 \
  ./out/cmake-debug/samples/gltf_viewer path/to/scene.glb
```

验证 Denoised 时，将 `FILAMENT_METAL4_TEMPORAL=1` 换为
`FILAMENT_METAL4_TEMPORAL_DENOISED=1`。

发生渲染错误时，优先检查：

1. texture 是否加入 residency set；
2. argument table 是否按 vertex/fragment stage 绑定；
3. motion vector 是否使用当前帧和上一帧同一坐标空间；
4. MRT attachment index 是否与 pipeline descriptor 一致；
5. MetalFX 输入输出是否在同一提交顺序中可见。
