# 开发入口

先阅读 README.md、FILE_INDEX.md、native/README.md 和 CONTRIBUTING.md。

- 当前主线为 native/ 的 C++ 核心和 src/studio/ 界面。
- 修改系统接口时，以匹配版本的 XNU 源码为依据，注释标明来源。
- 未实现行为报出名称或编号；测试使用独立样例记录实际结果。
- 通过 scripts/build_cpu.py 执行编译，图形及界面验证优先使用后台模式。
- app/、.build/、固件、SDK、用户应用与数据属于本地工作文件。
- 提交前运行 scripts/check_release.py，并维护第三方声明与构建说明。
