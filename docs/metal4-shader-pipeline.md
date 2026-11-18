# Native MSL Shader Pipeline

## 数据流

```text
Material DSL
    ↓
MslMaterialAnalyzer
    ↓
ShaderGenerator
    ↓
native MSL
    ↓
MTL4Compiler
    ↓
MTLRenderPipelineState / MTLComputePipelineState
```

项目不再经过 legacy shader intermediates。

## 入口

```text
libs/filamat/src/sca/MslMaterialAnalyzer.cpp
libs/filamat/src/shaders/ShaderGenerator.cpp
```

生成器负责：

- stage-in attributes；
- vertex/fragment varyings；
- Frame/Object/Material uniform layout；
- dynamic UBO offset；
- argument-buffer texture/sampler binding；
- motion vectors；
- MRT/G-buffer outputs。

## Metal 编译

离线检查：

```bash
xcrun -sdk macosx metal -c shader.metal -o shader.air
```

运行时使用：

```objc
id<MTL4Compiler> compiler;
MTL4LibraryDescriptor* descriptor;
descriptor.source = source;
id<MTLLibrary> library =
    [compiler newLibraryWithDescriptor:descriptor error:&error];
```

实际 selector 和属性必须以当前 SDK 头文件为准。

## Binding 约定

```text
buffer(20)  push constants
buffer(21)  per-view descriptor set
buffer(22)  per-renderable descriptor set
buffer(23)  per-material descriptor set
buffer(25)  dynamic offsets
```

Material UBO 使用动态偏移时，shader 必须通过对应的
`spvDynamicOffsets[index]` 计算实际地址。
