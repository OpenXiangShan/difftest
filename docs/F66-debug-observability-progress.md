# F66 GRHSIM 调试能力进度

| 阶段 | 结果 | 证据 |
| --- | --- | --- |
| 生产模型隔离 | 通过 | 普通模型与调试模型的生产对象保持一致，F66 香山模型逐对象比较无代码或重定位差异 |
| FST 波形 | 通过 | 纯 SV 和 FIRRTL + SV 香山模型 FST 读回通过 |
| 行、分支、FSM 覆盖率 | 通过 | `scripts/f66/check.py` 通过，包含合并、LCOV、暂停、重置和快照恢复 |
| 历史重建 | 通过 | `check-history` 通过，确定性寄存器可从初始化重建 |
| 不可恢复点 | 已标记 | `debug-unavailable.tsv` 记录删除状态、外部副作用和状态相关派生时钟等缺口 |
| 规则和脚本 | 通过 | `make check_grhsim_rules` 和 F65 脚本测试通过 |
| Wolvrix 测试 | 通过 | 126 项 CTest 全部通过，新增 reconstruction 测试通过 |

## 当前验证命令

以下命令从 wolvrix-playground 根目录运行。

```sh
source ./env.sh
make -f scripts/f66/Makefile build
make -f scripts/f66/Makefile check
make check_grhsim_rules
make -f scripts/f65/Makefile F65=ptmp/firrtl-ingest/F66 LABEL=scripts-final scripts
git diff --check
git -C grhsim-release/wolvrix diff --check
git -C testcase/xiangshan/difftest diff --check
```

## 已知限制

某些经过优化删除且没有稳定存储映射的寄存器、依赖外部副作用的表达式和状态相关派生时钟无法安全重建。这些点会输出为 `unavailable-*`，覆盖率摘要会显示 `incomplete coverage`。当前实现不重复执行 DPI，也不伪造缺失的观测值。
