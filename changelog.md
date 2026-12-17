# Changelog

## Current changes

### Fixed

- Guard `VisionService` atomic `std::shared_ptr` members (`productWork_` and
  `admission_`) with `__cpp_lib_atomic_shared_ptr`, falling back to a
  mutex-protected `MutexAtomicSharedPtr` wrapper on standard libraries without
  C++20 `std::atomic<std::shared_ptr<T>>` support (such as Apple Clang libc++).
- Add unit tests in `Service/tests/service/productLifecycleTest.cpp` covering
  outside-lock destruction and concurrent `load`/`store`/`exchange` behavior
  for `MutexAtomicSharedPtr`.
