# Event-driven, multi-view inspection

This shared CLI/Shell product simulates an infrared sensor and two cameras at different
positions on a conveyor. Sensor input, edge filtering, workpiece ID assignment,
and conveyor scheduling belong to **this sample/business project**, not Runtime.
No camera SDK, PLC, model, or image files are needed.

The starter profile explicitly selects `vendor:"simulated"`. Each `top`/`side`
source can instead select a real camera IP (`mode:"eventTrigger"`, remove the
simulated vendor, build with `VISION_CAMERA_SDK=HIK_MVS`) or a directory replay
(`type:"directory"`, `directory`, `extensions`, `loop`). Each capture consumes one
replay frame; exhaustion faults rather than inventing an image.
The sensor schedule is still simulated business input, not a PLC integration.
`inspection.minimumBrightness` and `inspection.expectedTransitions` configure
the route decisions; Gray8 images need not be 2x2 (side requires width >= 2).

## Run

Double-click `Samples/eventInspection/build.cmd`, or run:

```powershell
.\Samples\buildShell.cmd eventInspection -DBUILD_TESTING=OFF
.\Publish\release\run-cli.cmd
.\Publish\release\run-cli.cmd --missing-view
.\Publish\release\design.cmd
```

The selected product replaces the design kit in root `Publish/release`, beside
Build, not inside it. CLI and Shell both call the same `createApplication()`;
neither launches the other process. Do not run both against the same real camera.
In Designer, use this product's profile/manifest to bind both `stream.*` views,
`workpiece.result` fields and `session.*` controls, then publish the final GUI.
The starter profile already provides these bindings. Manifest generation links
only the pure business contract and does not open cameras or run sensor code.

Four simulated workpieces enter 25 ms apart. Top/side captures are requested at
10/70 ms after each sensor edge, with a 200 ms capture tolerance and a 1 s
whole-inspection deadline. Multiple workpieces are in flight at once.

Normal output: four `workpiece.result` JSON snapshots, with final counts
**2 OK, 2 NG, 0 FAULT**. `--missing-view` deliberately omits the final side
capture; final counts become **1 OK, 2 NG, 1 FAULT**. Both are acceptance scenarios
and can be checked with `--verify`. Normal execution respects configured
algorithms rather than requiring those synthetic decisions.

To reuse an existing build tree instead of creating another:

```powershell
$env:VISION_SHELL_BUILD_DIR = "$PWD\Build\SampleShell\businessExports"
.\Samples\buildShell.cmd eventInspection -DBUILD_TESTING=OFF
```

The script detects MSVC/Qt and publishes required runtime dependencies.
The optional `publishEventInspectionSample` target also copies a CLI-only example
and its profile to root `Publish/examples/eventInspection`; invoke its `run.cmd`
to use the colocated profile.

## Framework API and identities

1. Create one `camera::EventTriggerSource` per physical `ICameraDevice`.
2. Create a `runtime::VisionRuntime` and an aggregator
   (`runtime::SimpleViewAggregator` here), then
   `VisionRuntime::createInspectionSession(aggregator)`. Configure
   `InspectionSession::addCameraRoute<runtime::ViewDecision>()` for each
   camera with an executor from `VisionRuntime::createSerialExecutor`.
   The camera ID identifies its source/pipeline route.
3. On a business event, call `beginInspection(workpieceId, requiredSlots, timeout)`,
   where each `CaptureSlot` is `{cameraId, frameIndex}`.
   Runtime assigns an inspection ID.
4. Business code schedules its own delays. When a slot is due, call
   `requestCapture(inspectionId, slot, optionalCaptureDeadline)`.
   Runtime assigns a capture ID and enqueues the request without waiting for a
   camera or inference result. The optional absolute deadline bounds queueing
   plus camera response, and is capped by the whole-inspection deadline.
5. Observe the immutable `InspectionResult`. It contains all required views and
   their identities/statuses. Completion is per inspection, not per frame count.

`FrameMetadata::capture` carries `workpieceId`, `inspectionId`, `captureId`,
`viewId`, and `frameIndex` through `PipelinePacket::identity()`, including after
frame release. Single-frame routes always use frame index zero.
Camera sequence/hardware timestamps and the executor's `executionId` retain their
existing meanings; no identity is guessed from sequence numbers or arrival time.
IDs are process-local, not durable PLC transaction IDs.

## Different pipeline result types

The top pipeline returns `Brightness`; the side pipeline returns `Edges`.
Both use real OpenCV operations. `SimpleViewAggregator` consumes
`runtime::ViewDecision` payloads, so the sample wraps each typed pipeline in a
small `IVisionPipeline<ViewDecision>` adapter (`DecisionPipeline<T>`) that
maps the concrete result to a decision and publishes the original typed result
and frame identity to its own observer.

Only `OK/NG` is normalized. A failed pipeline/adapter is a **FAULT**, not NG or OK.
Each route has an independent serial executor, so a slow model does not block
other camera routes. Do not share an unprotected mutable pipeline between routes.
This is fixed camera/view routing, not a general DAG scheduler.

