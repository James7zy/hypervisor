# HV-004 暂停执行确认：T3 QEMU 场景验收记录

> 版本：`dev` @ `312365b`（2026-11-27）。范围：HV-004 第二刀的 T3 QEMU 侧场景 1–3。
> 这不是独立测试专家的验收报告；独立复跑、真机与 `make test-linux` 见末节。
> 设计依据：[确认设计](../superpowers/specs/2026-11-09-hv004-pause-confirmation-design.md)、
> [实施计划](../superpowers/plans/2026-11-09-hv004-pause-confirmation.md)、
> [ADR-0028](../adr/0028-pause-request-vs-execution-confirmation.md)。

## 结论与边界

**T3 的三个 QEMU 场景在 `make test` 中有可复跑证据，12 轮外部 oracle 全部通过；未发现生产缺陷。**
执行确认（bit33）不再只由 guest 自证：QMP 从 QEMU 外部读目标真实 backing PA，证明目标冻结时
Service 仍在同一窗口推进。**不关闭 H-107**：确定性 CPU_ON/pause 交错仍由 host 测试承担，
`make test-linux` 与独立验收未完成。

## 改动与提交

| 提交 | 内容 |
|---|---|
| `4e67cb8` | `hcall`：PAUSE 后轮询 bit33，RESUME 后断言清除 |
| `d0aee6b` | ADR-0028：请求 / 执行确认 / 资源静止三分；补 ADR 索引 0018–0028 |
| `bcaf996` | 外部 QMP oracle：新 SVM case + runner，dual 3 轮，纳入 `make test` |
| `8095fc6` | 同一 oracle 跑 `svm_xvm2` 共享核 3 轮 |
| `197de31` | `pause_smp`：两个 Service vCPU + 暂停/恢复/重复拒绝，共享核 3 轮 |
| `37410b6` | `pause_timer`：目标每次推进来自虚拟定时器唤醒，3 轮 |
| `312365b` | `pause_dual`：目标 CPU_ON 自己的 secondary，两个 vCPU 计数都要冻结，3 轮 |
| `a020b9e` | 修 review S3：`sched_test` 补全头文件依赖，避免旧二进制假绿 |

## Oracle 工作原理

guest 在各自授权 RAM 的固定 IPA 写计数页；runner 通过 QMP `human-monitor-command`
执行 `xp /1xg` 读取真实 backing PA，按 Service 发布的阶段字采样。

```mermaid
sequenceDiagram
    participant Q as QMP runner（QEMU 外）
    participant S as Service VM
    participant T as 目标 VM
    S->>S: 发布 RUNNING，Service 计数持续递增
    Q->>Q: 读 phase + 两个计数：都增长
    S->>S: HC_VM_PAUSE，轮询 QUERY 直到 bit33
    S->>S: 发布 HOLD，Service 计数继续递增
    Q->>Q: 同一 HOLD 窗口内：目标计数冻结、Service 计数增长
    S->>S: HC_VM_RESUME，发布 RESUMED
    Q->>Q: 目标计数恢复增长
```

判红条件（runner 自检覆盖）：全机停顿（Service 也冻结）、目标仍在跑、HOLD 窗口中途失效、
第二个目标计数仍在跑。

## 门禁结果（实际运行）

- `make clean && make test`：exit 0，0 条 FAIL，22 条 `ALL PASS`（含 4 项静态检查 + 18 个
  expect 场景）；外部 oracle 12 轮 PASS（dual / xvm2 / timer / dual-vCPU 各 3 轮）；
  `pause_smp` 3 轮 PASS；受控红 `pause_fault` 1 轮 PASS（guest 被拒的 PAUSE 使 oracle
  如预期判红）；runner 自检 PASS。clean 构建排除了增量假绿。
- `make host-test`：exit 0；`pause_confirmation` 342 断言、`sched`、`hypercall` 等全部通过。
- **独立测试专家复跑**（未改代码；`9eecc5c` 与修复后 `fcbf45c` 各一轮）：上述命令全部
  exit 0，无 FAIL、无 flake；独立 `BUILD_DIR` 从当前源码构建 + oracle 3/3 PASS。
  `make test-linux` exit 2，实测确认是 `/tmp/initramfs.cpio.gz` 缺失，Linux 流程未启动。
- QMP 原始回复按场景保存在
  `build/pause-confirm-logs/{dual,xvm2,timer,dual-vcpu}/round-N.qmp.log`，QEMU 串口日志同目录。
- 环境：Arm GNU Toolchain 13.3.Rel1，QEMU 9.2.4。

## 独立复跑发现并已修复

| 发现 | 修复 |
|---|---|
| guest 的 PAUSE/RESUME 错误只打印、不改 phase，oracle 可能漏过 | `fcbf45c`：错误即发布 `PHASE_FAIL` 并 park；runner `wait_phase` 见 FAIL 即失败；自检新增该用例 |
| 未保存 QMP 原回复（spec 要求） | `fcbf45c`：每轮写入 `round-N.qmp.log`；socket 临时目录每轮清理 |
| RUNNING 窗口 0.5 s，慢环境可能误报 | `fcbf45c`：放宽到 1.0 s |
| 四个 oracle 场景共用一个日志目录，后者覆盖前者 | `fd61577`：每个 Makefile 目标传独立 `PAUSE_CONFIRM_LOG_DIR` |

## 未完成 / 风险

- `make test-linux`：**通过**。按
  [Linux gate 重建 devlog](../devlog/2026-11-06-linux-gate-rebuild.md) 重建 initramfs
  （相对软链，2026-11-27 修订），更新 `tests/linux-gate.sha256` 第 2 行后
  `boot/topology/console: PASS`、`Linux XVM PASS`。Image 哈希未变。
- **rc 故障注入**：`pause_fault` 让 Service 暂停自己（被拒），guest 发布 `PHASE_FAIL`，
  `test-qemu-pause-fault` 反转 runner 退出码，断言 oracle 确实判红。RESUME 错误未单独
  注入，走同一 `PHASE_FAIL` 路径。
- 场景 3 的确定性 CPU_ON/pause 竞态由 `tests/host/pause_confirmation_test.c` 承担；QEMU 侧
  只做功能冒烟，不重复证明。
- 真机、缓存一致快照、资源回收（RAM/页表/VMID）不在本片范围。
