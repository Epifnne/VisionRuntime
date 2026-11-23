# Changelog

## Current changes

### Added

- Typed DAG construction with immutable graph definitions, validated input and
  control dependencies, cycle detection, computation binding, conditional nodes,
  and finalizers that receive terminal input outcomes.
- A bounded DAG executor with fixed workers, per-image state, FIFO result
  delivery, cancellation, task deadlines, intermediate-result release, and node
  timing observers. RuntimeFactory exposes explicit graph executor/session
  creation; existing execution policies remain unchanged.
- Graph builder/executor regression tests and an A77 head-topology fixture.
  The fixture does not enable an A77 application execution path or certify
  detection accuracy or performance.
- Hikrobot MVS clockwise image rotation through camera options and product
  profiles (`rotationDegrees`: 0, 90, 180, or 270). Nonzero rotation supports
  Gray8/RGB8/BGR8, delivers an owned read-only buffer, preserves frame metadata,
  and swaps dimensions for quarter turns. The default path remains zero-copy.
- Rotation pixel/ownership/error tests and profile validation tests.

### Changed

- Made the imported Hikrobot MVS CMake target globally visible to consumers.
- Added local documentation rules in `AGENTS.md` and shortened the English
  README and Changelog to their intended scopes.
- Synchronized the TODO and architecture documents with implemented DAG
  execution and camera rotation, keeping real A77 integration and hardware
  acceptance explicitly pending. Corrected stale preprocessing, Designer,
  backend/configuration and MSVC CRT status descriptions.
