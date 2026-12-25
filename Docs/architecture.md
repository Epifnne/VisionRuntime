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
    -> runtime::VisionRuntime -> runtime::ISession (StreamSession / InspectionSession)
    -> IPipelineExecutor<Output, Input>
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

## Runtime Layers

| Layer | Responsibility |
| --- | --- |
| `pipeline`, `graph` | `IVisionPipeline<Output, Input>`; strongly typed `NodeGroup`-based `PartPipelineSpec`/`PartPipelineBuilder`; `DetectionContribution` and `PartFrameResult` |
| `executor` | `ExecutionScope`, `IPipelineExecutor<Output, Input>`, `ExecutorRegistry`, and `NodeGroupExecutor` for intra-frame multi-executor graphs |
| `runtime::VisionRuntime` | Long-lived host that creates executors and sessions and keeps warm executors alive across sessions |
| `runtime::ISession` | Single-use lifecycle: `StreamSession<T>` for continuous or per-frame results and `InspectionSession` for correlated multi-camera inspections |

`InspectionSession` delegates grouping to an `IAggregator`.
`SimpleViewAggregator` emits one `ViewDecision` per camera view;
`HierarchicalPartAggregator` reduces item -> part -> workpiece results from
fixed `CaptureSlot`s. Aggregators may add a two-phase cross-frame
`JointComputeTask`: slots are collected first, then the joint computation runs
on an executor before the final result is delivered. `ISession` exposes
`SessionObservers` (frame, source fault, outcome) and `SessionSummary`.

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
  Camera adapter declarations live under `Runtime/include/camera/device`, with
  implementations under `Runtime/src/camera/device`. The legacy MVS header path
  forwards to the new declaration for source compatibility.
- Pipelines do not depend on cameras; any `IFrameSource` can supply frames.
- Executors do not select algorithms, and configuration does not process frames.
- GUI layers depend on public APIs; the core never depends on GUI code.

Custom preprocessing, postprocessing, and OpenCV algorithms implement C++
interfaces and compile with the application. The backend plugin ABI is a separate
integration boundary, not a general-purpose DLL ABI for all extension types.

### Camera acquisition modes

| Mode | Trigger ownership | Frame source behavior |
| --- | --- | --- |
| Continuous | Camera free-run | Passive serialized frame delivery |
| Timed | Native camera timing first; Runtime steady-clock fallback | Reusable capture windows; native frame watchdog or FIFO software-response accounting |
| Software event | Product capture requests | One request at a time with explicit business identity |
| Hardware input | PLC or other external signal | Passive serialized delivery; no software trigger commands |

`TimedTriggerSource` probes native fixed-rate windows for positive periods through
`ICameraDevice::startTimedAcquisition`. A device reporting `Unsupported` during
preparation is retried in software-trigger mode; other errors are propagated.
The default device implementation reports `Unsupported`, so adapters without
native timing retain software triggering. MVS probes acquisition and frame-rate
nodes, validates the requested rate against native limits, and uses camera
acquisition start/stop commands without tearing down leased stream buffers
between windows. Unsupported native rates also select software timing.

C++ callers can set `TimedTriggerSourceOptions::requireWorkpieceIsolation`
to require one isolated native capture window per workpiece. This requires a
positive period. The source calls `ICameraDevice::startIsolatedTimedAcquisition`
and propagates preparation failures without falling back to software timing.
The default is false and preserves the fallback described above.

`CameraCapabilities::supportsWorkpieceIsolation` defaults to false. An adapter
advertising it must drain active reads and frame callbacks on close and discard
stale buffers before reopening. The flag describes the adapter's guarantee
when native preparation succeeds. Individual cameras or rates may still be
unsupported. Isolation ends at callback return. It does not wait for downstream
inference, aggregation or retained frame leases.

Single-receiver adapters can use `CameraReceiveGate` to pause reads, run their
stop command and drain the last delivery. The MVS adapter clears the SDK buffer
and starts exposures before resuming reads on reopen. A callback may call
`requestStop()` even during close, but must not wait for a window transition.

Timed sources capture immediately by default. C++ callers can set
`TimedTriggerSourceOptions::startPaused` to arm without exposures and use
`beginCapture()`/`endCapture()` for repeated workpiece windows. These blocking
controls belong outside frame callbacks; `requestStop()`/`wait()` still shut
down the source permanently. Idle windows have no frame deadline. Software
responses already outstanding at end are delivered and must drain before the
next begin; their response deadlines remain active. Zero periods retain
response-driven software triggering. Service profiles currently expose timing
intervals and timeouts, not capture-window commands or `startPaused`.

Hardware-input profiles use `mode:"hardwareTrigger"`, an input line and an edge;
the factory creates the independent `HardwareTriggerSource`.
`ContinuousCameraSource` exclusively selects camera free-run. Each public source
has its own options and creation validation; both share an internal
`CameraFrameReceiver` for serialized delivery, lifecycle and silence monitoring.
Unsupported hardware-input combinations fail instead of falling back to
free-run. Silence is permitted unless an explicit `noFrameTimeoutMilliseconds`
watchdog is requested. Receiving images alone does not identify missing PLC
pulses or establish workpiece correlation. Software timing is not hard real-time,
and native timing does not guarantee frame delivery latency or sustainable
throughput. Hardware timestamp capture is not currently implemented.
See [source configuration](../Samples/README.md#sources-and-paths).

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

### Event-inspection coordination

Each `InspectionSession` has one coordinator owning inspection/slot state,
absolute deadlines, aggregation and summary snapshots. Sources, executors and
synchronous commands submit bounded MPSC events. Capture requests reserve their
completion capacity before the Source is called; an expired inspection does not
release a still-running task's reservation.

The coordinator alone produces delivery notices, through a bounded outbox and
nonblocking SPSC handoff. The delivery thread invokes final, frame, outcome and
source-fault observers. Slow observers cannot block aggregation or form a cycle
when synchronously calling `beginInspection()`/`requestCapture()`. Admission
includes final results until their observer returns, so a reentrant begin may
explicitly return `QueueFull`. Original typed per-view pipeline observers retain
their worker-thread telemetry semantics.

Stop intent has an independent wake channel and can only escalate. The
coordinator requests nonblocking source stop and immediate executor cancellation;
external `wait()` joins producers while the coordinator continues consuming.
Only after producers have stopped and the outbox has drained does it close
delivery. No coordinator joins a producer or waits for observer capacity.

`HierarchicalPartAggregator` uses fixed required camera/frame slots, typed
per-item observations and item -> part -> workpiece reducers. Several cameras
share a part's executor; its factory creates a separate mutable Pipeline per
worker. Semantic grouping does not assign one thread to each camera. Reducers
execute on the coordinator and must be short and nonblocking. Missing, failed or
malformed contributions propagate failure before business reduction;
product-specific Review semantics remain typed values.
`SimpleViewAggregator` routes use independent serial executors per camera.

See the [integration and capacity contract](../Samples/eventInspection/README.md#coordination-capacity-and-callback-contract)
and [implementation plan/status](eventInspectionCoordinatorPlan.md).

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