## Typed part inspection (opt-in)

The existing sample uses `SimpleViewAggregator`. Products needing
multi-camera, multi-frame semantics use
[`runtime::HierarchicalPartAggregator`](../../Runtime/include/runtime/aggregator.hpp)
with the same `InspectionSession` (exported by `<runtime>` / `<visionruntime>`),
and build their per-part pipelines with
[`pipeline::PartPipelineBuilder`](../../Runtime/include/pipeline/partPipeline.hpp).

`HierarchicalPartAggregator<PartId, ItemId, Observation, ItemValue, PartValue,
WorkpieceValue>` runs on the same coordinator, not another Runtime worker pool:

1. `create(definitions, reducers, observer, jointHooks)` fixes unique part IDs,
   required `{cameraId, frameIndex}` slots, and required detection-item IDs.
   All declared slots and items are required for every inspection. IDs can be
   product enums; there are no built-in parts, defects, camera counts or frame
   counts.
2. `PartPipelineBuilder<ItemId, Observation>` composes strongly typed
   `NodeGroup`s (each bound to a named executor from the `ExecutorRegistry`)
   into an immutable `PartPipelineSpec`. Groups run through
   `NodeGroupExecutor`, so one frame can use several executors. The pipeline
   yields a `PartFrameResult` of `DetectionContribution`s. Never share
   mutable vendor handles between groups unless the vendor supports it.
3. `addCameraRoute(cameraId, source, executor)` binds a physical source to
   its part's executor. Several cameras can use one part; cameras do not
   own workers.
4. `beginInspection(workpieceId, requiredSlots, timeout)` admits the declared
   slot set.
   Schedule `requestCapture(inspectionId, slot, deadline)` for
   every slot. Slot closure is explicit in the definition, never inferred from
   an empty queue. Duplicate or unplanned slots are rejected.
   Optional `JointHooks` run a two-phase cross-frame joint computation after
   all slots are ready.
5. Each frame returns one `DetectionContribution` per required item, each
   containing `Result<Observation>`. The coordinator validates identities,
   stores each source separately, and reduces observations -> item -> part ->
   workpiece. A missing, failed, duplicate or unimplemented contribution cannot
   become OK through a successful value from another frame.

Reducers receive typed, immutable spans. Framework execution errors propagate
without calling a success-only reducer for the failed aggregate. Successful but
uncertain observations, such as a product `Review` enum, remain typed values:
the business reducers and final decision mapper determine their meaning.
Reducer exceptions become logged `Internal` failures. Reducers run on the
coordinator, must not block or perform I/O, and cannot synchronously call Session
commands; such self-waits return `InvalidState`.

The typed `WorkpieceResult` retains all per-item observations, part results,
workpiece value and legacy execution identities/statuses. Observation and reduced
values must be copyable and own retained data. The final typed observer runs on
delivery, after reduction. See the executable
[dual-camera/multi-frame fixture](../../Runtime/tests/runtime/eventInspectionTest.cpp).
Dynamic capture windows, joint-image algorithms, shared executors across parts,
profile-driven algorithm selection and real A77 migration are not implemented.

## Coordination, capacity and callback contract

Each Session owns one coordinator thread and a separate delivery thread.
`beginInspection()` and `requestCapture()` wait for coordinator answers, not
merely successful enqueue. Capture success still means the Source accepted the
request, not that inference accepted or completed it. Command queueing consumes
the original absolute deadline budget. `EventTriggerSource::request()` only
enqueues; it neither invokes nor waits for callbacks synchronously.

