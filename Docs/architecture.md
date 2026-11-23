# VisionRuntime 架构设计

## 1. 项目目标

VisionRuntime 是一个面向工业视觉模型部署的 C++20 SDK。模型训练人员提供 ONNX 模型、模型元数据，并使用框架内置或自定义的前后处理节点组合推理流水线；业务软件通过同步或异步 API 执行分类、检测、异常检测、OCR 和关键点等任务。

首要目标：

- 在 CMake 配置期显式绑定相机 SDK 并生成构建 Profile；推理后端作为独立插件按需构建，由 deployment 在运行时显式选择已交付插件。
- 使用一套后端无关 API 支持 OpenVINO、TensorRT、ONNX Runtime 及 NPU 后端；首个平台族为 OpenVINO Intel，覆盖 CPU、GPU 和 NPU。
- 首个相机 SDK 为海康机器人 MVS；具体相机型号、序列号、曝光和触发参数仍在运行时配置并按编译期能力约束校验。
- 前后处理可组合、可替换，并允许业务工程通过 C++ 实现自定义节点。
- 在线运行采用单通道分阶段异步流水线，具备有界队列、异步回调、有序交付、错误传播和分阶段性能统计。
- 公共接口保持清晰、强类型；当前提供 CPU 图像池化和阶段间零拷贝移交，并为后续动态批处理、设备内存及跨设备零拷贝保留扩展空间。

首版约束：Windows（MSVC 或 MinGW-w64）、x86_64 Linux、C++20、CMake、静态库优先、固定 NCHW、batch 1、CPU 前后处理。首个纵向功能先完成 OpenVINO CPU 异常检测，再沿用同一 OpenVINO 平台族打通 Intel NPU，模型输出异常分数和热力图。

## 2. 总体数据流

```text
FileSource / Camera Adapter
	|
	v  Frame（图像语义）
	|
	v
RuntimeSession / FrameExecutor -- 全局生命周期、停止条件、采集统计
	|
	v  PipelinePacket
	|
	v
IPipelineExecutor -- 可替换提交边界
	|
	v
Serial / Parallel PipelineExecutor -- 有界队列、任务 ID、future、回调
	|
	v
Preprocess Thread  -- resize、颜色转换、归一化、layout 转换
	|
	v  有界 SPSC 队列
Inference Thread  -- ORT / OpenVINO / TensorRT
	|
	v  有界 SPSC 队列
Postprocess Thread -- 阈值、坐标还原、热力图、区域提取
	|
	v  有界 SPSC 队列
CompletionDispatcher -- future 就绪、业务回调
	|
	v
VisionResult  -- Classification / Detection / Anomaly / OCR / Keypoint
```

框架同时提供同步 `run()` 和异步 `submit()`。同步执行定义基础语义；异步执行器只负责调度，不理解模型和算法。首版只有一个执行通道，各阶段各有一个专属线程，阶段间使用 FIFO 的有界 SPSC 队列，因此任务天然按提交顺序交付。

## 3. 目录和模块职责

```text
Runtime/
├─ benchmark/        # Pipeline 分阶段计时装饰器和指标结构
├─ include/
│  ├─ common/        # 无业务语义的并发容器等底层设施
│  ├─ core/          # 无视觉业务语义的基础类型
│  ├─ vision/        # 图像、几何、变换上下文和标准结果
│  ├─ preprocess/    # 前处理节点接口与内置节点
│  ├─ backends/      # 统一后端接口及各后端声明
│  ├─ postprocess/   # 后处理节点接口与标准任务实现
│  ├─ pipeline/      # 线性流水线、构建器和运行时门面
│  ├─ executor/      # 任务调度、线程和执行器接口
│  ├─ graph/         # 类型化 DAG 定义、计算绑定与节点级执行器
│  ├─ config/        # 模型清单、部署配置、校验和对象构造
│  ├─ runtime/       # RuntimeFactory 与 RuntimeSession 全局生命周期
│  ├─ camera/        # 文件夹图像源、图像源抽象及海康 MVS 适配器
│  ├─ logs/          # 日志接口和运行指标
│  └─ gui/           # 预留，不属于首版核心 SDK
├─ src/              # 对应模块的非公开实现
├─ tests/            # 单元、契约、集成和稳定性测试
└─ tools/            # 模型检查、缓存预编译和 benchmark

Samples/
└─ anomalyDirectory/ # 独立消费者工程，模拟 Thirdparty/VisionRuntime 接入
```

框架作为顶层项目配置时构建自身测试和工具；作为业务工程的 `Thirdparty/VisionRuntime` 子目录引入时只提供 Runtime targets 与 `vision_target_runtime()`，不会把框架测试、工具或示例加入消费者构建图。Runtime 的公开 C++20 要求通过 target usage requirements 自动传播，业务工程无需重复设置语言标准。

### 3.1 core

`core` 位于 `common` 之上，只提供通用基础能力：

- `Status`、错误码和 `Result<T>`。
- `TensorBuffer` 描述底层存储的地址、容量、设备、内存类型、可写性和共享生命周期。
- `TensorBufferPool` 提供线程安全的固定容量可复用缓冲区；最后一个视图释放后槽位自动归还。
- `Tensor` 是 `TensorBuffer` 上的类型化多维视图，支持 shape、byte stride、offset、连续性和 subview。
- CPU/CUDA 等 `Device` 描述。
- `CompletionDispatcher<ResultType>` 使用固定容量 SPSC 队列和独立消费线程，按 FIFO 设置任务结果并触发回调。
- 公共导出宏和基础类型。

