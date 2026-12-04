# VisionRuntime Architecture

VisionRuntime is a C++20 SDK for industrial vision applications on Windows and
x86_64 Linux. It separates image acquisition, processing, model execution, and
scheduling so applications can reuse the same public API across deployments.

## System Layers

| Layer | Responsibility |
| --- | --- |
| Runtime | Frames, tensors, cameras, pipelines, inference plugins, executors, and session lifecycle |
| Service | Profile-driven assembly and application-facing commands, parameters, and State |
| Shell | Qt Quick runtime UI over Service and product-defined endpoints |
| Designer | Profile/UI editing, contract-based bindings, and product-package publication |
| Business application | Algorithms, result types, device protocols, workpiece correlation, and actuation |

Runtime and Service do not depend on Qt. Designer does not execute business
algorithms or compile C++; product-specific CLI and Shell hosts can link the
same business library. UI preview is a simulation, not runtime validation.

## Processing Flow

```text
IFrameSource
    -> Frame / PipelinePacket
    -> RuntimeSession / FrameExecutor
    -> IPipelineExecutor
    -> Pipeline
    -> typed result / future / callback

Model pipeline:
    IPreprocessor -> TensorMap -> IInferenceBackend
        -> TensorMap -> IPostprocessor<ResultType>

OpenCV pipeline:
    IOpenCvAlgorithm<ResultType> -> typed result
```

`IVisionPipeline<ResultType>::run()` defines synchronous processing.
Executors add asynchronous submission and scheduling without interpreting
model or algorithm semantics. Staged pipelines additionally expose preprocessing,
inference, and postprocessing so different frames can overlap across stages.
Pure OpenCV algorithms do not masquerade as inference backends.

## Runtime Module Boundaries

| Module | Responsibility |
| --- | --- |
| `common`, `core` | Bounded containers, `Status`/`Result<T>`, devices, buffers, and tensors |
| `vision` | Move-only frames, acquisition metadata, transforms, and vision result types |
| `camera` | `IFrameSource`, source factories, device control, and SDK adapters |
| `preprocess`, `postprocess` | Composable processing and conversion to typed results |
| `backends` | Vendor-neutral model execution through C ABI plugins |
| `pipeline` | Type-safe synchronous and staged processing contracts |
| `executor`, `runtime` | Bounded scheduling, acquisition orchestration, and session ownership |
| `graph` | Explicit typed DAG construction and node-level execution |
| `config` | Model/deployment loading, validation, and strong configuration types |
| `logs`, `benchmark` | Error context, stage/node timings, and aggregate performance metrics |

Dependencies point toward shared data types and interfaces:

- `core` depends on `common`, not visual algorithms, OpenCV, or vendor SDKs.
- `vision` does not own threads or depend on inference SDKs.
- Vendor objects stay inside camera adapters or backend plugins.
- Pipelines do not depend on cameras; any `IFrameSource` can supply frames.
- Executors do not select algorithms, and configuration does not process frames.
- GUI layers depend on public APIs; the core never depends on GUI code.

Custom preprocessing, postprocessing, and OpenCV algorithms implement C++
interfaces and compile with the application. The backend plugin ABI is a separate
integration boundary, not a general-purpose DLL ABI for all extension types.

## Execution and Ownership

| Strategy | Scheduling model |
| --- | --- |
| `serial` | One worker runs each complete pipeline |
| `pipelineParallel` | Dedicated preprocess, inference, and postprocess workers |
| `taskParallel` | A fixed worker pool, with a separately constructed pipeline per worker |
| Batch | Per-frame preprocessing/postprocessing with combined model inference and timeout flushing |
| Graph | Bounded workers execute ready DAG nodes through explicit C++ graph APIs |

Queues and in-flight limits bound accepted work and propagate backpressure.
Submission can block or return `QueueFull` according to configuration; accepted
tasks are not discarded merely because an internal queue is full. Results are
delivered in submission order, with callbacks outside processing workers.
Graph execution is not automatically enabled by a product profile; see
[DAG architecture](dagArchitecture.md).

Frames and pipeline packets are move-only. Shared buffer leases keep memory
valid across asynchronous stages and return pool or SDK buffers after the last
view is released. A zero-copy crop retains its source lease; copying into a
business buffer allows earlier camera-buffer release.

Sessions and sources are single-use. The lifecycle is `start()`,
`requestStop()`, then `wait()` from an external control thread. Graceful stop
drains accepted work; immediate stop requests cancellation without preempting
vendor calls. Callbacks must not wait on their own executor. There is no forced
thread termination or guaranteed shutdown timeout.

Failures use `Status`/`Result<T>`; pipeline and callback exceptions are contained
at thread boundaries. Business-owned workers and device actions remain the
application's lifecycle responsibility.

## Configuration and Deployment

- **Build time:** CMake selects camera support (`NONE` or `HIK_MVS`) and the
  backend plugins to deliver. Vendor dependencies stay behind their targets.
- **Model package:** `manifest.json` describes ports and model semantics;
  `artifacts/` contains deployable model files using package-relative paths.
- **Runtime:** Deployment selects a plugin directory, backend ID, device, and
  executor policy. Exactly one matching artifact is required; there is no
  automatic backend or device fallback.
- **Development tools:** Model conversion runs outside the deployed Runtime.
  Target applications do not require Python or the training environment.

OpenVINO and TensorRT plugins are available; ONNX Runtime is not implemented.
The built-in anomaly path consumes Float32 NCHW input and thresholds a scalar
score. Heatmap/region processing, backend request pools, and broader built-in
task presets are not implied by the interfaces.

See [backend integration](backendPlugins.md),
[package expectations](clickToRunPackagePlan.md), and the
[README](../README.md) for integration, build commands, and release gates.
Hardware accuracy, throughput, stability, and clean-target deployment require
product-specific acceptance; passing software tests alone is insufficient.
