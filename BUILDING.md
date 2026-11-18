# Building Filament Metal4

本仓库是 macOS-only、Metal4-only 构建。旧的 其他图形 API 和中间 shader pipeline 不属于支持范围。

## 环境要求

- macOS 26 或更新版本
- Xcode 26 或更新版本
- Apple Silicon GPU
- CMake 3.19+
- Ninja

## 配置

```bash
cmake -S . -B out/cmake-debug -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug \
  -DFILAMENT_BUILD_TESTING=ON \
  -DFILAMENT_SUPPORTS_METAL=ON \
  -DFILAMENT_SUPPORTS_OPENGL=OFF \
  -DFILAMENT_SUPPORTS_VULKAN=OFF \
  -DFILAMENT_SUPPORTS_WEBGPU=OFF
```

## 构建

```bash
ninja -C out/cmake-debug
```

常用目标：

```bash
ninja -C out/cmake-debug gltf_viewer
ninja -C out/cmake-debug matc
ninja -C out/cmake-debug test_filament
```

## Metal4 运行

严格 Metal4 路径：

```bash
FILAMENT_METAL4_PURE=1 \
  ./out/cmake-debug/filament/test/test_filament
```

该路径使用 `MTL4CommandQueue`、`MTL4CommandBuffer`、`MTL4ArgumentTable`
和 `MTL4Compiler`。

## Shader 验证

生成材料：

```bash
./out/cmake-debug/tools/matc/matc \
  --api metal \
  -o out/material.filamat \
  path/to/material.mat
```

导出 MSL 并使用 Apple 编译器验证：

```bash
./out/cmake-debug/tools/matinfo/matinfo \
  --print-metal=0 out/material.filamat > out/vertex.metal

xcrun -sdk macosx metal -c out/vertex.metal -o out/vertex.air
```

运行时 shader 编译由 `MTL4Compiler` 完成。

## 验收

```bash
git diff --check
ninja -C out/cmake-debug
```

必须在 Apple GPU 上验证；本项目不再维护其他图形 API 的构建矩阵。
