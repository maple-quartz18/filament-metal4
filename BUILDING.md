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
  -DFILAMENT_SUPPORTS_VULKAN=OFF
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

Metal 4 是唯一后端路径，无需环境变量。运行需要 macOS 26 或更高版本，
以及支持 Metal 4 的 Apple GPU。

```bash
./out/cmake-debug/filament/test/test_filament
```

该路径使用 `MTL4CommandQueue`、`MTL4CommandBuffer`、`MTL4ArgumentTable`
和 `MTL4Compiler`。

## macOS 原生窗口运行

桌面 sample 使用 AppKit 原生窗口，不依赖 SDL。`filamentapp` 通过
`NSApplication`、`NSWindow`、`NSView` 和 `CAMetalLayer` 创建窗口，并使用标准
AppKit event loop 驱动 Metal 4 渲染。

```bash
./out/cmake-debug/samples/hellotriangle
```

窗口关闭按钮和应用菜单中的 `Quit hellotriangle` 会结束 AppKit event loop。
无窗口测试显式使用：

```bash
./out/cmake-debug/filament/test/test_filament
```

窗口 resize 会按 backing scale factor 更新 `CAMetalLayer.drawableSize`，因此
Retina 窗口的逻辑尺寸和 drawable 像素尺寸可能不同。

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
