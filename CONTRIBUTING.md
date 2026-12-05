# 贡献指南

当前开发主线在 `native/` 和 `src/studio/`。`src/runtime/` 的早期 Python 实现保留作参考。

1. 以 `samples/native/` 或 `samples/host/` 中的独立样例复现问题。
2. 依据对应系统版本的公开源码或接口资料实现通用行为。系统调用编号、参数、布局、错误码与引用生命周期在注释中写明依据。XNU 参考版本为 [xnu-10002.81.5](https://github.com/apple-oss-distributions/xnu/tree/xnu-10002.81.5)。
3. 运行基础回归；系统行为改动继续运行完整回归；JIT 改动增加随机翻译器对照。
4. 记录可重复命令、实际结果与剩余问题。测试截图、运行报告和导入的应用保存在本地工作目录。

构建入口通过 `scripts/build_cpu.py` 降低优先级并为桌面保留至少 10% 的逻辑处理器。图形测试可使用 `IPA_D3D12_WARP=1`，界面自检使用 `QT_QPA_PLATFORM=offscreen`。

`native/dynarmic_ext/` 是 JIT 修改的维护位置。运行 `scripts/patch_dynarmic.py` 将修改同步到依赖目录，再构建。贡献者对其提交部分授予根目录 LICENSE 所列权利，保留已有第三方标记。

推送前运行 `python scripts/check_release.py`，并检查 `git status --short` 和待提交差异。新增依赖时同步更新 THIRD_PARTY.md。
