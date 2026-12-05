# 文件索引

| 任务 | 入口 |
| --- | --- |
| Windows 编译 | [docs/BUILD_WINDOWS.md](docs/BUILD_WINDOWS.md) |
| Apple 固件下载与系统文件 | [docs/IOS_RESOURCES.md](docs/IOS_RESOURCES.md) |
| IPA 导入、运行、设置 | [docs/USAGE.md](docs/USAGE.md) |
| 当前架构与待办 | [native/README.md](native/README.md) |
| 准备依赖与打补丁 | [scripts/prepare_source_deps.py](scripts/prepare_source_deps.py)、[scripts/patch_dynarmic.py](scripts/patch_dynarmic.py) |
| C++ 核心 | [native/CMakeLists.txt](native/CMakeLists.txt)、[native/src/main.cpp](native/src/main.cpp) |
| 系统调用与 Mach 消息 | [native/src/bsd.cpp](native/src/bsd.cpp)、[native/src/kernel.cpp](native/src/kernel.cpp)、[native/src/mig.cpp](native/src/mig.cpp) |
| 虚拟内存、文件和系统卷 | [native/src/guest_memory.cpp](native/src/guest_memory.cpp)、[native/src/kernel_files.cpp](native/src/kernel_files.cpp)、[native/src/root_volume.cpp](native/src/root_volume.cpp) |
| 图形与音频 | [native/src/d3d12_metal.cpp](native/src/d3d12_metal.cpp)、[native/src/audio_output.cpp](native/src/audio_output.cpp) |
| 客体桥接与场景宿主 | [native/guest/shim/](native/guest/shim/)、[native/guest/scenehost/](native/guest/scenehost/) |
| Qt 应用库 | [src/studio/](src/studio/) |
| 自建样例 | [samples/native/](samples/native/)、[samples/host/](samples/host/) |
| 基础和完整回归 | [tests/verify_native.py](tests/verify_native.py)、[tests/verify_native_dyld.py](tests/verify_native_dyld.py) |
| 提交前文件检查 | [scripts/check_release.py](scripts/check_release.py) |