`common` 位于 `core` 下方，当前提供 `BoundedBlockingQueue<T>`：固定容量 SPSC 环形队列，数据路径使用 acquire/release 原子操作，阻塞等待使用 C++20 `atomic::wait/notify`。生产者写入的 tail 与消费者写入的 head 分别占用 64 字节缓存行，避免伪共享。该队列只允许一个生产者和一个消费者，不能用于多业务线程并发提交的入口队列。

`core` 只依赖 `common`，不依赖 OpenCV、推理 SDK、配置解析器或执行器。

### 3.2 vision

`vision` 表达视觉领域数据：

- `Frame`：`TensorBuffer` 上的 move-only 图像视图，包含宽高、像素格式、行步长和采集元数据。
- `FrameMetadata`：序列号、采集时间和可选硬件时间戳。
- `TransformContext`：原图尺寸、网络尺寸、缩放、裁剪和填充信息。
- 已实现 `AnomalyResult`；分类、检测、OCR、关键点及 `VisionResult` 标准结果扩展仍属规划，不能把占位头文件视为已实现。

`TransformContext` 值类型随前处理结果传递；检测框、关键点和热力图映射回原图的完整实现仍待补全，见 [TODO](../todo.md)。

### 3.3 preprocess

前处理模块把 `Frame` 转换为后端可消费的 `TensorMap`。`PreprocessBuilder::start<Frame>()` 使用类型状态组合配置描述，构建完成后仍以 `IPreprocessor` 接入 Pipeline；节点在同一前处理线程中顺序运行，不为每个节点创建线程。每次执行产生 `PreparedInput`，其中同时包含张量和 `TransformContext`。配置描述在 `then()` 中保持链式表达，参数校验和资源创建错误由 `build()` 统一返回。

当前已实现的节点链为：

```text
Camera Frame
	-> Resize
	   short-side resize，写入池化 8-bit Frame
	-> CenterCrop
	   在 Resize Frame 上建立零拷贝视图
	-> ToTensor
	   Gray/BGR/BGRA to RGB + Float32 NCHW
	   直接写入 TensorBufferPool 槽位并释放工作 Frame
	-> Normalize
	   在同一 Tensor 上原地执行 scale / mean / standard deviation
```

`Resize` 为中间 Frame 使用独立 BufferPool，默认限制输出长边不超过 4096；`CenterCrop` 共享 Resize Buffer，不再次复制图像。`ToTensor` 是 Frame 到 Tensor 的唯一物化边界：它申请最终张量 Buffer，并直接写入目标 NCHW 平面，不执行 resize 或 crop。`Normalize` 自动继承当前张量名，只修改已有 Tensor，不改变其 Buffer lease。所有构建期操作实现统一的 `PreprocessNode` 协议，Builder 的泛型 `then()` 不依赖具体节点类型，因此新增节点无需修改 Builder。

节点通过 `CameraFrame`、`Tensor` 类型状态声明输入输出，并通过 `materializes` 标记物化边界。Builder 在编译期保证：

- 归一化节点不能出现在图像物化之前。
- 一条链必须经过物化后才能 `build()`。
- 一条链最多包含一个物化节点，第二个物化节点无法通过 `then()` 约束。

当前 Frame 节点支持保持宽高比的短边缩放和中心裁剪；缩小时使用抗锯齿双线性采样并输出 8-bit Frame，裁剪通过共享 Buffer 视图完成。`ToTensor` 支持 Gray8/Bgr8/Bgra8 到 RGB、Float32 NCHW，随后可执行逐通道归一化。letterbox、任意区域裁剪、灰度化与二值化节点尚未实现。

自定义前处理通过实现 `IPreprocessor` 随业务程序一起编译，不在首版提供运行时 DLL ABI。

### 3.4 backends

`IInferenceBackend` 只抽象已经由插件创建完成的模型执行：

```text
infer(TensorMap) -> TensorMap
```

`PluginInferenceBackend` 是核心侧唯一厂商无关实现：deployment 解析插件路径，模型包解析唯一 artifact，核心通过稳定 C ABI 创建 opaque backend handle。`ModelPackage` 和 deployment 完成模型制品、backend id、device 与端口名的校验；插件内部再按自身 contract 准备模型，不要求所有后端直接消费 ONNX：OpenVINO 接收 IR 或 ONNX，TensorRT 接收预构建 Engine。

- ONNX Runtime 后端尚未实现；直接创建 Session 是后续目标。
- OpenVINO 从模型包中的 IR 读取模型，并通过 C++ Runtime 编译到所选 Intel CPU、GPU 或 NPU；也可导入兼容环境预编译的制品。
- TensorRT 首版加载 Engine；ONNX Parser、Builder 与缓存工具属于后续增量。

当前 OpenVINO 插件使用厂商 C API 隔离其实现细节，并作为 `vision-backend-openvino` 独立 shared library 构建。它接收单个连续 host Float32 Tensor，通过一个同步 `InferRequest` 执行单输入、单输出模型，并将 Float32 输出写入核心分配的输出 Tensor。多输入、多输出、非 Float32、请求池和缓存生命周期仍属于后续增量。

TensorRT 插件作为 `vision-backend-tensorrt` 独立 shared library 构建。它通过 TensorRT 10 name-based API 加载 Engine，支持选择 optimization profile，并在每次推理时设置动态输入 shape、解析动态输出 shape、复用 CUDA device buffer，通过单一 stream 执行 H2D、`enqueueV3` 和 D2H。首版限制为单输入、单输出和 Float32；Engine 必须与目标 GPU、TensorRT 和 CUDA 环境兼容。

