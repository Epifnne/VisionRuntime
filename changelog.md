# Changelog

## Current changes

### Changed

- Redesign Runtime into four layers: `pipeline`/`graph`, `executor`,
  `runtime::VisionRuntime` and `runtime::ISession`.
- Add `executor::ExecutionScope`, generalized `IPipelineExecutor<Output, Input>`
  / `IVisionPipeline<Output, Input>`, `ExecutorRegistry` and the intra-frame
  multi-executor `NodeGroupExecutor`.
- Add strongly typed `NodeGroup`-based `PartPipelineSpec` / `PartPipelineBuilder`
  with `DetectionContribution` and `PartFrameResult`.
- Add `VisionRuntime`, a long-lived host that creates executors and sessions and
  keeps warm executors alive across sessions.
- Add `ISession` with `StreamSession<T>` and `InspectionSession`. Inspection
  grouping is delegated to `IAggregator`: `SimpleViewAggregator`,
  `HierarchicalPartAggregator` and an optional two-phase cross-frame joint
  compute hook.
- Migrate Service (`SessionController`, `SessionAssembler`, `VisionService`),
  Shell tests and all Samples to `ISession`; Service keeps only a typed anomaly
  observer helper, `attachObservers`.
- Rename `InspectionContext::slots` to `slotRecords` so Runtime headers compile
  in translation units that include Qt.
- Retain the event-inspection coordinator design: one coordinator thread,
  bounded MPSC input, reserved completion capacity, absolute deadlines and a
  bounded delivery outbox.

### Removed

- `RuntimeSession`, `MultiCameraSession`, `EventInspectionSession`,
  `PartInspectionSession`, `RuntimeFactory`, `FrameExecutor` and the
  `adopt*` Service adapters.

### Tests

- Cover executor scopes, node-group execution, aggregators, joint compute and
  session lifecycle in Runtime tests.
- Migrate Service, Shell and Sample tests to the new session API.
