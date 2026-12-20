# F66 GRHSIM 调试能力计划

## 任务范围

为 DiffTest 使用的 GRHSIM 模型增加可选 FST 波形、行覆盖率、分支覆盖率和状态机覆盖率。调试信息由独立前端会话重建，生产模型的调度、存储布局和 `eval()` 热路径保持不变。允许对经过优化删除、且没有可靠状态映射的点报告不可用。

范围包括 `grhsim-release/wolvrix` 的调试重建与报告生成、`grhsim-release/bin/grhsim` 的 CLI、`testcase/xiangshan/difftest` 的构建和运行开关，以及对应文档和小模型回归。

## 设计要点

- 普通生成先按原流程生成生产模型。
- 请求波形或覆盖率时，第二个前端会话重建观察器，观察器保存临时值、边沿历史和计数器。
- DPI 和 system function 不在观察器中重复执行。
- `--debug-history` 只对可证明为确定性、输入驱动的被删除寄存器启用历史重建。
- 无法恢复的点写入 `debug-unavailable.tsv`，报告标记为 `unavailable-*` 并显示统计不完整。

## 阶段与命令

以下命令从 wolvrix-playground 根目录运行。

### 阶段 1：构建和单元测试

```sh
source ./env.sh
make -f scripts/f66/Makefile build
make -f scripts/f66/Makefile check
```

通过条件是构建成功，F66 小模型回归成功，波形和三类覆盖率输出可读。

### 阶段 2：规则和生成脚本

```sh
source ./env.sh
make check_grhsim_rules
make -f scripts/f65/Makefile F65=ptmp/firrtl-ingest/F66 LABEL=scripts-final scripts
```

通过条件是规则表校验通过，脚本测试全部通过。

### 阶段 3：DiffTest 模式

使用现有 XiangShan 输入分别验证普通模式、`EMU_TRACE=fst`、`EMU_COVERAGE=1` 和快照恢复。通过条件是 CoreMark 到达 GOOD TRAP，提交、计时器、DRAMsim3 和 FST 检查与基线一致。

## 最终验收

```sh
git diff --check
git -C grhsim-release/wolvrix diff --check
git -C testcase/xiangshan/difftest diff --check
```

验收同时检查生产模型的对象代码和重定位没有因为调试开关改变。不可恢复点保留在报告中，不从百分比中静默删除。

## 阶段 4 覆盖率文件与离线报告

保留 GRHSIM 原始计数和显式输出路径，将默认名称改为每进程独立的
`*.grhsim.coverage.dat`。在 grhsim.mk 增加 coverage 目标，限制默认
输入到当前后端。报告工具在 release 仓库实现，仿真过程中不读取源码。
通过条件是新旧报告一致、未覆盖与全量标注可切换、HTML 能离线查看。
从 playground 执行以下测试。

```sh
make -f scripts/f66/Makefile check-adapter
make -C grhsim-release test-coverage
```