后端专用对象只能出现在各自插件实现中，不进入 `core`、`vision` 或公共 Pipeline API。推理后端由 deployment 中的插件目录、backend id 和 device 在运行时唯一确定；模型包声明候选制品，运行时只接受恰好一个匹配制品，不进行静默回退。平台描述文件声明支持的设备类型、精度、动态 shape 和内存能力，Pipeline 与模型清单据此尽早拒绝不兼容组合。

纯 OpenCV 算法不实现 `IInferenceBackend`，避免把图像和强类型结果伪装成模型张量。它通过 `IOpenCvAlgorithm<ResultType>` 接入独立的 `OpenCvPipeline<ResultType>`。

以下模型准备与缓存策略仍是规划，当前 `DeploymentConfig` 尚未提供这些选项：

- `BuildIfMissing`：目标机使用已发行的后端 C++ Runtime 首次编译 IR 并写入缓存；不依赖 Python 或 `vision-modelc`。
- `CacheOnly`：生产环境只加载预构建缓存，缓存缺失即报错。

缓存键至少包含模型制品 SHA-256、后端及版本、驱动、设备信息、精度和构建参数。预编译制品只能在 manifest 与目标环境兼容时导入。

### 3.5 postprocess

后处理模块把原始 `TensorMap` 转换为标准强类型结果。异常 preset 要求模型直接输出 Float32 scalar `[1]` 图像级 score；`AnomalyThresholdPostprocessor` 读取该标量并按可配置阈值生成 `AnomalyResult`。

当前 preset 不执行 memory bank 最近邻检索，不保留 patch 距离图；热力图缩放、坐标反向映射和缺陷区域提取尚未实现，随后再增加分类和检测。

自定义任务可以实现 `IPostprocessor<ResultType>`，也可以直接取得原始 `TensorMap`。

### 3.6 pipeline

`IVisionPipeline<ResultType>` 是同步视觉任务的统一入口：

```text
IVisionPipeline<ResultType>
	|-- ModelPipeline<ResultType>
	|     IPreprocessor -> IInferenceBackend -> IPostprocessor<ResultType>
	|
	`-- OpenCvPipeline<ResultType>
				IOpenCvAlgorithm<ResultType>
```

`ModelPipelineBuilder` 和 `OpenCvPipelineBuilder` 负责类型正确的组装。模型路径使用 `TensorMap` 作为前处理、推理和后处理之间的数据契约；OpenCV 路径直接读取 `PipelinePacket` 并返回强类型结果。

默认线性 Pipeline 不负责 DAG 或多模型调度，也不提供后端热替换或自动择优；推理后端通过稳定 C ABI 插件加载，避免把图调度和厂商对象引入公共 Pipeline。

独立 `graph` 模块已提供类型化图定义、计算绑定、条件节点、终态归并和有界多 worker 执行。`RuntimeFactory::createGraphExecutor` / `createGraphRuntime` 是显式 C++ 入口；现有 Pipeline/Executor 策略与 profile 组装不变，不自动启用多模型或 A77 执行路径。实现边界与真实业务验收见 [DAG 架构](dagArchitecture.md)；拓扑及通用执行测试通过不代表 A77 检测或性能验收通过。

Pipeline 使用 move-only `PipelinePacket` 在线性阶段间移交图像，不允许隐式复制 `Frame`。图像缓冲采用两段生命周期：

```text
Camera Frame
	-> crop/copy 完成
	-> 释放相机池槽位

Business Frame
	-> inference / postprocess / heatmap render
	-> 释放业务池槽位
