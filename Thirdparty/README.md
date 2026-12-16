# Thirdparty

项目不使用 vcpkg。第三方库的预编译包或源码包直接下载并解压到此目录，推荐布局：

```text
Thirdparty/
└─ <package>/
   └─ <version>/
      ├─ include/
      ├─ lib/
      └─ bin/
```

`Thirdparty` 中的依赖文件属于本机开发环境，不提交到 Git。各依赖通过 CMake imported target 隔离；在 CMake 配置中使用 `<PackageName>_ROOT` 或专用 cache variable 指向实际目录，不将第三方头文件路径传播到无关模块。

依赖版本、下载地址和固定提交应在引入依赖时记录到本文档，确保其他开发环境可以复现。运行 CMake target `bootstrapDependencies` 可按下表提交下载或核验全部基础依赖。

## 已下载依赖

| 依赖 | 版本 | 源码地址 | 固定提交 |
| --- | --- | --- | --- |
| OpenCV | 4.14.0 | `https://github.com/opencv/opencv.git` | `0654a42e19215ef25b1d367d822f3c630447e7c7` |
| OpenCV contrib (optional CUDA) | 4.14.0 | `https://github.com/opencv/opencv_contrib.git` | `a8e9acd62cabd30419dba83007f2ac0d07de5e2c` |
| GoogleTest | 1.17.0 | `git@github.com:google/googletest.git` | `52eb8108c5bdec04579160ae17225d66034bd723` |
| nlohmann/json | 3.12.0 | `https://github.com/nlohmann/json.git` | `55f93686c01528224f448c19128836e7df245f72` |
| spdlog | 1.15.3 | `https://github.com/gabime/spdlog.git` | `6fa36017cfd5731d617e1a934f0e5ea9c4445b13` |
| OpenVINO | 2026.2.1 | `https://pypi.org/project/openvino/2026.2.1/` | PyPI 2026.2.1 platform wheel |
| TensorRT | 10.16.1.11 | NVIDIA TensorRT Developer Zone GA ZIP | Windows amd64 CUDA 13.2 package |
| Hikrobot MVS | 4.8.1 (Windows/Linux), 5.0.0 / SDK 4.7.0 (macOS) | 海康机器人 MVS 官方开发包 | Windows/Linux 4.8.1，macOS Universal (`arm64`/`x86_64`) SDK 4.7.0 |
| Qt 6 | 6.10.1 | `https://download.qt.io/` (`aqtinstall` / Homebrew) | Windows `mingw_64`/`msvc2022_64`, Linux `linux_gcc_64`, macOS `clang_64` Universal |

Optional OpenCV CUDA support uses
`Thirdparty\opencv_contrib\4.14.0` and a locally installed NVIDIA CUDA Toolkit
including NPP. Build `bootstrapOpenCvCudaDependencies` from a CPU-only
configuration to fetch the pinned contrib sources. Then enable
`VISION_WITH_OPENCV_CUDA=ON`, set `VISION_OPENCV_CUDA_ARCH_BIN`, and point
`CUDAToolkit_ROOT` at the Toolkit. `VISION_OPENCV_CONTRIB_ROOT` can override the
contrib directory. See [the GPU sample](../Samples/openCvCuda/README.md) for
build, runtime, and deployment requirements.

OpenVINO 使用平台隔离目录，CMake 会按目标平台自动查找：

```text
Thirdparty/openvino/2026.2.1/
├─ windows-x86_64/openvino/cmake/OpenVINOConfig.cmake
└─ linux-x86_64/openvino/cmake/OpenVINOConfig.cmake
```

Windows 安装命令：

```powershell
python -m pip install --target Thirdparty/openvino/2026.2.1/windows-x86_64 openvino==2026.2.1
```

WSL Ubuntu 安装命令（在仓库根目录执行）：

```bash
python3 -m pip install --target Thirdparty/openvino/2026.2.1/linux-x86_64 openvino==2026.2.1
```

这些平台包属于本机依赖并由 `.gitignore` 排除。需要使用其他位置时，可显式设置 `OpenVINO_DIR` 指向包含 `OpenVINOConfig.cmake` 的目录。

