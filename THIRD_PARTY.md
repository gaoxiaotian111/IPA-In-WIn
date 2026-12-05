# 第三方组件

项目原创部分适用根目录 [LICENSE](LICENSE)。下列第三方的原有代码仍适用其原许可证，项目许可证中的非商业条件不改变第三方已经授予的权利。

## 发布源码中包含的上游部分

`native/dynarmic_ext/a64_interface.cpp` 和 `native/dynarmic_ext/superblocks/` 包含基于 dynarmic 的适配文件。原始部分来自 dynarmic `a41c380`，版权标记为 MerryMage / merryhime，许可证为 **0BSD**；全文见 [LICENSES/dynarmic-0BSD.txt](LICENSES/dynarmic-0BSD.txt)。本项目新增修改适用根目录 LICENSE。文件中保留的 SPDX 标记标识其上游来源。

## 构建时取得的依赖

| 组件与固定版本 | 用途 | 上游许可与来源 |
| --- | --- | --- |
| dynarmic `a41c380` | ARM64 JIT | [0BSD](https://github.com/lioncash/dynarmic/tree/a41c380) |
| Boost 1.86.0 | C++ 头文件 | [Boost Software License 1.0](https://www.boost.org/LICENSE_1_0.txt) |
| miniz 3.1.2 | ZIP / IPA 读取 | [MIT；源码另保留 Unlicense 文本](https://github.com/richgel999/miniz/tree/3.1.2) |
| PowerVR Native SDK `63f0098` | PVRTC 解码 | [MIT](https://github.com/powervr-graphics/Native_SDK/tree/63f0098acdc11ec9a072c30000d2fa670a955bee) |
| detex `cab1158` | ETC2 / EAC 解码 | [ISC](https://github.com/hglm/detex/tree/cab11584d9be140602a66fd9a88ef0b99f08a97a) |
| astc-encoder 5.3.0 | ASTC 解码 | [Apache-2.0](https://github.com/ARM-software/astc-encoder/tree/5.3.0) |
| Qt Base 6.8.3 | Qt Core / Gui / Widgets / Concurrent | [LGPLv3 / GPL / 商业授权](https://doc.qt.io/qt-6/licensing.html)，按所用版本和模块许可分发 |
| Direct3D 12 Agility SDK 1.614.1 | 图形运行库 | [Microsoft 包内许可](https://www.nuget.org/packages/Microsoft.Direct3D.D3D12/1.614.1) |
| WARP 1.0.23 | 软件图形运行库 | [Microsoft 包内许可](https://www.nuget.org/packages/Microsoft.Direct3D.WARP/1.0.23) |
| libzbitmap `2fcb0809f5879697c6f97df8058e9f7b1df96e0d` | 可选 APFS 资源解压工具 | [MIT / Corellium](https://github.com/eafer/libzbitmap) |

dynarmic 源码归档中自带 fmt（MIT）、mcl（MIT）、robin-map（MIT）、xbyak（BSD-3-Clause）、Zydis 和 Zycore（MIT）；以及条件使用的 Catch2（BSL-1.0）、oaknut（0BSD）、biscuit（MIT）。各目录保留上游的完整许可与版权标记，`scripts/prepare_source_deps.py` 解包时原样保留。

编译后的程序使用 Qt 动态库。再次分发时应随包提供所用 Qt 版本的许可文本、对应源码的取得方式，并保留用户替换 LGPL 动态库的能力。Microsoft 运行库按其包内再分发条款处理。这里的依赖归档和运行库不包含在本次源码发布中。

## 开发工具与早期实现

[TheosMake](https://github.com/lubaiovo/TheosMake) 提供 Windows 上的 iOS 编译环境；其工具、Theos、LLVM 和 SDK 的许可见该项目的第三方说明。Visual Studio、Windows SDK、7-Zip 和 Python 由使用者独立安装。

早期 Python 实现的依赖列在 `requirements-legacy.txt`：Unicorn（GPL-2.0）、Capstone（BSD）、PySide6（LGPLv3 / GPL / 商业许可）、PyInstaller（GPL 附带引导器例外）、pefile（MIT）。这些包均未随仓库附带。根目录 LICENSE 适用于本项目原创代码；若组合分发受 GPL 等条件约束的第三方代码，应先核对组合许可兼容性和所需授权。当前发布的主线是 C++ 原生核心。
