# vITS 端到端：INVALL 重读配置表，DISCARD 丢弃、MAPTI 恢复

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/smmu.c`、`tests/svm/expect/smmu*.txt`

## 背景与决定

[vITS 端到端用例](2026-12-12-arm-vits-lpi-e2e.md) 的「不做」里留着 `MOVI`、`DISCARD`、`INVALL` 的端到端用例。
host 测试（`tests/host/vits_test.c`）覆盖了三条命令的解码，但真实的 MSI 路径（edu → SMMU → 物理 ITS → EL2 →
`vits_inject_msi`）上，`DISCARD` 之后 MSI 是否被丢弃、`INVALL` 之后缓存是否重读、下一次注入是否用新优先级，只有 QEMU 能看到。

决定（2026-12-12）：在同一个 VM1 第 4 步后面接着做 `INVALL` 和 `DISCARD`。`MOVI` 不做：VM1 配了两个 vCPU，但 smmu 用例只启动
vCPU0。进展记在 epic HV-3。时间盒半天。

## 设计

接在第 7 项之后（PMR 已回到 0xFF，LPI 缓存为 0x80）：

- 第 8、9 项：配置表改回 0xA1，发 `INVALL`（collection 0），PMR 0x90 下 edu 再发一次。100 ms 内不能进来；不重读时缓存
  仍是 0x80，会立刻进来。PMR 回到 0xFF 后，200 ms 内进来。
- 第 10 项：`DISCARD`（DeviceID 0x10，event 0）之后 edu 再发一次，100 ms 内不能进来（vITS 找不到 ITE，计入 dropped）。
- 第 11、12 项：再发一次 `MAPTI`，edu 再发，200 ms 内进来，且只进来一次。
- 第 10 项之后的检查号是两位数，`WRONG at check` 改为打印一位十六进制（10 = A）。
- 只测 `DISCARD` 删除映射，不测它能否撤回一个已被 PMR 挡在 LR 里的 LPI。`lpi_unpend` 只清 pending 集合，已列入 LR
  的那份留着；架构上这算不算已经交给 CPU interface，没有明确规定，用例不去固定这一点。
- 设计模式：不新增结构，沿用第 4 步的写法。

## 验证

- `make test-qemu-smmu`：普通、stage-1 被拒、桥后三种都通过，多出一行期望。
- 变异 A：`CMD_INVALL` 不调 `cfg_load`，打印 `WRONG at check 8`。
- 变异 B：`CMD_DISCARD` 不清 ITE，打印 `WRONG at check A`（第 10 项）。

## 不做

- `MOVI` 端到端：要在用例里 `CPU_ON` vCPU1、给它的 GICR 开 `EnableLPIs` 并 `MAPC` collection 1，留待后续。已由 [MOVI 端到端](2026-12-12-arm-vits-movi-e2e.md) 补上。
- `INVALL` 刷新已列入 LR 的副本（发 `INVALL` 时没有 LPI 在 LR 里；这条由 INV 一片的 host 测试覆盖）。
- `DISCARD` 撤回已列入 LR 的 LPI（见上）。
- RK3588 未跑（串口问题见 HV-3 评论）。
