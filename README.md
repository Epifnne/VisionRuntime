# VisionRuntime

A C++20 SDK for industrial vision applications, with explicit camera selection,
vendor-neutral pipelines, and deployable inference plugins.

## Capabilities

- Directory replay and Hikrobot MVS acquisition with continuous, native-first timed,
  PLC hardware-input, and explicitly correlated software-event triggers.
  Timed sources support reusable capture windows with software fallback; see
  [source timing and limitations](Samples/README.md#sources-and-paths).
- Move-only frames, pooled buffers, and composable typed preprocessing.
- Serial, stage-parallel, whole-image task-parallel, and batch execution.
- `runtime::VisionRuntime` hosts `StreamSession` and `InspectionSession`; bounded
  event-inspection coordination uses `SimpleViewAggregator` or the typed
  [multi-camera, multi-frame `HierarchicalPartAggregator`](Samples/eventInspection/README.md#typed-part-inspection-opt-in).
- Typed DAG construction and explicit C++ graph execution with bounded workers,
  conditional nodes, finalizers, cancellation, deadlines, and FIFO delivery.
  Graph creation uses `VisionRuntime::createGraphExecutor`; product profiles do not dynamically assemble graphs.
- OpenVINO and TensorRT C ABI plugins selected at deployment time, without
  automatic backend fallback. ONNX Runtime is not yet implemented.
- Optional Service, Qt Quick Shell, and Designer for profile-driven products.
  The core Runtime and Service do not depend on Qt.
  Shell supports typed static/dynamic parameter selections, context-aware
  parameter refresh, and State-driven enable conditions; see the
  [Service and Shell boundaries](Docs/architecture.md#system-layers).
- Typed business State exports support declared objects, arrays, and nullable
  fields, with recursive contract validation and immutable snapshots; see
  [State export API](Service/include/exports/businessExports.hpp).

## Integrate

Add VisionRuntime to an application and declare its requirements:

```cmake
add_subdirectory(Thirdparty/VisionRuntime)
add_executable(inspectionApp inspectionApp.cpp)
vision_target_runtime(inspectionApp
    CAMERA HIK_MVS
    BACKEND_PLUGINS OpenVino
)
```

Application code includes `<visionruntime>`. Camera support is selected at build
time (`NONE` by default); model artifacts, backend ID, plugin directory, and
device are supplied at runtime. Requested SDKs and resources must be available.
See [backend plugins](Docs/backendPlugins.md) and
[dependency setup](Thirdparty/README.md).

For Hikrobot cameras, set `CameraDeviceOptions::rotation` before creation or use
`rotationDegrees` in a camera profile: 0 (default), 90, 180, or 270 clockwise.
Nonzero rotation requires Gray8/RGB8/BGR8 and produces an owned read-only image;
quarter turns swap width and height. Preview and processing receive the same
rotated frame. Zero rotation retains SDK buffer leasing; changing rotation
requires recreating the device.

For workpiece capture windows, C++ timed-source callers can set `startPaused`,
then call `beginCapture()`/`endCapture()`. Native camera timing is probed first;
unsupported preparation falls back to software timing. These window controls
are not currently exposed through Service profiles.

For PLC-driven acquisition, use camera profile mode `hardwareTrigger` with
`triggerLine` (`Line0`-`Line3`) and `triggerActivation`
(`RisingEdge`/`FallingEdge`). Runtime only receives images; it sends no software
triggers. Supported inputs depend on the camera; see
[source configuration](Samples/README.md#sources-and-paths).

## Build and Test

Requires CMake 3.25+, a supported C++20 compiler (MSVC, MinGW, Linux GCC, or
macOS Apple Clang), and the generator selected by the preset. Presets contain
toolchain paths; adjust them for your installation. Dependencies live under
`Thirdparty`; use the `bootstrapDependencies` target to download or verify
pinned source dependencies.

```powershell
cmake --preset mingw-debug
cmake --build --preset mingw-debug
ctest --preset mingw-debug
```

Linux uses `linux-gnu-debug` and macOS uses `macos-clang-debug`. Build output
stays under `Build`.
Optional features include `VISION_BUILD_SERVICE`, `VISION_BUILD_SAMPLES`,
`VISION_BUILD_SHELL`, `VISION_BUILD_DESIGNER`, `VISION_BUILD_OPENVINO_PLUGIN`,
`VISION_BUILD_TENSORRT_PLUGIN`, and `VISION_WITH_OPENCV_CUDA`.
Qt/vendor features require their matching development kits; Windows TensorRT
requires MSVC. Test availability depends on enabled features.

The standalone `vision-modelc` tool converts ONNX to OpenVINO IR outside the
target runtime:

```powershell
python -m pip install openvino
python Runtime\tools\vision-modelc.py model.onnx -o Build\ModelArtifacts\model.xml
```

It emits IR weights and a reproducible build record. Target-device compilation
still occurs at load time; accuracy and performance must be measured.

## Samples and Product Kits

All four sample families share product profiles between their CLI and Shell.
Paths resolve relative to the profile, not the working directory.

| Sample | Purpose |
| --- | --- |
| [anomalyDirectory](Samples/anomalyDirectory/README.md) | Serial or batch anomaly inference from files or cameras |
| [businessExports](Samples/businessExports/README.md) | Declarative CPU measurement and [optional CUDA](Samples/businessExports/CUDA.md) |
| [eventInspection](Samples/eventInspection/README.md) | Correlated multi-view inspection and workpiece OK/NG/FAULT aggregation |
| [yoloRouting](Samples/yoloRouting/README.md) | Model-free routing demonstration with simulated detections and placeholder OCR |

Enable `VISION_BUILD_SAMPLES` for CLIs, or publish a dedicated CLI/Shell/Designer
kit on Windows:

```powershell
Samples\buildShell.cmd businessExports
Publish\release\run-cli.cmd
```

The kit is published under `Publish/release`; keep user projects outside this
replaceable directory. Configure model/image resources in Designer before final
publication. Camera drivers and GPU runtimes remain target-machine prerequisites.
See the [sample guide](Samples/README.md) and
[architecture](Docs/architecture.md).

## Runtime and Release Boundaries

- Sessions are single-use. Stop with `requestStop()` and join with `wait()` from
  an external control thread; callbacks must not wait on their own executor.
  Recovery recreates resources and requires an explicit restart.
- Products whose commands start separate workers must provide
  `ProductApplication::workLifecycle` so shutdown/reload can cancel and join
  them before removing exports, even when the core session is idle. See
  [product work lifecycle API](Service/include/exports/productWorkLifecycle.hpp).
- Deadlines and cancellation are cooperative. A blocked vendor call or callback
  cannot be preempted; shutdown has no guaranteed timeout.
- Failed or non-finite anomaly results never become OK. Acquisition gaps and
  executor losses are tracked separately; GUI snapshots are not a durable
  business-delivery or device-acknowledgement channel.
- The default anomaly product is single-model scalar-score inference. Custom
  routing, sensor/PLC transport, debounce, conveyor scheduling, and actuation
  remain business-owned. DAG tests do not certify A77 detection or performance.
- Published packages include SHA-256 integrity manifests, not digital signatures.
  Republish after changing packaged files. Use Shell `--check` for preflight and
  `--smoke <seconds>` for strict successful-inspection/no-loss checks.

Before approving v1.0, verify Windows/Linux builds and applicable GUI/vendor
tests, golden-dataset accuracy, target-rate latency and reconciled outcome
counts, a 24-hour initial and 72-hour release hardware soak with fault injection,
and deployment on a clean, relocated target. Software test success or skipped
vendor tests do not satisfy these gates. Confirm redistribution licenses before
shipping Qt, inference runtimes, or camera SDKs.

See [architecture](Docs/architecture.md),
[coding conventions](Docs/codingConventions.md), and
[current changes](changelog.md) for further context.
