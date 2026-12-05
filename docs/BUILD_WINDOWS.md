# Windows 编译教程

## 1. 安装工具

- Windows 10 / 11 x64，支持 Direct3D 12 的显卡，或使用 WARP 软件渲染。
- [Visual Studio 2022 / Build Tools](https://visualstudio.microsoft.com/downloads/)：勾选“使用 C++ 的桌面开发”，安装 MSVC x64/x86、Windows SDK、CMake 和 Ninja。
- [Python](https://www.python.org/downloads/windows/) 3.12 或更新版本，加入 PATH。
- [7-Zip](https://www.7-zip.org/)，默认安装到 `C:\Program Files\7-Zip`。
- [TheosMake](https://github.com/lubaiovo/TheosMake)：打开管理器，安装环境，再运行 `theosmake doctor` 检查。

建议把源码放到较短的目录，例如 `C:\src\IPAStudio`。完整准备固件、系统卷和构建输出，建议预留 40 GB 以上磁盘空间。

## 2. Python 与源码依赖

在项目根目录打开 PowerShell。执行策略仅用于当前进程：

```powershell
Set-ExecutionPolicy -Scope Process Bypass
py -3 -m venv .venv
.\.venv\Scripts\python.exe scripts\prepare_source_deps.py
```

脚本下载并校验固定版本 dynarmic、Boost 和 miniz，随后应用 `native/dynarmic_ext/` 中的修改。其余图形依赖由构建脚本准备到 `.build/native-deps/`。原生构建和回归使用 Python 标准库；`requirements-legacy.txt` 仅用于早期 Python 实现。

已有三个完整归档时，可加 `--archives C:\downloads\ipa-deps`，校验采用相同 SHA-256。首次准备从空的依赖目录开始；再次运行会复用该脚本管理的目录。

## 3. 配置 TheosMake

在 TheosMake 管理器中查看环境安装路径，将 `THEOS_HOME` 设置为运行环境根目录。下列路径是示例，应替换为自己的位置：

```powershell
$env:THEOS_HOME = 'C:\tools\TheosMake'
$env:IPHONEOS_SDK = "$env:THEOS_HOME\theos\sdks\iPhoneOS16.5.sdk"
Test-Path "$env:THEOS_HOME\toolchain\windows\iphone\bin\clang.exe"
Test-Path "$env:THEOS_HOME\bin\ldid.exe"
Test-Path $env:IPHONEOS_SDK
```

三个检查应输出 `True`。项目也识别 `THEOSMAKE_HOME`；若只设置 `THEOS`，应使其指向同一环境下的 `theos` 目录。安装方式见 [TheosMake 文档](https://github.com/lubaiovo/TheosMake)。

客体组件基于 iPhoneOS 16.5 SDK 编译，运行系统使用 17.3.1。SDK 提供头文件与链接输入，运行时文件另按 [系统资源教程](IOS_RESOURCES.md) 准备。

## 4. 编译

```powershell
.\scripts\build_native.ps1
.\.venv\Scripts\python.exe scripts\build_guest_shim.py
.\.venv\Scripts\python.exe scripts\build_scene_host.py
.\scripts\build_studio.ps1
```

| 输出 | 位置 |
| --- | --- |
| 原生运行器 | `.build/native/Release/ipa-runner.exe` |
| 缓存检查工具 | `.build/native/Release/dyld-cache-tool.exe` |
| 客体桥接库 | `.build/native-guest/IPAShim.dylib` |
| 场景宿主 | `.build/native-guest/SceneHost.app/` |
| Windows 应用库 | `app/IPAStudio/IPAStudio.exe` |

`build_studio.ps1` 自动下载 Qt Base 6.8.3，也可用 `-QtRoot 'C:\Qt\6.8.3\msvc2022_64'` 指定已有的 MSVC Qt SDK。构建脚本会为桌面保留至少 10% 的逻辑处理器。

## 5. 验证

基础样例无需 Apple 系统卷：

```powershell
.\.venv\Scripts\python.exe scripts\build_native_samples.py
.\.venv\Scripts\python.exe tests\verify_native.py
```

完整系统回归需要先完成系统资源准备。运行时间较长；WARP 使用 CPU：

```powershell
$env:IPA_D3D12_WARP = '1'
.\.venv\Scripts\python.exe tests\verify_native_dyld.py --shim .build\native-guest\IPAShim.dylib
```

JIT 修改增加随机对照：

```powershell
.\.venv\Scripts\python.exe tests\verify_translator.py --seeds 6
```

应用库后台自检：

```powershell
$env:QT_QPA_PLATFORM = 'offscreen'
.\app\IPAStudio\IPAStudio.exe --self-test --screenshot .build\reports\studio.png
Remove-Item Env:QT_QPA_PLATFORM
```

报告保存在 `.build/reports/`。发布包实际执行过的检查见 [RELEASE_CHECK.md](RELEASE_CHECK.md)。

## 常见问题

| 提示 | 处理 |
| --- | --- |
| 缺少 dynarmic / Boost / miniz | 运行 `prepare_source_deps.py` |
| 缺少 clang / SDK | 核对 TheosMake 路径和环境变量 |
| 找不到 MSVC / CMake | 安装 Visual Studio C++ 桌面开发组件 |
| 缺少 DXC | 安装包含 `dxc.exe` 的 Windows SDK；测试从 SDK 的 x64 目录查找 |
| Qt 解压失败 | 安装 7-Zip，或传入 `-QtRoot` |
| 基础回归缺少样例 | 先运行 `build_native_samples.py` |
| 缺少系统资源 | 核对系统资源教程中的目标目录 |
