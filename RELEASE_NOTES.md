# Metal4-only Release Notes

## 2026-11-18

### 架构

- 构建目标收敛为 macOS + Metal4。
- 删除 legacy non-Metal platform paths。
- 删除 legacy shader conversion chain。
- 材质 shader 改为 native MSL 生成。
- 材质包只保留 Metal shader chunk。

### Native MSL

- 新增 vertex/fragment native MSL interface generation。
- 支持 Filament vertex attributes、varyings、descriptor sets、dynamic UBO offsets、
  textures、samplers 和基础 MRT 输出。
- Material DSL semantic analysis 改为 native analyzer。

### Metal4

- 使用 `MTL4Compiler` 编译 native MSL。
- 使用 `MTL4ArgumentTable` 绑定资源。
- 使用 Metal4 command allocator、residency 和 timeline。
- 渲染、上传和读回只走 Metal 4，不再需要打开严格模式，也不会回退到 Metal 3。
- 仅保留 MetalFX Temporal／Denoised 作为时域抗锯齿和重建路径；关闭两者后走普通渲染。

### 验证

已验证：

```bash
ninja -C out/cmake-debug
xcrun -sdk macosx metal -c generated.metal -o generated.air
./out/cmake-debug/filament/test/test_filament \
  --gtest_filter=MotionVectorsTest.MaterialVertexDisplacement
```

## 当前限制

- native MSL 的完整 PBR、材质函数转译和部分 MRT variant 仍在扩展。
- pipeline archive/cache 尚未作为稳定发布接口承诺。
- 只支持 Apple GPU 上的 Metal4 runtime。
