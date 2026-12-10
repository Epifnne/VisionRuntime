# Profile-driven business samples

Every business sample has a `profile.json` shared by its CLI and product Shell:

| Sample | C++ pipeline | Product-specific profile fields |
| --- | --- | --- |
| anomalyDirectory | Single-source serial or multi-source batch anomaly inference | `sources`, `model`, `pipeline`, `backend`, `durationMilliseconds` |
| businessExports | CPU mean brightness or optional CUDA threshold measurement | `measurement.mode`, `measurement.minimumBrightness`, `cuda` |
| eventInspection | Event-driven top brightness and side edge routes | `inspection`, `simulation` (business sensor schedule) |
| yoloRouting | Synthetic detections / object-defect-text routing / placeholder OCR | `routing.minimumConfidence`, `routing.annotationDirectory` |

Pipeline operators and connections remain C++; profiles do not load arbitrary
code or dynamically define a graph.

## CLI and GUI

From the repository root, configure with `VISION_BUILD_SAMPLES=ON` (also enables
Service), build `<sample>Sample`, then run:

```powershell
.\Build\YourBuild\bin\businessExportsSample.exe .\Samples\businessExports\profile.json
.\Build\YourBuild\bin\yoloRoutingSample.exe .\Samples\yoloRouting\profile.json
```

All four business CLIs accept `<profile.json>`, not positional camera IPs,
input directories, model packages or deployment files. The measurement CLI's
`--self-test [device-index]` checks CUDA; event simulation acceptance options remain.
`eventInspectionSample --verify` checks the original synthetic 2 OK / 2 NG
scenario; normal execution accepts profile-defined algorithm decisions.

For GUI, use `Samples\buildShell.cmd <sample>` on Windows or
`sh Samples/buildShell.sh <sample>` on Linux. Both publish the dedicated Shell,
CLI, Designer and starter profile under `Publish/release`. Configure hardware
requirements with additional CMake arguments. Do not run CLI and Shell against
the same physical camera simultaneously.

## Sources and paths

Keep a source's `id` when switching its type so UI `stream.<id>` bindings remain
valid. Example directory and camera entries:

```json
{"id":"files","type":"directory","directory":"images","extensions":[".pgm"],"loop":false}
```

```json
{"id":"files","type":"camera","ipAddress":"192.168.1.10","pixelFormat":"gray8","mode":"continuous"}
```

Camera sources require a build with `VISION_CAMERA_SDK=HIK_MVS`; directory replay
does not. `timedTrigger` cameras also accept `triggerIntervalMilliseconds` and
`responseTimeoutMilliseconds`. Positive intervals first ask the device for native
fixed-rate capture windows. MVS probes acquisition start/stop and frame-rate
nodes, prepares without exposures, then starts/stops camera acquisition per
window. Only `Unsupported` during preparation falls back to software triggering;
invalid settings, transport errors and later native-control failures are returned.
Valid periods outside the camera's native frame-rate range also use software
timing. Adapters without native-window support take the same fallback path.
The source starts capturing immediately by default, preserving existing callers.
For explicitly controlled windows in C++:

```cpp
auto made = TimedTriggerSource::create(std::move(device), {
    .triggerInterval = std::chrono::milliseconds{100},
    .responseTimeout = std::chrono::milliseconds{1000},
    .startPaused = true,
});
// Check every Result, including start(), beginCapture() and endCapture().
// start(callback) arms the source; beginCapture() starts a window.
// endCapture() closes it; repeat begin/end for subsequent workpieces.
// requestStop()/wait() permanently shut down the single-use source.
```

`startPaused` is currently a C++ option, not a Service profile field.
`usesCameraTiming()` reports the selected timing path after a successful start.
Invoke the blocking begin/end controls outside frame callbacks.
There is no silence timeout while a window is idle. Native timing waits up to
`responseTimeout` for the first frame and a period plus that timeout thereafter.
Software triggers use a fixed steady-clock grid independent of frame arrival and
callbacks; outstanding responses are tracked FIFO and still delivered after
`endCapture()`. A new software window is rejected until those responses drain,
and their timeout remains terminal. End prevents new triggers, not completion of
an exposure already in flight. Any trigger failure or device error is terminal.
Zero intervals retain software-only, response-driven triggering.
Software scheduling is not hard real-time: SDK/scheduler delays skip elapsed
slots rather than issuing catch-up bursts. Select a sustainable period.
Native timing likewise does not guarantee transport latency or a frame rate
that exposure and bandwidth cannot sustain.
Validate a connected camera with `hikMvsCaptureSmoke <serial> timed`: it checks
two 10 fps windows, idle callbacks and native frame-counter continuity.

Exposure, gain, frame rate and buffer limits use
the existing Service profile schema. Single-source products require exactly one
entry; batch products accept multiple entries. Anomaly, brightness, event and
CUDA pipelines require Gray8; YOLO also supports BGR8/BGRA8.

For a PLC wired directly to a camera trigger input:

```json
{"id":"camera1","type":"camera","ipAddress":"192.168.1.10","pixelFormat":"gray8","mode":"hardwareTrigger","triggerLine":"Line0","triggerActivation":"RisingEdge"}
```

`triggerLine` accepts `Line0`-`Line3` (default `Line0`), and
`triggerActivation` accepts `RisingEdge` or `FallingEdge` (default `RisingEdge`).
The camera must support the selected input and edge; initialization fails
explicitly if configuration is unsupported. Ensure correct input wiring,
electrical levels and camera line direction. Do not specify `frameRate`.
Runtime starts acquisition and only receives images; it does not issue software
triggers or correlate PLC pulses with workpiece IDs.

Absence of PLC pulses is normal: by default there is no silence watchdog.
`noFrameTimeoutMilliseconds`, when explicitly set, stops the source after that
much silence from startup or the last delivered device result. This detects
silence, not an individual missed PLC trigger. Timed-source
`triggerIntervalMilliseconds` and `responseTimeoutMilliseconds` do not control
hardware-triggered acquisition. SDK errors are forwarded as terminal faults;
hardware timestamps and pulse-to-frame association are not added by this mode.

In C++, use `HardwareCameraSourceConfig` with `FrameSourceFactory`, or
`HardwareTriggerSource::create` with `HardwareTriggerSourceOptions`.
`ContinuousCameraSource` is exclusively for camera free-run; the two sources
share an internal frame receiver, not a public inheritance relationship.
`ICameraDevice::startAcquisition` also accepts
`AcquisitionMode::HardwareTrigger` with `HardwareTriggerOptions`.
The HIK_MVS build includes `hikMvsCaptureSmoke <serial> hardware`; it waits for
10 PLC-driven images, with a five-second wait per image. Optional arguments are
`<exposureMicroseconds> <gain> <triggerLine> <triggerActivation>`.

`anomalyDirectory/profile.json` is the single-source starter.
`anomalyDirectory/profile-batch.json` uses the same executable for multiple
sources and TensorRT batch/stream tuning. One source with `maxBatchSize` omitted
or 1 uses the serial runtime; multiple sources or `maxBatchSize > 1` select the
batch runtime. A compatible dynamic-batch model is required for batches above 1.
The backend is selected by `model.backendId`, not by the sample name.

`businessExports/profile.json` defaults to `measurement.mode:"cpu"`.
`businessExports/profile-cuda.json` selects `"cuda"` explicitly, with GPU
device/pixel threshold/minimum fraction under `cuda`. Both use `measure.result`;
CPU publishes `brightness`, CUDA publishes `brightFraction`. Their writable
acceptance parameters are `measure.minimumBrightness` and
`measure.minimumBrightFraction`, respectively. Missing CUDA support fails;
there is no CPU fallback or claim that the two algorithms are equivalent.

Relative directories, model/plugin locations and annotation outputs resolve
against the profile's directory, including when launched from another working
directory. Set paths for the actual deployment; no installed model or backend
location is guessed. Missing files, unsupported SDKs and invalid parameters
fail explicitly. No simulated or CPU fallback replaces requested hardware.
YOLO output and input directories must differ; `frame-<sequence>.png` is
overwritten on a subsequent run.

For event inspection, keep source IDs `top` and `side`. A camera with
`vendor:"simulated"` explicitly requests the original synthetic camera.
Remove that vendor and set `ipAddress`, `mode:"eventTrigger"` for a real camera.
A directory source instead supplies one image per requested capture; use
`loop:true` to replay a short sequence across the four scheduled workpieces.
Finite/exhausted replay faults explicitly. The example sensor schedule remains
business-owned; configuring cameras does not implement a real PLC/infrared sensor.
`inspection.minimumBrightness` and `inspection.expectedTransitions` configure
the two route decisions. Edge measurement compares the first two image columns.

`ui.pages` configures layout and endpoint bindings without changing C++.
Declaration-based products generate their custom endpoint manifests offline.
Anomaly templates expose the shared Service endpoints.

The old HikMvs and TensorRT multi-source products are folded into
`anomalyDirectory`; `openCvCuda` is folded into `businessExports`. Select the
corresponding starter profile rather than a separate executable. Published kits
include `<sample>-batch.json` or `<sample>-cuda.json`; the CUDA profile has its
own offline-generated endpoint manifest.

## Hardware and tests

Vendor anomaly inference requires the selected backend plugin and a compatible
model. CUDA additionally requires matching contrib sources, Toolkit, driver and
`VISION_WITH_OPENCV_CUDA=ON` with `VISION_OPENCV_CUDA_ARCH_BIN` explicitly set.
See the [CUDA guide](businessExports/CUDA.md). CUDA is not silently tested on CPU.

CTest `profile.*` tests replay all four products plus the anomaly batch profile
from profile-relative temporary directories. They exercise configured algorithms,
missing-input errors and invalid mode rejection, using the existing fake backend
only in anomaly tests. CPU builds also verify explicit CUDA rejection; CUDA builds
add the hardware-labelled measurement profile test. CI builds/publishes the
product Shells. Real camera and GPU validation remain hardware-specific.