```

默认所有权策略为：

- 相机 Frame 在 `AfterImagePreparation` 释放。
- 裁剪图、复制图或业务显示图在 `AfterPostprocess` 释放。

`PipelinePacket::setPayload(value)` 可为每次调用携带一个业务对象，例如工件编号和检测参数；再次设置会替换原对象。后续阶段可用 `payload<T>()` 获取只读指针，未设置或类型不匹配时返回 `nullptr`。payload 随 Packet 移动，并显式清空源 Packet 的 payload；图像准备阶段释放 Frame 不会清除 payload，`finishPostprocess()` 则同时释放图像并重置 payload。未调用 finish 时，Packet 销毁也会释放 payload。payload 不会自动进入最终结果，类型必须可复制；返回的指针不能在 payload 替换、finish、Packet 移动或销毁后继续使用。

在当前节点链中，`ToTensorNode` 写完最终池化 Tensor 后调用 `completeImagePreparation()` 并释放工作 Frame，因此后续 `NormalizeNode` 不再持有中间图像 Buffer。Tensor 自身持有张量池 lease，直到推理阶段不再引用该 Tensor 时自动归还槽位。

`BusinessFramePool` 按固定宽高、像素格式和 row stride 预分配业务图像。前处理直接写入取得的业务 Frame，随后同一地址通过 move 传递到推理和后处理，避免阶段间再次复制。

如果业务图只是相机 Buffer 上的零拷贝裁剪视图，它仍持有相机 lease，相机槽位会延长到业务图释放；需要在图像准备后立即归还相机槽位时，必须将裁剪结果写入独立业务池。

### 3.7 executor

Executor 在 Pipeline 之上提供在线调度：

当前调度层：

- `RuntimeSession<ResultType>` 是 `RuntimeFactory` 返回的整次运行门面，统一提供 `start()`、非阻塞 `requestStop()` 和同步 `wait()`，业务代码不需要持有具体 Executor。
- `FrameExecutor<ResultType>` 只拥有 `IFrameSource` 和注入的 `IPipelineExecutor<ResultType>`，负责帧数/时长停止条件、源错误策略与运行统计，不包含 Pipeline 构造和队列配置。
- `IPipelineExecutor<ResultType>` 统一 `submit()`、`requestStop()` 与 `wait()`；`SerialPipelineExecutor` 使用单执行线程按 FIFO 调用整体 `run()`。
- `ParallelPipelineExecutor` 依赖 `IStagedVisionPipeline<ResultType>`，preprocess、inference 和 postprocess 各由一个专属线程执行，不同任务可以在不同阶段重叠。
- `TaskParallelPipelineExecutor` 是独立的整图并发策略：固定 W 个 worker，各自独占由 `PipelineFactory<ResultType>` 创建的 Pipeline，按整体 `run()` 处理不同图像；不要求 staged contract，也不自动叠加阶段并行。
- `graph::GraphExecutor` 实现同一提交接口，但直接调度图内就绪节点，不外套 taskParallel。worker 在锁外运行计算、锁内发布结果并推进依赖；独立交付线程按图片提交顺序发布计时、future 和 callback。`maxInFlight` 覆盖直到 callback 返回的所有已接收图片。
- `ExecutorTask<ResultType>` 集中管理 task ID、PipelinePacket、取消状态、future 和 callback；串行与并行执行器不重复实现任务状态机。
- `submit()` 支持多业务线程并发调用；固定容量入口队列满时返回 `QueueFull`。
- `TaskHandle` 提供 task ID、任务状态、shared future 和取消请求。
- 独立完成线程设置 future 并触发回调；Pipeline 与回调异常均不会逃出线程入口。
- 平滑停止排空已接受任务；立即停止标记正在运行和排队任务为取消，并保持提交顺序完成。执行中的 Pipeline 调用不被抢占。
- `submit()` 可以由多个业务线程并发调用，因此入口使用线程安全的固定容量有界提交队列，不假定单生产者。
- 并行执行器的 preprocess→inference、inference→postprocess、postprocess→completion 三条边均为固定容量 FIFO SPSC 环形队列；队列满时阻塞生产阶段，使慢推理或慢回调的背压逐级传到入口。
- 只有 `submit()` 在入口容量不足时返回 `QueueFull`；已经接受的任务不得因中间队列满载而丢失。
- `TaskHandle` 持有 future、任务状态和 task ID。
- `CompletionDispatcher` 在独立线程完成 future 并触发业务回调，业务回调不占用流水线阶段线程。
- 单通道各阶段保持 FIFO，结果严格按提交顺序交付；首版不提供完成即交付模式。
- `TimedPipeline` 记录 pre、infer、post、stage、wait 和端到端 latency，并在批次结束时输出 wall-clock 总耗时、FPS 及每帧 stage 总执行时间的 P50/P95/P99。
- 平滑停止拒绝新任务并排空已接受任务；立即停止取消所有未开始任务，正在执行的阶段允许完成后停止向下游交付。
- 未开始任务可以取消；执行中的任务只记录取消请求，不抢占后端调用，并在安全边界停止后续阶段或结果交付。
- 阶段函数和业务回调产生的异常必须转换为失败状态，不能逃出线程入口。
- 所有工作线程和用户 callback 只能请求停止；只有外部控制线程调用 `wait()` 并按 Source、Executor 内部阶段、CompletionDispatcher、Timer 的所有权层级回收线程。
- 框架不提供 shutdown timeout、线程强杀或进程终止。不可取消的第三方调用或永久阻塞 callback 会使 `wait()` 与析构持续阻塞，最终强制退出由应用或操作系统负责。

`IVisionPipeline` 保留整体 `run()` contract；可阶段化的模型 Pipeline 额外实现 `IStagedVisionPipeline`。`RuntimeFactory` 在选择阶段并行策略时验证该 contract，不识别具体 Pipeline 类型；OpenCV 单阶段 Pipeline 配置阶段并行策略时返回配置错误。工厂通过 `createRuntime()` 组合 source、pipeline、部署策略和帧执行选项，通过 `createExecutor()` 保留只构造调度层的高级入口，通过 `createBatchExecutor()` 构造批量推理执行器。

`taskParallel` 使用工厂重载 `createExecutor<ResultType>(factory, config)` /
`createRuntime<ResultType>(source, factory, config, options)`，其中 factory 返回
`Result<unique_ptr<IVisionPipeline<ResultType>>>`；传入单实例时明确拒绝，不隐式共享。
现有单实例入口继续处理 `serial` / `pipelineParallel`。所有 W 个实例在启动线程前完成构造，
任一失败均释放已构建实例并返回错误；模型、设备缓冲和算法工作区默认不共享。

整图并发有两个边界：`queueCapacity` 限制等待 worker 的任务，
`maxInFlight` 限制从接受到 callback 返回的全部任务；`workerCount` 默认 1，
`maxInFlight` 默认 16，要求正数且 `maxInFlight >= workerCount`。
执行器预分配 `maxInFlight` 个稳定槽位，多 worker 在互斥保护下发布完成结果，
单交付线程按提交顺序设置 future 并调用 callback。后完成任务不会因重排缓存而无限增长，
慢首帧和慢 callback 都会产生背压；外部长期持有的 future/result 与实例工作内存不在任务数边界内。
已有 SPSC CompletionDispatcher 不变，不被多 worker 并发写入。
立即停止标记等待、运行和待交付任务取消；不抢占第三方调用。
平滑停止排空已接受任务，每个 Pipeline 的 `finishBatch()` 在交付线程退出后只调用一次。
future 在 callback 前就绪，但容量在 callback 返回后归还；callback 不得等待同执行器任务或调用
`wait()`，满载时从 callback 重入阻塞提交会明确返回 InvalidState。
工件头/中/尾关联和完整性聚合仍属于业务层，不作为 Runtime 图像执行器的内置语义。

### 3.7.1 多相机批量推理

同模型多相机场景由 `MultiCameraSession<ResultType>` 与 `BatchPipelineExecutor<ResultType>` 协作提供：

- `MultiCameraSession` 统一管理 N 个 `IFrameSource`，统一 `start()/requestStop()/wait()`；每个 source 按下标获得稳定 `sourceId`，帧提交前被烙印到 `PipelinePacket::sourceId()`，汇总 received/submitted/completed/failed/dropped 及 per-source 统计；任一 source 启动失败回滚已启动 source。
- `BatchPipelineExecutor` 复用 `IStagedVisionPipeline` 的 preprocess/postprocess 阶段逐帧执行，推理阶段通过 `IStagedVisionPipeline::inferBatch` 一次处理整批：拼接/单次后端推理/切片由管线实现（`Pipeline::inferBatch`，共享 helpers 在 `pipeline/batchTensors.hpp`），执行器只负责凑批与超时 flush，不直接接触后端；`TimedPipeline::inferBatch` 将整批 wall time 全额记入每个成员的 inference 耗时（latency 口径），吞吐由 `BatchPerformance` 报告。
- batch 成员 i 恒对应提交任务 i（FIFO），`TaskHandle`/future/callback 语义与单帧执行器一致；业务侧用提交回调闭包携带相机标识。
- 聚合触发策略：凑满 `BatchInferenceOptions::maxBatchSize` 立即推理；`flushTimeout` 超时强制按当前数量推理（动态 batch，无零填充）；平滑停止排空已接受帧。
- 后端契约：OpenVINO 插件 options JSON 设 `"dynamicBatch": true` 时在编译前将输入 batch 维 reshape 为动态；TensorRT 插件要求 engine 的 optimization profile maxBatch 覆盖配置值，create 时以 `"maxBatchSize"` 校验。注意 `dynamicBatch` reshape 只改输入端口：模型内部若有写死 batch=1 的 Reshape pattern（如部分 PatchCore 导出），推理时会因形状冲突失败；此类模型需在导出时直接生成动态 batch 维的 IR（参考 `Tools/createBatchBenchModel.py`）。
- 单模型仅加载一次；预处理仍为逐帧 CPU 链，batch 内推理串行（单 InferRequest/单 context），不提供 request pool。

提交异步任务时通过 move-only `Frame` 明确移交图像。底层 `TensorBuffer` 使用 lease 保证异步阶段访问期间内存有效；最后一个 Frame/Tensor 视图释放时自动归还所属池。`PipelineOwnershipOptions` 可分别配置相机帧和业务帧的释放阶段。

该设计以稳定、可预测的资源占用为首版目标。多相机批量推理已实现后，若性能数据证明仍需扩展，后续方向是后端 request pool / 多 context 并发、以及有序重排与完成即交付策略。

### 3.8 config

配置模块只负责加载、校验并生成强类型配置，不参与单帧推理：

- `ModelManifest` 描述模型输入输出语义、前后处理参数和资源文件。
- `DeploymentConfig` 选择已交付插件的目录、backend ID、设备和执行器配置，不能改变编译期相机 SDK；不再绑定推理平台族。
- `ExecutorConfig` 描述 serial、pipelineParallel 或 taskParallel 策略、入口满载策略、容量、worker 和 deadline 等配置；DAG 使用独立显式 C++ 入口。
- `ConfigLoader` 在创建 Runtime 前执行字段、类型、范围和版本校验；正式版本化 JSON Schema 仍待补全，精度/缓存准备策略也尚未进入 `DeploymentConfig`。
- `config::ConfigLoader` 解析 JSON；`runtime::RuntimeFactory` 根据强类型配置选择具体 `IPipelineExecutor`，并将帧源与执行器组装为 `RuntimeSession`。

模型语义与机器部署策略分离。模型包可以携带多个目标制品，但运行时只接受与显式选择的 backend ID 匹配的唯一制品，不自动回退。

### 3.9 camera

`IFrameSource` 是 Runtime 唯一可见的帧输入抽象，统一开始、停止、等待、运行状态和 `FrameSourceInfo`。Source 为单次启动对象：首次成功 `start()` 后不允许再次启动；`requestStop()` 非阻塞、线程安全且幂等，`wait()` 幂等并保证返回后不再开始回调。图像源内部操作 `TensorBuffer`，但公共边界始终交付包含宽高、像素格式、row stride 和采集元数据的 `Frame`；前处理再把 `Frame` 转换为模型所需的 `Tensor`。

`FrameSourceConfig` 是互斥的 `variant`，包含目录、连续相机和定时软件触发三种配置，避免 `type + optional` 形成非法参数组合。`FrameSourceFactory` 校验策略参数并组装实现，业务只接收 `unique_ptr<IFrameSource>`。默认 `NONE` Profile 对相机配置返回 `Unsupported`；`HIK_MVS` Profile 在 Factory 内创建海康设备。`<camera>` 聚合头只导出配置、Factory、相机值类型和 `IFrameSource`，具体 Source、`ICameraDevice`、Buffer Pool 与厂商适配器必须显式包含高级扩展头。

`FileSource` 是基于文件夹的异步图像序列源：

- `create()` 校验目录并一次性枚举文件；扩展名匹配不区分大小写，支持普通或递归扫描。
- 默认识别 BMP、JPEG、PNG 和 TIFF，也允许通过 `FileSourceOptions::extensions` 指定其他 OpenCV 可解码格式。
- 文件按字典序或最后修改时间排序，可配置循环播放与帧间隔。
- `start()` 创建工作线程，依次解码文件并通过 `FrameCallback` 移交 `Result<Frame>`；单个文件解码失败时回调错误，后续文件继续处理。
- 解码结果支持 Gray8、Gray16、Float32Gray、BGR8 和 BGRA8。`TensorBuffer` 共享持有 `cv::Mat` 的生命周期，创建 `Frame` 时不再复制像素数据。
- 文件帧的 `sequenceNumber` 从零递增，`capturedAt` 记录实际解码交付时间。`requestStop()` 只请求停止并唤醒帧间隔等待，`wait()` 由外部控制线程调用并回收工作线程。

OpenCV 仅存在于 `FileSource` 的 `.cpp` 实现和私有链接依赖中，不泄漏到 `IFrameSource`、`Frame`、`TensorBuffer` 等公共 API。当前从源码最小构建 `core`、`imgproc` 和 `imgcodecs` 模块，并关闭 FileSource 不需要的 ADE、FFmpeg、GStreamer 和 IPP。

`FrameBufferPool` 为需要 Runtime 自有内存的实时采集提供固定容量槽位，并复用 `core::TensorBufferPool` 的 lease 归还机制。厂商 SDK 自有 Buffer 不进入该池：适配器通过 `TensorBuffer::share()` 包装厂商 lease，最后一个 Frame/Buffer 视图释放时归还 SDK Buffer。视频文件源尚未实现，应与目录 `FileSource` 分开建模，避免混合有限图像序列和连续媒体流语义。

`ICameraDevice` 与 `IFrameSource` 相互独立，负责软件触发、运行时曝光/增益调参、设备信息、能力、输出规格和底层取流生命周期；曝光、增益、触发等相机语义不污染文件或视频帧源。运行时调参可在启动前或采集中调用，不支持调参的设备继承默认 `Unsupported` 实现。公共相机配置只使用 Runtime 类型，厂商句柄、错误码、像素枚举和 GenICam 节点字符串只存在于适配器实现。

`ContinuousCameraSource` 持有通用 `ICameraDevice`，以 Continuous 模式启动并把可选 `frameRate` 原子传给设备；该值是设备真实采集帧率。`TimedTriggerSource` 以 SoftwareTrigger 模式启动设备并由独立调度线程立即触发首帧。下一次触发不得早于上一成功帧到达时刻加 `triggerInterval`，回调耗时计入间隔，但调度仍等待回调返回；任意时刻最多一个 trigger 在途。`responseTimeout`、触发失败或设备错误只交付一次终止错误并停止，设备错误在响应等待、回调后及 interval 期间都不能丢弃。

`HikrobotMvsCameraDevice` 是首个工业相机设备适配器，当前实现：

- 枚举 GigE 与 USB 设备，单设备时允许自动选择，多设备时要求序列号。
- 支持连续采集和软件触发；硬件触发、热插拔和断线重连尚未实现。
- 支持运行时调参：`setExposureMicroseconds()`/`setGain()` 先关闭对应 Auto 模式再写 MVS 浮点节点，可在启动前或采集中调用；非法取值返回 `InvalidArgument`。
- 专用取流线程使用有限超时调用 `MV_CC_GetImageBuffer`，停止请求不会永久阻塞在 SDK 内部。
- 使用共享 `FrameLease` 持有完整 `MV_FRAME_OUT` 与设备状态，以只读 Host `TensorBuffer` 零拷贝构造 `Frame`；最后一个视图释放时调用 `MV_CC_FreeImageBuffer`。
- `CameraDeviceOptions::rotation` 在创建设备时固定，Service 和 sample profile 通过 `rotationDegrees` 传递顺时针 0/90/180/270 度；缺省为 0。非零角度只接受 Gray8/RGB8/BGR8，使用 `MV_CC_RotateImage` 写入独立只读 Host Buffer，并在交付前归还原 SDK 帧；90/270 度交换宽高，序号与采集时间保持不变。非法角度或不支持格式显式失败；修改角度必须重建设备，0 度仍使用原零拷贝 lease。
- Device、取流线程和所有 Frame lease 共享持有设备状态，确保所有 SDK Buffer 先归还，最后才执行 `MV_CC_CloseDevice` 与 `MV_CC_DestroyHandle`。
- SDK image node 数量由 `maxFramesInFlight` 控制。节点被在途 Frame 占满时继续等待，不覆盖仍由 Pipeline 使用的图像。
- 首版仅直接映射 Mono8、Mono16、RGB8、BGR8、RGBA8 和 BGRA8。Bayer、YUV、Packed 10/12 bit 等需要转换的格式明确返回 `Unsupported`。
- `sequenceNumber` 将 MVS 32 位帧号按无符号差值扩展为 64 位；`capturedAt` 使用成功取帧时的主机 steady clock。设备时间戳在确认 tick frequency 前不写入 `hardwareTimestamp`。

相机 SDK 由 CMake 配置期选择，首个值为 `HIK_MVS`。Profile 分别描述 SDK Buffer lease 与用户注册 Buffer 能力：MVS 当前支持前者，未发现采集方向的用户 Buffer 注册 API。具体型号、序列号和采集参数保持运行时配置，并在创建适配器时校验。终止后的重连不复用单次设备对象；后续重连策略应持有原始配置，通过 Factory 创建新的 Source 和 Device。

### 3.10 logs

日志模块定义轻量日志门面和指标结构。框架记录后端选择、模型缓存命中、错误上下文以及阶段耗时，但不记录图像数据。具体日志库作为实现细节，避免泄漏到公共 API。

`benchmark::TimedPipeline<ResultType>` 装饰具体 `pipeline::Pipeline<ResultType>`，测量 preprocess、inference、postprocess 的纯执行时间。`stage` 为三阶段执行时间之和，`wait` 为阶段队列等待时间，`latency` 为任务从 preprocess 开始到结果完成的端到端延迟。批次指标记录 wall-clock 总耗时、完成/失败数和 FPS。标准输出使用带阶段名的可读文本，文件输出保持 CSV。

使用 `PreprocessChain` 时，原有计时回调的 `PipelineDurations::nodeTimings` 还会按执行顺序返回每个内部节点的 `index`（从 0 开始）、`name`、`milliseconds` 和 `status`。内置节点使用 `CvResizeNode`、`CvCenterCropNode`、`ToTensorNode`、`NormalizeNode` 名称；自定义 `IPreprocessNode` 无需修改即可计时，默认名为 `CustomNode`，可覆盖 `name() const noexcept` 返回可读名称。同名节点通过序号区分。失败或抛异常的节点也会记录，尚未执行的节点不会生成记录；异常仍由 Pipeline 转换为原有阶段错误。

节点时间仅覆盖各自的 `process()` 调用，不累计前序节点，也不重复加到 `stage`；预处理阶段时间仍包含调度和计时记录开销。记录按每次执行隔离，适用于串行、分阶段和批推理路径；批推理中的节点耗时仍逐帧记录，不按批平均。普通 Pipeline 不启用节点计时。非链式 `IPreprocessor` 保持兼容，默认节点列表为空；若内部也有节点，可覆盖 `processWithTiming()` 并通知传入的 observer。仅暴露 `run()` 的黑盒流水线不会自动获得内部节点明细。

异常检测文本输出追加 `nodes: 0:CvResizeNode=0.123 ms [Ok]; ...`。CSV 保留原有列的顺序，并在末尾追加固定列 `node_timings`，使用同样的文本格式且按 CSV 规则转义；没有节点时该列为空。失败帧也输出一行，`result` 为 `ERROR`，score/threshold 留空，已执行节点及其失败状态仍保留。

也可传入 `unique_ptr<IVisionPipeline<ResultType>>` 包装单体 OpenCV 管线：仅通过 `run()` 执行，整个执行时间记入 `postprocessMilliseconds`，preprocess/inference 为零，不支持分阶段或 batch executor。具名算法内部节点由业务自行计时，例如 `Samples/tubeInspection` 的 `tube.timing`；此计时不包含采集、解码和执行器入口排队。

## 4. 依赖规则

```text
common
	^
