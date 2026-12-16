# Changelog

## Current changes

### Added

- Add macOS (`Darwin`, `arm64`/`x86_64`) build support in `CMakeLists.txt` and
  `macos-clang-debug` configure/build/test presets in `CMakePresets.json`.
- Add macOS Hikrobot MVS (`MvCameraControl.framework` Universal) and OpenVINO
  (`.dylib`, `@loader_path`) detection and deployment support.
- Add `macos` platform support to `plugins.json`, `Shell`, `visionDesigner`,
  design-kit publishing scripts, and the `macos-clang` GitHub Actions CI job
  with Qt 6.10.1 (`clang_64`).
- Document macOS Hikrobot MVS SDK and Qt 6.10.1 setup in `Thirdparty/README.md`
  and `README.md`.
