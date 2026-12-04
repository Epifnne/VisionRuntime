# Backend Plugin Integration

Backend plugins connect vendor model execution to Runtime through
[backendPluginApi.h](../Runtime/include/backends/backendPluginApi.h).
The core adapter,
[PluginInferenceBackend](../Runtime/include/backends/pluginInferenceBackend.hpp),
implements `IInferenceBackend` without exposing vendor SDK types.

## Host Integration

Applications declare delivered plugins with
`vision_target_runtime(... BACKEND_PLUGINS ...)`; this does not select the
backend used at runtime.

At runtime:

1. Deployment explicitly supplies `pluginDirectory`, backend ID, and device.
2. The model package selects exactly one matching artifact and supplies its
   kind, path, I/O names, and plugin options.
3. The host resolves
   `plugins/<backend-id>/vision-backend-<backend-id>.dll` on Windows or
   `.so` on Linux when the plugin root is `plugins/`.
4. The adapter loads the library, queries its API, validates compatibility
   and backend ID, then creates an opaque model handle.
5. Pipeline inference delegates to that handle. The host destroys the handle
   before unloading the library.

Missing libraries, incompatible APIs, ambiguous artifacts, and unsupported
model/device combinations are errors, not triggers for automatic fallback.

## Plugin Entry Point

Export one C entry point:

```c
const VisionRuntimeBackendApi* visionRuntimeBackendQuery(void);
```

Return a table containing `structSize`, `abiMajor`, `abiMinor`, `backendId`,
and these callbacks:

| Callback | Contract |
| --- | --- |
| `create` | Validate `VisionRuntimeBackendCreateOptions`, prepare the model, and return an opaque handle; leave it null on failure |
| `infer` | Synchronously consume borrowed tensor views and write outputs through the host allocator |
| `destroy` | Release the handle and all plugin-owned resources |

The table and backend ID remain valid until library unload. Only the creating
plugin destroys its handles. Vendor objects stay private, and plugins do not
link the core Runtime.

## ABI and Data Ownership

- ABI 1.0 uses native platform layout and the C calling convention on the same
  OS and architecture as the host. Use the header's size/version fields and V1
  baseline sizes; do not use short-enum or custom packing options.
- No STL objects, C++ virtual interfaces, or exceptions cross the boundary.
  Paths, names, options, and error messages use UTF-8.
- Creation receives artifact path/kind, device, input/output names, and an
  options JSON object. Borrowed creation fields must not be retained as views.
- Input tensors are contiguous host Float32 views with concrete positive
  dimensions and matching byte size. Input storage is borrowed only until
  `infer` returns.
- The plugin requests each output through `VisionRuntimeOutputAllocator`.
  Allocation runs synchronously on the calling thread; the host owns storage.
  The plugin must not retain or free it, or write after `infer` returns.
  Output tensors remain valid after plugin destruction.
- The current OpenVINO and TensorRT plugins support one input and one output.
  Larger batch dimensions use the same `infer` interface, subject to the
  model and plugin contract.
- Calls on a vendor handle are serialized internally. Destruction must not
  overlap an active call; asynchronous completion and hot replacement are
  not exposed.
- C entry points and host callbacks contain exceptions. Failures return status
  codes and UTF-8 error bytes in the bounded caller buffer; the host owns
  trailing-zero termination.