core
  ^
  ├── vision
  ├── logs
  └── backends
	^
vision ─┼── preprocess
	├── postprocess
	└── camera

core + vision + preprocess + backends + postprocess
		      ^
		   pipeline
		      ^
	     executor / config
```

约束：

1. `core` 不依赖其他业务模块。
2. `executor` 不理解视觉算法和具体后端。
3. `config` 不参与运行时逐帧处理。
4. `vision` 不管理线程，也不依赖具体推理 SDK。
5. `pipeline` 不依赖相机，相机只是 Frame 的来源之一。
6. GUI 只能依赖公共 Runtime API，核心模块不得依赖 GUI。

## 5. 公共接口草图

```cpp
class IInferenceBackend {
public:
    virtual ~IInferenceBackend() = default;
    virtual Result<TensorMap> infer(const TensorMap&) = 0;
};

class IPipelineExecutor {
public:
	virtual Result<TaskHandle> submit(
		PipelinePacket packet, CompletionCallback callback = {}) = 0;
	virtual void stop(StopMode mode) noexcept = 0;
};
```

所有可能失败的 API 返回 `Result<T>`，异常不跨 SDK 边界传播。错误需要包含稳定错误码、可读消息和可选底层后端上下文。

## 6. 构建 Profile、模型包与转译

### 6.1 编译期相机选择与后端插件

CMake 仍是相机 SDK 的唯一选择入口：

```cmake
vision_add_runtime(inspectionRuntime
	CAMERA HIK_MVS
)
```

配置过程校验相机组合、选择源文件和 imported targets，并生成只包含相机能力的 `buildProfile.hpp`。业务代码不重复声明相机厂商，也不直接包含相机 SDK。

推理后端不再通过推理平台 Profile 编进核心 Runtime。OpenVINO 和 TensorRT 分别由 `VISION_BUILD_OPENVINO_PLUGIN`、`VISION_BUILD_TENSORRT_PLUGIN` 独立构建为 C ABI 插件；`vision_target_runtime(... BACKEND_PLUGINS ...)` 只声明随应用交付的插件集合。运行时由 `deployment.json` 的 `pluginDirectory`、`backend.id` 和 `backend.device` 唯一选择插件，并由模型包选择唯一匹配制品，不进行静默回退。

新增相机时必须提供独立适配器、CMake 依赖目标、能力 Profile 和契约测试；新增后端时必须提供独立插件、ABI contract 测试和部署规则，不使用预处理宏把多家 SDK 分支散布到公共代码。

### 6.2 模型包与运行时缓存

```text
model-package/
├─ manifest.json
├─ artifacts/
│  ├─ model.xml
│  ├─ model.bin
│  └─ model.engine
├─ build-lock.json
└─ resources/
   ├─ labels.json
   └─ dictionary.txt
