# Changelog

## Current changes

### Changed

- Prefer probed native camera timing in `TimedTriggerSource`, falling back to
  software timing only when preparation reports Unsupported.
- Add reusable begin/end capture windows and an opt-in initially paused state;
  MVS keeps exposures stopped between windows while retaining stream buffers.
- Schedule software-fallback trigger intervals on a fixed steady-clock time grid,
  independently of frame arrival and callback completion.
- Track software responses in FIFO order and native frame-arrival deadlines;
  stop on trigger failure, device error or response timeout.
- Preserve unpaced response-driven triggering for zero intervals; skip elapsed
  slots after SDK/scheduler delays rather than sending catch-up bursts.
- Report scheduling-thread creation and execution failures explicitly.
- Document native-first timing, C++ capture-window controls, software-response
  draining, Service profile boundaries and software/hardware timing limitations.
- Add PLC hardware-input acquisition with configurable `Line0`-`Line3` and
  rising/falling edges, using passive frame delivery without software triggers.
- Separate `HardwareTriggerSource` and its options from free-running
  `ContinuousCameraSource`; share only the internal frame receiver.
- Expose hardware-trigger profiles in Service, sample source assembly and
  Designer; permit silence by default and retain the opt-in silence watchdog.
- Move MVS adapter declarations and implementations into `camera/device`, retain
  the legacy public include as a forwarding header, and update CMake source
  lists, device capability metadata and dependent includes.
- Extend the MVS capture smoke tool with receive-only hardware-trigger mode.

### Tests

- Cover native timing selection, unsupported-only fallback, reusable idle
  windows, software-response draining, native faults and frame deadlines.
- Add connected-camera timed-window smoke validation with measured frame rate.
- Cover fixed trigger spacing with delayed responses, blocked callbacks,
  multiple outstanding responses, timeout and stop interruption.
- Cover hardware mode configuration, passive image delivery, idle waiting,
  unsupported capabilities, device-start failure and profile validation.
