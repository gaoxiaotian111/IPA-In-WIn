# 发布到 GitHub

把本目录作为仓库根目录，README.md、LICENSE、native/ 等应直接位于仓库顶层。

## 首次提交

在本目录打开 PowerShell：

```powershell
git init
python scripts/check_release.py --verify-manifest
git status --short
git add --dry-run .
git add .
git commit -m "Publish IPA Studio source"
git branch -M main
```

源码清单记录发布时各文件的 SHA-256。修改源码后，`--verify-manifest` 会报告清单变化；一般后续提交使用 `python scripts/check_release.py` 检查即可，并按新版本更新清单。

在 GitHub 新建空仓库，保留本目录已有的 README、LICENSE 和 .gitignore。将页面提供的仓库地址替换到下面的命令中：

```powershell
git remote add origin https://github.com/lubaiovo/IPA-In-WIn.git
git push -u origin main
```

仓库简介建议写为：`Windows 上的实验性 iOS ARM64 运行环境；非商业源码开放，衍生作品源码共享。`

## 后续版本

保留根目录 LICENSE 和 THIRD_PARTY.md，提交源代码、构建脚本与文档。`.build/`、`app/` 和固件等本地输入已由 .gitignore 排除。若发布编译版，另行整理 Qt 等组件的许可文件及对应源码取得方式。

许可证含非商业条件，GitHub 可能把它显示为自定义许可证；以仓库内 LICENSE 全文为准。该许可属于 source-available，而不是 OSI 定义的开放源代码许可证，相关定义见 [Open Source Definition 第 6 项](https://opensource.org/osd)。