TensorRT Windows SDK 使用平台隔离布局：

```text
Thirdparty/tensorrt/10.16.1.11/windows-x86_64/
└─ TensorRT-10.16.1.11/
   ├─ include/
   ├─ lib/
   └─ bin/
```

该目录来自 NVIDIA GA ZIP，而不是只包含 OSS 组件的 GitHub 仓库。CMake 默认读取上述位置，也可设置 `TENSORRT_ROOT`；CUDA Toolkit 通过 `CUDAToolkit_ROOT` 指定。

海康 MVS 使用平台隔离布局：

```text
Thirdparty/hik-mvs/4.8.1/
├─ include/MvCameraControl.h
├─ windows-x86_64/
│  ├─ lib/MvCameraControl.lib
│  └─ bin/MvCameraControl.dll
├─ linux-x86_64/lib/libMvCameraControl.so
└─ macos-universal/
   ├─ MVS_SDK_V4.7.0_Runtime.pkg
   └─ MvCameraControl.framework/
```

CMake 按目标平台读取头文件和链接库，也可设置 `HIK_MVS_ROOT`。厂商的
`MvCamCtrlSDK_STD_V4.8.1_260729.zip` 提供 Linux Runtime，Windows 客户端的
`Development` 目录提供公共头文件和 `MvCameraControl.lib`。macOS 端来自官方
`MVS_STD_V5.0.0_260828.dmg` 中的 `MVS_SDK_V4.7.0_Runtime.pkg`，提供 Universal
（`arm64` + `x86_64`）`MvCameraControl.framework`、GigE 网络过滤扩展和日志服务，
支持 macOS 11.0+。在 macOS 开发机或目标机上建议直接双击运行
`Thirdparty/hik-mvs/4.8.1/macos-universal/MVS_SDK_V4.7.0_Runtime.pkg` 安装到
`/Library/Frameworks/MvCameraControl.framework`（CMake 会按 `HIK_MVS_ROOT` 与
`/Library/Frameworks` 自动探测并注入 `@rpath`）。目标机仍需安装匹配版本的 MVS
驱动和系统服务。

## Qt 6（可选：Shell / Designer）

`VISION_BUILD_SHELL` 和 `VISION_BUILD_DESIGNER` 需要 Qt 6.10.1（`Quick` 与测试用 `QuickTest`）：

- macOS 使用 `aqtinstall` 安装 Universal (`arm64` + `x86_64`) Qt 6.10.1：

```bash
python3 -m pip install aqtinstall
python3 -m aqt install-qt mac desktop 6.10.1 clang_64 -O ~/Qt
cmake --preset macos-clang-debug -DCMAKE_PREFIX_PATH="$HOME/Qt/6.10.1/macos" -DVISION_BUILD_SERVICE=ON -DVISION_BUILD_SHELL=ON -DVISION_BUILD_DESIGNER=ON
```

- 或通过 Homebrew 安装：

```bash
brew install qt ninja
cmake --preset macos-clang-debug -DCMAKE_PREFIX_PATH="$(brew --prefix qt)" -DVISION_BUILD_SERVICE=ON -DVISION_BUILD_SHELL=ON -DVISION_BUILD_DESIGNER=ON
```

Windows HIK_MVS 目标会把 `windows-x86_64/bin` 完整复制到可执行文件目录，而不是只复制 `MvCameraControl.dll`。厂商目录同时包含 GigE/USB/CameraLink 传输层、GenICam、图像转换、渲染、日志以及这些组件使用的旧版 VC runtime，因此即使业务目标使用 MSVC 静态 CRT，输出目录仍会有较多 DLL。静态 CRT 只消除业务目标对当前 MSVC CRT DLL 的依赖，不会把预编译的 OpenVINO/MVS DLL 静态链接进可执行文件，也不会消除厂商 DLL 自身的动态依赖。当前采用完整复制是为了固定 MVS 4.8.1 运行时版本；后续若改为最小部署集，需要使用干净目标机分别验证 GigE、USB、转换和触发路径，不能仅按文件名删除。