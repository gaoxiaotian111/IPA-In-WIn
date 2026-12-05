# 使用教程

完成 [编译](BUILD_WINDOWS.md) 和 [系统资源准备](IOS_RESOURCES.md) 后，双击 `app/IPAStudio/IPAStudio.exe`。

## 导入与运行

将自己的 IPA 拖入窗口，或点击“导入 IPA”。等待解压完成，双击卡片或点击“启动”。应用在独立窗口运行；应用库提供搜索、收藏和视图切换。

运行器需要可执行的 iPhone ARM64 程序。可以先使用 TheosMake 编译的自有应用验证。如果可执行文件仍经过应用商店加密，装载器会报告加密映像；可先通过自建样例核对环境。

## 设置与文件

- 设置中选择设备预设、方向、逻辑尺寸、刷新率、窗口缩放及网络选项，重新启动应用后生效。
- 每个应用使用独立数据容器，同一应用再次启动时继续使用原容器。
- 右键卡片可打开安装目录，关闭应用后可修改自己应用的资源。
- 右键“注入动态库”管理自有 ARM64 dylib，下次启动由 dyld 加载。可使用 [TheosMake](https://github.com/lubaiovo/TheosMake) 编译。
- 卸载应用会弹出确认框，确认后清理安装目录和可归属的数据。

| 位置 | 内容 |
| --- | --- |
| `app/installed/` | 解压后的应用 |
| `app/sandboxes/` | 应用和虚拟设备数据 |
| `app/studio.json`、`app/settings.json` 等 | 应用库与显示设置 |
| `app/logs/` | 启动日志与报告 |
| `.build/host-cache/` | JIT 翻译缓存 |

应用容器分离文件路径和持久数据。运行应用时使用当前 Windows 用户的进程权限。

## 命令行

以独立系统样例为例：

```powershell
.\.venv\Scripts\python.exe scripts\build_native_dyld_sample.py
.\.build\native\Release\ipa-runner.exe .build\native-tests\signed\NativeDyld.app --dyld-cache .build\dyld-cache\iPhone16,2-21D61\dyld_shared_cache_arm64e --dyld-start --report .build\reports\example.json
```

UIKit 应用可通过场景宿主启动：

```powershell
.\.build\native\Release\ipa-runner.exe .build\native-guest\SceneHost.app --client-app 'C:\apps\MyApp.app' --dyld-cache .build\dyld-cache\iPhone16,2-21D61\dyld_shared_cache_arm64e --dyld-start --launchd-service com.apple.frontboard.systemappservices --shim .build\native-guest\IPAShim.dylib --window --device-state .build\devices\example --fast-faults -- dev.example.myapp
```

末尾的 bundle ID 与自己的 Info.plist 一致。联网加 `--network`，后台运行把 `--window` 换成 `--hidden-window`。设置 `IPA_D3D12_WARP=1` 可使用软件渲染。

启动失败时，可在应用库复制错误信息或打开本次日志。报告问题时提供首次报出的接口、运行参数和最小复现源码，并移除自己的账号、设备标识和个人路径。
