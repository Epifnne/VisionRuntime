# Click-to-Run Package Expectations

## Expected User Experience

Designer publication should produce a relocatable product runtime package.
After copying the complete directory to a compatible target machine, the user
can launch Shell with the selected product without a repository checkout,
compiler, Python environment, or manual path editing.

On Windows, the entry point is a double-clickable `.cmd` launcher. On Linux,
the package provides an executable `.sh` launcher; desktop double-click behavior
depends on the desktop environment, and executable permissions may need restoring
after transfer from Windows.

Packages are platform-specific. Designer may publish either Windows or Linux
when the corresponding runtime template is available; selecting a platform does
not cross-compile binaries or make incompatible model artifacts portable.

## Design Kit and Product Package

The design kit and the final runtime package serve different purposes:

- **Design kit:** Designer, platform/product runtime templates, starter profiles,
  declared endpoint manifests, and explicitly included starter resources.
  `design.cmd`/`design.sh` opens the product for editing; a CLI launcher may
  run the same business library for validation.
- **Product package:** Shell, the required runtime dependencies, a published
  profile, its resources, integrity metadata, and a product launcher.
  Designer and development tools are not required on the target machine.

Building a kit should not require live cameras, model files, or acquisition.
Declarative endpoint manifests are generated from the contract library without
starting business code. Designer discovers these bindings automatically and
preserves the endpoint manifest in the published package.

Product-specific Shell and CLI hosts must preserve the same business behavior.
The profile's `runtimeProduct` and runtime metadata's `productRuntime` must match;
a generic or different product host must not silently replace custom logic.
Model-free products do not need model packages or inference plugins.

Kit updates replace their generated output only after successful staging.
User projects and final product packages must be stored outside the replaceable
kit directory.

## Expected Package Layout

```text
<release-root>/
|-- <product-launcher>.cmd       # Windows
|-- run-<product-name>.sh        # Linux
|-- bin/
|   |-- visionShell[.exe]
|   |-- runtime-version.json
|   |-- platform runtime dependencies
|   `-- plugins/<backend-id>/    # When inference is required
`-- products/<product-id>/
    |-- profile.json
    |-- profile.manifest.json   # When declared endpoints are used
    |-- release-manifest.json
    |-- model/                  # When a model is required
    `-- assets/<source-id>/     # Packaged directory-source resources
```

Only the target platform's launcher and required runtime files need be included.
Different products may share `bin/` only when their runtime payloads are
compatible; conflicting files and duplicate product IDs must be rejected.

## Publication Contract

- **Save and publish are distinct:** Save writes the working profile; publish
  assembles a runnable package without changing the working file's path semantics.
- **Resources are self-contained:** Resolve development paths against the saved
  profile, copy required resources, and rewrite packaged paths relative to
  `products/<product-id>/profile.json`. Typical values are `model`,
  `assets/<source-id>`, and `../../bin/plugins`.
- **Launchers are location-independent:** Resolve Shell and the profile against
  the package location, not the current working directory or developer checkout.
- **Dependencies are explicit:** Use the selected platform/product runtime
  template and include the selected backend plugin and redistributable libraries.
  Designer packages existing binaries; it does not compile C++ or convert models.
- **Invalid publication fails:** Missing runtime templates, required model
  manifests/plugins, empty or missing directory sources, copy/write errors, and
  conflicting runtime files prevent successful publication.
- **Incomplete packages are not runnable:** Keep `publishing.lock` during
  assembly and remove it only after finalization. Shell rejects incomplete
  packages and verifies `release-manifest.json` SHA-256 integrity at startup.
  These hashes are not digital signatures; changes require republishing.

## Target-Machine Requirements

- Windows packages include the Qt runtime collected by the deployment tooling.
  Linux targets currently require a compatible Qt 6.10+ runtime; universal
  self-contained Linux distribution is not assumed.
- Camera drivers, GPU drivers, and required system C/C++ runtimes remain
  target-machine prerequisites. Redistribution rights must be confirmed before
  bundling Qt, inference libraries, or camera SDK runtimes.
- Backend device support and model compatibility must match the target
  environment. In particular, a TensorRT engine must match its GPU, TensorRT,
  and CUDA environment; no backend/device fallback is expected.
- Sensor/PLC transport, conveyor timing, workpiece aggregation, and actuation
  remain product-owned behavior, not packaging features.

## Acceptance Criteria

1. Create or edit a profile in Designer, validate it, and publish it using the
   matching runtime template without editing C++ or QML.
2. Copy the entire package to a clean target with only documented prerequisites;
   move or rename the directory and launch from a different working directory.
3. The launcher opens the correct product UI. Acquisition, inspection results,
   declared controls, and custom business callbacks work as configured.
4. Shell `--check` passes. Missing/tampered packaged files and incomplete
   publication fail explicitly; no successful inspection is reported for errors.
5. Test actual cameras, model accuracy, throughput, recovery, and long-running
   behavior separately. Build success and Designer preview do not satisfy
   hardware or release acceptance.

For build and integration instructions, see the [README](../README.md),
[sample guide](../Samples/README.md),
[businessExports](../Samples/businessExports/README.md), and
[eventInspection](../Samples/eventInspection/README.md).
