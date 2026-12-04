# Changelog

## Current changes

### Added

- Typed business State declarations for objects, scalar/object arrays, and
  nullable scalar/object fields encoded as JSON null.
- Recursive State schema and value validation, including nested type errors,
  invalid field names and non-finite numbers.
- Optional product-work lifecycle hooks that cancel and join command-started
  workers and camera callbacks even when the core session is idle.
- Focused tests for structured camera dropdowns, nested immutable snapshots,
  rejected publications, offline manifests, and ordered product teardown.

### Changed

- Export recursive State properties, array items and nullability in manifest
  schema 1.2; preserve scalar Parameter types and existing scalar field APIs.
- Preserve valid State payloads and versions when validation or notification
  admission fails, and validate nested runtime contract compatibility.
- Preserve structured metadata in Shell and Designer without changing the
  production QML controls or initializing devices during offline description.
- Close instance-specific command/device admission before teardown, retain
  failed bindings through cancellation and notification drain, and prevent
  stale handlers from entering a recovered application.
- Document structured exports, lifecycle ownership and cooperative
  cancellation limits.
- Condense architecture, backend integration and package expectations; remove
  superseded business, GUI and multi-camera plans and update their references.
