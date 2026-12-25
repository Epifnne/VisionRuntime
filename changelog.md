# Changelog

## Current changes

### Added

- Expose workpiece isolation for native timed windows through the camera
  interface and build profile. Callers can require isolated capture without
  software fallback.
- Provide a reusable CameraReceiveGate for single-receiver adapters and
  use it in the Hikrobot MVS driver. Add tests for capability checks,
  unsupported rates, retries, window isolation and concurrent stop requests.

### Fixed

- Drain MVS read error callbacks during window closure and keep failed timed
  preparation retryable without sending a stop to an unstarted device.
