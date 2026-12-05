# IPA In WIn

[GitHub 仓库](https://github.com/lubaiovo/IPA-In-WIn) · 应用库名称：IPA Studio

在 Windows 上运行 iPhone ARM64 应用的实验性运行环境。项目由 C++ 应用库、ARM64 JIT、Darwin 宿主内核层、iOS 客体桥接组件和 Metal → Direct3D 12 图形后端组成。

**许可：非商业使用 + 衍生作品源码公开。** 允许个人学习、研究、修改及非商业分享；商业用途需要作者另行书面授权。包含本项目代码的衍生作品在分发或作为网络服务提供时，应公开完整对应源码并沿用本许可证。完整条款见 [LICENSE](LICENSE)。

这是带非商业条件的源码开放项目；其许可分类为 source-available。项目作者为 [lubaiovo](https://github.com/lubaiovo)。

## 从这里开始

1. 阅读 [发布声明](NOTICE.md)，了解源码、系统资源与第三方组件的范围。
2. 按 [编译教程](docs/BUILD_WINDOWS.md) 安装 Windows 工具、编译运行器和应用库。
3. 按 [iOS 系统资源教程](docs/IOS_RESOURCES.md) 从 Apple 固件准备匹配的系统文件。
4. 按 [使用教程](docs/USAGE.md) 导入自己的 IPA 并运行。
5. 按 [GitHub 发布步骤](docs/PUBLISH_GITHUB.md) 提交源码。

在 Windows 上编译 iOS 动态库、应用和测试样例，可使用作者的 [TheosMake](https://github.com/lubaiovo/TheosMake)。本项目的 `IPAShim`、`SceneHost` 与 ARM64 样例也通过这套工具链构建。

## 发布内容

| 目录 | 内容 |
| --- | --- |
| `native/src/` | C++ 运行核心、宿主系统接口、图形和音频后端 |
| `native/guest/` | 本项目编写的 iOS 客体桥接组件与场景宿主 |
| `native/dynarmic_ext/` | ARM64 JIT 扩展和上游适配文件 |
| `src/studio/` | Qt C++ 应用库界面 |
| `src/runtime/` 等 Python 文件 | 早期实现及对照工具 |
| `samples/` | 项目自建样例的源码和小型人工测试素材 |
| `scripts/` | 构建、资源准备、检查脚本 |
| `tests/` | 回归、像素、线程、文件和接口测试源码 |

发布包包含源代码。应用安装包、已安装应用、存档、账号数据、运行日志、Apple 固件、dyld 共享缓存、系统卷、系统字体和编译产物由使用者在本地准备。目录结构与关键入口见 [FILE_INDEX.md](FILE_INDEX.md)。

## 实测环境

| 项目 | 测试环境 |
| --- | --- |
| 操作系统 | Windows 10 64 位 |
| 处理器 | Intel x86-64 CPU |
| 显卡 | NVIDIA（英伟达）显卡，使用 Direct3D 12 后端 |

构建工具与具体检查结果见 [发布验证](docs/RELEASE_CHECK.md)。

## 当前进度

源码基于 2026-12-05 的原生开发主线，目标系统为 **iOS 17.3.1 / 21D61 / iPhone16,2**。开发记录中的最近一次完整回归为 344/344、基础回归为 26/26；发布整理后的实际检查见 [发布验证](docs/RELEASE_CHECK.md)。

已实现的能力包括 Mach-O 装载、ARM64 执行、真实 dyld 启动、线程和文件系统接口、应用数据容器、部分 UIKit 展示、Metal 图形及音频桥接。不同应用需要的系统接口不同；完整兼容范围仍在扩展。当前待办包括 JavaScriptCore 的 FJCVTZS、超文件末尾共享映射分页和部分系统服务响应路径。详见 [架构与状态](native/README.md)。

## 参与开发

从自建最小样例开始复现问题，按对应版本 XNU 与系统接口实现，完成回归后提交修改。提交中保留第三方版权标记，说明测试环境、结果和剩余问题。完整说明见 [贡献指南](CONTRIBUTING.md) 和 [第三方组件](THIRD_PARTY.md)。
