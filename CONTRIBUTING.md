# Contributing to Metal4 Filament

贡献必须保持 macOS/Metal4-only 方向。

## 禁止新增

- legacy non-Metal backend
- legacy shader conversion pipeline
- 其他平台 shader fallback
- 运行时根据旧 API 选择 shader language

## Shader 规则

新 shader 必须生成 native MSL，入口位于：

```text
libs/filamat/src/shaders/ShaderGenerator.cpp
```

提交前必须验证：

```bash
xcrun -sdk macosx metal -c generated.metal -o generated.air
```

运行时 shader 必须能够通过 `MTL4Compiler`。

## Metal4 API 规则

使用 Apple SDK 头文件确认 API，而不是凭记忆书写。重点检查：

1. selector 或属性所属对象；
2. 参数类型和 nullability；
3. 生命周期和 residency；
4. encoder/argument table 前置条件；
5. pipeline descriptor 默认值。

Metal4 资源必须通过 residency set 管理。渲染资源必须通过
`MTL4ArgumentTable` 绑定，不新增 Metal3 per-encoder 绑定路径。

## 提交前检查

```bash
git diff --check
ninja -C out/cmake-debug
FILAMENT_METAL4_PURE=1 \
  ./out/cmake-debug/filament/test/test_filament
```

涉及材质生成时，还必须运行：

```bash
./out/cmake-debug/tools/matc/matc --api metal ...
```

## Commit 要求

Commit message 应说明：

- Metal4 API 或 shader binding 变化；
- 是否改变 argument buffer layout；
- 是否影响 MetalFX、motion vectors 或 MRT；
- 运行过的构建和测试命令。
