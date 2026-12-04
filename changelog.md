# Changelog

## Current changes

### Added

- Profile-driven parameter dropdowns with typed static options or dynamic
  State-provided `label`/`value` lists, explicit empty/offline/error feedback,
  and no automatic first-option selection.
- State-triggered parameter refresh with editing-object identity tracking,
  draft invalidation on object/registry changes, and preservation of active
  edits on ordinary notifications.
- Shared State bindings and profile `enabledWhen` conditions for command
  buttons, parameter forms, and dropdowns, rechecked before submission.
- Offscreen QML control regressions and ServiceClient tests covering script
  numeric conversion, invalid reads, and notification invalidation on reload.

### Changed

- Validate Parameter values against their declared types and preserve integer
  values across the JavaScript/Qt boundary; report failed reads explicitly.
- Preserve open dropdowns and keyboard highlights on unchanged list/enable
  notifications, and reject stale option activations with visible feedback.
- Document the profile UI contract and keep existing profiles compatible.