For `N = maxInspectionsInFlight`, `R = sourceCount()`, and maximum required slots
`S` (`R` by default, or the typed adapter's declared slot count):

- At most `C = max(16, N)` queued/processing commands, each with at most `S` slots.
- At most `M = N * S` capture reservations, each allowing one capture or
  completion event at a time; terminal source faults reserve another `R` events.
  The MPSC input capacity is exactly `C + M + R`.
- At most `N + 2*M + R` outstanding delivery notices: one final result per
  admitted inspection, up to two notices per capture (frame/fault and outcome),
  and one terminal fault per source. This also bounds the outbox. The SPSC
  handoff has `N` slots; moving a notice between buffers creates no new credit.
- An inspection credit returns only after its final observer returns or throws.
  A capture credit returns only after its terminal notice returns or throws,
  even after aggregate timeout. New captures can return `QueueFull` while late
  tasks drain; the unrequested slot can be retried before its deadline.

Queue/outbox capacity and observed high-water marks are published in
`currentSummary()`, together with the applied stop mode. These are bounded object
counts, not a universal byte limit: product result payloads, configured frame
sizes, algorithm memory and vendor buffers need their own budgets.

The coordinator never blocks on a full delivery queue. Final and `addSessionObservers()`
callbacks are serialized on delivery, and may synchronously begin/request or
request stop. New admission can return `QueueFull` even with zero active
inspections while results are awaiting delivery. Do not retry in a tight loop
inside an observer while holding its own admission credit. The optional typed
observer passed to `addCameraRoute<T>()` still runs with the pipeline and is raw
telemetry, not an authoritative release decision.

`requestStop()` records monotonic intent and independently wakes the coordinator.
Sources receive nonblocking stop requests without waiting for `wait()`.
External `wait()` joins sources and executors while coordination continues,
then joins coordinator and delivery after draining. Never call `wait()` or
destroy the Session from a pipeline callback, reducer or observer. Blocked vendor
calls or business callbacks cannot be forcibly terminated.

## Conservative completion and recovery

- Every required view must return. Any NG yields NG only after all required
  views finish; any error yields FAULT, with error taking precedence over NG.
- Missing/untriggered views and overdue pipeline results become FAULT when the
  inspection deadline expires, without requiring another incoming event.
- Duplicate captures and unknown/unplanned views are rejected explicitly.
- Active inspections, acquisition queues, executor queues and result delivery
  are bounded. A full queue is rejected, never silently dropped or blocked
  indefinitely at the sensor entry point.
- Each camera has at most one outstanding software trigger. Expired requests
  still waiting in its queue are not triggered.
  Do not call the raw device's `softwareTrigger()` alongside this source.
- Once an issued trigger times out or the camera reports an error/unsolicited
  response, that source faults permanently. Accepted queued requests fail too.
  Recreate the source/session and re-arm the hardware before resuming; never
  reuse a possibly late image for the next workpiece.
- Cameras must deliver exactly one response per accepted trigger. A vendor that
  can emit delayed duplicate frames during later triggers needs hardware trigger
  IDs/chunk correlation in its device adapter; generic untagged frames cannot
  distinguish that case.
- Inspection timeouts do not interrupt a running model call. Late completions
  cannot change an already published decision. `wait()` still drains execution.
- Result observers are serialized. Keep them short; they may request stop, but
  must not call `wait()` or destroy the session. Typed per-view observers are
  raw execution telemetry and can run concurrently or after aggregate timeout;
  only the final inspection callback is an authoritative release decision.
- Shutdown cancels incomplete inspections and publishes FAULT rather than OK.
- `wait()` does not stop the session: request stop explicitly or let business
  completion/terminal acquisition failure request it. Graceful stop drains
  accepted execution; Immediate additionally requests executor cancellation.
  Both stop modes fault unfinished inspections and stop acquisition.
- `addSessionObservers()` adds frame, neutral per-view outcome and source-fault
  observers without replacing typed business callbacks. Register before start.
  `currentSummary()` exposes frame counts and separate started/in-flight/
  completed/OK/NG/FAULT workpiece counts. A successfully executed NG is a
  completed frame, not an execution failure.

Conveyor delay triggering is not hard real-time and assumes known stable motion.
Variable speed, belt stops/slip, close spacing, or multiple entrance sensors
require a business-specific encoder/position tracker and rejection policy.

## Service, business exports and Designer

The sample binds `view.top`, `view.side`, and `workpiece.result` through
its pure `BusinessContract` declarations, and subscribes to immutable
summary snapshots. Raw states include their workpiece/inspection/capture IDs.
`Summary.views` is a serialized detail field because exported schemas currently
support flat scalar fields.

Export `workpiece.result`, not an individual view's latest raw state, as the
authoritative UI/PLC result.

`BusinessSession` implements `IInspectionSession`, owns the sensor scheduler and
a `runtime::InspectionSession`, and forwards
lifecycle, statistics, observers and camera-device access. `isRunning()` remains
true while waiting for an external event; event sources do not pretend to be
continuous `IFrameSource`s. Service's `session.start/stop/recover`, image streams,
`inspection.result`, `source.fault` and frame statistics therefore work unchanged.
Service source indices are contiguous in sorted view-ID order; the original
configured `capture.viewId` is preserved even for sparse IDs.

Exposure/gain access remains available. `camera.*.softwareTrigger` explicitly
returns Unsupported for event-owned cameras: an uncorrelated GUI trigger could
consume an image belonging to another workpiece. Business capture commands must
create/reference an inspection and call `requestCapture()`.

Profiles may use camera mode `eventTrigger` only with a custom `runtimeProduct`.
The default assembler does not infer event schedules or routes from JSON.
Existing directory/continuous/timed-trigger behavior remains supported.
`session.recover` reconstructs the business application, discarding timers,
pending work and counters, as required for restart-from-empty operation.
This demonstration deliberately finishes after four workpieces; production sensor
listeners normally remain running until the operator stops or a fault occurs.

## PLC closed loop

The final inspection callback is the result outlet, **not a PLC protocol**:

```text
sensor/PLC request -> workpiece identity -> delayed camera captures
 -> per-view pipelines -> final OK/NG/FAULT
 -> business PLC adapter writes result + transaction ID + valid
 -> PLC acknowledges that ID -> release/reject action -> reset/ready
```

PLC communication must add acknowledgment timeouts, reconnect/resend rules,
deduplication and a safe fault action. Do not assume a successful write means
the PLC executed a reject action, or map missing/FAULT results to OK.
No PLC transport, register map, or safety-rated control is implemented here.
