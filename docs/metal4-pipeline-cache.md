# Metal4 Pipeline Cache

## 当前状态

shader source 已通过 `MTL4Compiler` 编译 pipeline。稳定的跨启动 archive
缓存接口尚未作为发布功能启用。

## 目标设计

首次运行：

1. 创建 `MTL4CompilerDescriptor`；
2. 挂载 `MTL4PipelineDataSetSerializer`；
3. 编译 render/compute pipeline；
4. 序列化为 `MTL4Archive`。

后续运行：

1. 从设备兼容的 archive 创建 `MTL4Archive`；
2. 通过 `MTL4CompilerTaskOptions.lookupArchives` 提供给 compiler；
3. 使用相同的 function descriptor、attachment 顺序和 pipeline layout。

## 约束

- archive 必须按 Metal device 兼容性隔离；
- shader binding layout 变化必须使缓存失效；
- MRT attachment mapping 变化必须参与缓存 key；
- 不得把 Metal3 pipeline cache API 重新引入 Metal4 路径。
