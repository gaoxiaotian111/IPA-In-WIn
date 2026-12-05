# 从 Apple 固件准备 iOS 系统资源

当前版本对应 **iPhone16,2（iPhone 15 Pro Max）、iOS 17.3.1、21D61**。以下文件均保存在自己的本地 `.build/` 目录。

## 1. 下载原始 IPSW

文件名：`iPhone16,2_17.3.1_21D61_Restore.ipsw`，大小 **8,134,184,261 字节**。

[Apple 官方下载](https://updates.cdn-apple.com/2024WinterFCS/fullrestores/052-41172/862B5126-5F46-49BB-9437-28B5BEE781D5/iPhone16,2_17.3.1_21D61_Restore.ipsw)

[IPSW.me 版本索引](https://ipsw.me/iPhone16,2) 可查询机型与固件；实际下载地址为 Apple 域名。此版本的恢复签名状态与离线提取不同，本教程只提取文件。

SHA-256：

```text
696bb586dfe81b91b8690062826c8e8b2626074de1fb182e6e883550a2eb9fea
```

把下载文件放入 `.build/firmware/`，在项目根目录执行：

```powershell
.\.venv\Scripts\python.exe scripts\prepare_ios_inputs.py .build\firmware\iPhone16,2_17.3.1_21D61_Restore.ipsw --list
.\.venv\Scripts\python.exe scripts\prepare_ios_inputs.py .build\firmware\iPhone16,2_17.3.1_21D61_Restore.ipsw
```

第一条读取清单、打印路径。第二条校验完整 IPSW 的 SHA-256，并把系统镜像提取到 `.build/firmware/21D61/`。输出目录应为空；重新提取时可用 `--output` 指定另一目录。

## 2. 包内路径

IPSW 是 ZIP。`BuildManifest.plist` 的 `BuildIdentities → Manifest` 下，各条目的 `Info → Path` 指向实际文件：

| 清单键 | 21D61 路径 | 用途 |
| --- | --- | --- |
| `OS` | `087-41093-058.dmg` | 基础系统卷 |
| `Cryptex1,SystemOS` | `087-41301-059.dmg` | dyld 缓存和系统资源 |
| `Cryptex1,SystemTrustCache` | `Firmware/087-41301-059.dmg.trustcache` | Cryptex 原始 IM4P 信任缓存 |
| `StaticTrustCache` | `Firmware/087-41093-058.dmg.trustcache` | 固件静态信任缓存输入，保留备查 |

### Windows：共享缓存

用较新的 7-Zip 打开 `087-41301-059.dmg`，进入：

```text
System/Library/Caches/com.apple.dyld/
```

将里面的 **全部 `dyld_shared_cache_arm64e*` 文件** 放入 `.build/dyld-cache/iPhone16,2-21D61/`。包括主文件、`.01` 等子缓存、`.dylddata`、`.dyldlinkedit` 和 `.symbols`，保持原名且来自同一镜像。

也可在 PowerShell 中执行：

```powershell
$seven = 'C:\Program Files\7-Zip\7z.exe'
$cache = '.build\dyld-cache\iPhone16,2-21D61'
New-Item -ItemType Directory -Force $cache | Out-Null
& $seven e -tAPFS '.build\firmware\21D61\087-41301-059.dmg' 'System\Library\Caches\com.apple.dyld\dyld_shared_cache_arm64e*' "-o$cache"
```

在同一镜像内查找 `usr/lib/dyld`，提取到缓存目录，最终文件名为 `dyld`。如果该镜像没有独立 dyld，则从基础系统卷的 `usr/lib/dyld` 取得。运行器会核对其 UUID 与共享缓存。

### Windows：Cryptex 框架资源

镜像的部分资源使用 ZBM 压缩，普通 7-Zip 提取可能提示 `Unsupported Method`。项目导入器配合 libzbitmap 提取资源，并保存客体链接和权限：

```powershell
.\scripts\build_zbitmap.ps1
.\.venv\Scripts\python.exe scripts\import_cryptex_frameworks.py .build\firmware\21D61\087-41301-059.dmg .build\firmware\21D61\BuildManifest.plist --zbitmap .build\tools\libzbitmap\zbitmap.dll
```

导入器校验镜像 SHA-384，写入 `root/private/preboot/Cryptexes/OS/`，并生成 `cryptex-modes.tsv` 和 `cryptex-symlinks.tsv`。其中包含 WebKit、WebCore、JavaScriptCore 资源与独立系统动态库。libzbitmap 是独立 MIT 组件，脚本从固定上游版本下载。

## 3. 基础系统卷 rootfs.tar

基础系统卷需要保留 POSIX 权限和符号链接。可在支持 APFS 的 macOS 上，只读挂载同一固件中的 `087-41093-058.dmg`，再用项目脚本打包。Windows 编译和运行流程不变，这一步仅准备系统文件。

macOS 上安装 Python 3.12 或更新版本后，在终端中将路径替换为自己的位置：

```sh
mkdir -p /tmp/ipa-system-21D61
hdiutil attach -readonly -nobrowse -mountpoint /tmp/ipa-system-21D61 /path/to/087-41093-058.dmg
python3 /path/to/IPAStudio/scripts/pack_system_root.py /tmp/ipa-system-21D61 /path/to/rootfs.tar
hdiutil detach /tmp/ipa-system-21D61
```

脚本核对构建号，打包 `System`、`Library`、`usr`、`bin`、`sbin`、`private/etc` 及顶层链接。把生成的 `rootfs.tar` 复制到 Windows 缓存目录。macOS 提供解压后的文件内容，脚本保留权限和链接。

基础系统卷中的 `usr/lib/dyld` 也可在此取得。如果镜像存在 `usr/standalone/firmware/FUD/StaticTrustCache.img4`，可保留原始 IMG4，供可选的 `--static-trust-cache` 参数使用。固件里的 `.dmg.trustcache` 与 IMG4 包装不同，改扩展名不能互换；日常应用库启动无需指定这一可选参数。

## 4. Cryptex 信任缓存

编译运行器后执行：

```powershell
Copy-Item '.build\firmware\21D61\Firmware\087-41301-059.dmg.trustcache' '.build\native\Release\cryptex.trustcache'
```

应用库启动的运行器会从自身目录发现此文件。命令行也可以使用 `--cryptex-trust-cache` 显式指定。

## 5. 最终目录

```text
.build/
  native/Release/
    ipa-runner.exe
    cryptex.trustcache
  native-guest/
    IPAShim.dylib
    SceneHost.app/
  dyld-cache/iPhone16,2-21D61/
    dyld
    dyld_shared_cache_arm64e
    dyld_shared_cache_arm64e.01
    ...其余全部子缓存...
    rootfs.tar
    cryptex-modes.tsv
    cryptex-symlinks.tsv
    root/private/preboot/Cryptexes/OS/...
```

`rootfs.index`、翻译缓存和报告由运行器生成。核对缓存：

```powershell
.\.build\native\Release\dyld-cache-tool.exe info .build\dyld-cache\iPhone16,2-21D61\dyld_shared_cache_arm64e
```

再运行编译教程中的基础与完整回归。分享本项目时保留源码及上述取得步骤，系统资源继续保存在自己的本地工作区。