```

`manifest.json` 定义模型语义、输入输出契约和兼容目标；模型制品必须位于 `artifacts/` 并使用包内相对路径；`build-lock.json` 记录源 ONNX 哈希、转译工具及厂商工具版本。源 ONNX 可选择归档，但不是目标机运行的必需文件。包内只保留发布物；源模型、中间 IR 和构建记录放在包外的 `model-source/` 之类开发目录。样例 `Samples/anomalyDirectory/model` 即按此布局提供 TensorRT Engine 制品。

运行时编译产物不回写模型包，而写入机器本地缓存：

```text
cache/
├─ openvino/<cache-key>/
└─ tensorrt/<cache-key>/model.engine
```

`manifest.json` 跟随模型发布，定义模型语义；`deployment.json` 位于部署环境，定义运行策略。二者均携带 schema version，未知主版本必须拒绝加载。

应用通过 `vision_target_runtime(... BACKEND_PLUGINS ...)` 声明交付的插件集合，再由样例的 `publish` 目标（如 `Samples/anomalyDirectory`）把可执行文件、`plugins/<backend-id>/`、模型包内容（`manifest.json` 与 `artifacts/`）、输入数据和 `deployment.json` 组装为扁平的 `release/` 发布目录，发布根本身即模型包。MSVC 下插件 PDB 输出到独立 `pdb/` 目录、关闭增量链接，发布树只包含运行所需 DLL。发布目录根即运行根：`deployment.json` 中的相对 `pluginDirectory` 按 deployment 文件位置解析，样例的输入目录 `image/` 随包交付。

### 6.3 `vision-modelc`

`vision-modelc` 是独立的 Python 开发工具，不进入 Runtime 安装包。当前基础版本调用 OpenVINO 官方转换 API 生成 `.xml + .bin` IR，校验可选输入输出名，并记录源模型、制品哈希、OpenVINO 版本和端口信息。完整模型包 manifest 校验仍属于后续增量。职责为：

- 校验 ONNX 的输入输出、布局、数据类型、静态 shape 及 manifest 一致性。
- 调用 OpenVINO 官方转换能力生成 IR，而不自行实现模型格式转换。
- 生成 `manifest.json`、`build-lock.json` 和制品哈希，保证转译过程可追溯。
- 可选使用 ONNX Runtime 与目标后端比较基准输入输出。
- 接受训练侧提供的量化 ONNX，但不负责 INT8 校准或量化。

目标机的 `BuildIfMissing` 由 OpenVINO C++ Runtime 执行 `read_model()` 与 `compile_model()`，因此只需携带 OpenVINO Runtime 和所选设备插件，不携带 Python、ONNX 转换器或 `vision-modelc`。`CacheOnly` 使用 `import_model()` 加载兼容环境预编译的制品，缺失或环境不匹配时明确失败。

## 7. 工程和验证策略

- 代码和文件命名遵循 [codingConventions.md](codingConventions.md)：C++ 类型使用 UpperCamelCase，函数、变量和项目文件名使用 lowerCamelCase。
- C++20、CMake、MSVC/MinGW-w64，静态库优先；项目 preset 或独立构建目录固定编译器和构建配置。
- MSVC 目标统一使用动态 CRT（Debug `/MDd`，其他配置 `/MD`），与预编译 Qt 保持一致；源码构建的 OpenCV 设置 `BUILD_WITH_STATIC_CRT=OFF`，GoogleTest 设置 `gtest_force_shared_crt=ON`。静态库链接不等于静态 CRT。
- CMake 配置期选择唯一相机 SDK 并生成相机 BuildProfile；运行时后端只通过 deployment 选择已交付插件，不能绕过该边界。
- 不使用 vcpkg；OpenCV、JSON、日志和测试框架等依赖直接下载到 `Thirdparty/<package>/<version>`。
- OpenVINO、TensorRT、ONNX Runtime 和海康 MVS 通过 CMake imported target 隔离厂商 SDK。
- 异常检测模型包直接提供图像级 score；运行时只保留阈值后处理，不依赖 FAISS/OpenBLAS。
- 单元测试覆盖纯逻辑；所有后端运行同一套 contract tests。
- 生命周期测试覆盖 Block 提交唤醒、回调线程请求停止、平滑排空、立即取消和按所有权顺序 join；`wait()` 返回后汇总数据不再变化。
- 使用 Python 参考结果验证数值正确性，并为浮点误差设定明确容差。
- benchmark 输出各阶段 P50/P95/P99、吞吐、峰值内存和缓存命中情况。
- 稳定性测试覆盖队列满载、坏模型、错误 shape、回调异常、相机断线和长时间运行。

测试范围与结果以当前构建配置的 CTest 注册项和实际运行记录为准，不引用历史测试数量作为当前全量通过证明。真实模型数值、相机采集、长稳与干净目标机部署必须按产品单独验收；目录回放和无硬件单测不替代这些门槛。

## 8. 暂不纳入首版

- 动态高宽。
- GPU 前后处理、跨后端零拷贝和 CUDA stream 编排。
- 后端 request pool / 多 execution context 并发、结果重排和完成即交付。
- 默认产品的多模型 DAG 组装及真实业务接入（独立 C++ 图执行、并行分支和条件节点已实现，见 [DAG 架构](dagArchitecture.md)）。
- 在 Runtime 发行包中携带 Python、模型转换器或 INT8 校准环境。
- 自动后端回退和可视化流程编辑器。

这些能力应在首版接口和性能数据稳定后，根据真实模型接入需求逐项引入。
