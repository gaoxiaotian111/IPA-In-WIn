# 原生核心

当前主线使用 C++20 与 dynarmic 执行 ARM64，通过原版 dyld 和匹配版本的 iOS 系统库装载应用。Windows 宿主提供内核接口、文件、网络、线程、图形、音频和输入。

## 组成

- `src/macho.cpp`、`loader.cpp`、`exec.cpp`：Mach-O 解析、装载与 dyld 启动。
- `src/guest_memory.cpp`、`kernel.cpp`、`mig.cpp`、`bsd.cpp`：客体内存、Mach 对象和 Darwin 系统调用。
- `src/kernel_files.cpp`、`root_volume.cpp`：本地应用容器与只读系统卷。
- `src/d3d12_*.cpp`、`air_*.cpp`：Metal 图形资源、命令和着色器的宿主实现。
- `guest/shim/`：由本项目编写的 Objective-C 桥接组件。
- `guest/scenehost/`：独立场景宿主。
- `dynarmic_ext/`：JIT 扩展及上游适配文件。

## 当前进度

本次源码快照对应 2026-12-05 第三十五阶段。历史开发记录中基础回归 26/26、完整回归 344/344。此次源码打包的构建与检查结果另见 [RELEASE_CHECK.md](../docs/RELEASE_CHECK.md)。

近期完成了非固定 mmap 高地址提示的一次低地址重试、部分套接字选项和单次发送标志、服务实例终止、IOSurface 元数据与共享像素、半精度浮点比较等能力。

当前明确待办：JavaScriptCore 的 FJCVTZS 指令；超文件末尾共享映射的分页与 SIGBUS 语义；部分同步系统服务查询；WebKit 完整可见渲染和更广泛应用兼容。某项独立测试通过表示对应测试路径已验证，应用级行为仍需逐项复测。

## 如何推进内核层

执行独立样例，定位首次缺失行为，查阅匹配版本 [XNU](https://github.com/apple-oss-distributions/xnu/tree/xnu-10002.81.5) 的调用编号、参数、结构和返回语义，再实现与回归。关键入口包括 `bsd/kern/syscalls.master`、`osfmk/kern/syscall_sw.c`、`osfmk/mach/*.defs` 与 `osfmk/arm/cpu_capabilities.h`。

接口实现面向通用行为。样例记录数值、像素、退出原因和超时；性能记录保留相同输入与执行参数。完整命令见 [Windows 编译与验证](../docs/BUILD_WINDOWS.md)。
