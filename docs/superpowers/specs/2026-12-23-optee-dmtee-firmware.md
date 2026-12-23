# OP-TEE dm_tee 的 OUT_OF_MEMORY：gate 用错了固件

状态：完成。Jira：HV-34（OP-TEE 中介层，ARM）。只改了仓库外的 gate 脚本，仓库里只有本文档。

## 现象

- vhost 每个 vring 一个 call fd 那一片（[2026-12-23-x86-vhost-vring-call](2026-12-23-x86-vhost-vring-call.md)）的门禁里，`optee-check dm_tee` 返回 rc=1，`dm_tee: FAIL`。
  - VM2 两次启动都是 `XTEST rc=1`：`regression_1006` 报 `TEEC_ERROR_OUT_OF_MEMORY`（`regression_1000.c:626`）。
- 在 develop `0368d969` 上，以及 12-15 还通过的 `5c0da09e` 上，失败的方式都一样。所以当时记成了「环境问题」。

## 原因

- 不是环境问题，是 gate 调用错了。
- `hv-artifacts/remote-gate/optee-check.sh` 不带固件参数时默认用 `flash.bin`，那是 4 个 guest 的 OP-TEE 固件，只有 `dm_tee_full` 才默认用 `flash-g2.bin`。
- dm_tee 从一开始就是用 `flash-g2.bin` 跑的：[2026-12-15-dm-tee-client](2026-12-15-dm-tee-client.md) 写的命令是 `optee-check.sh <wt> dm_tee flash-g2.bin`。
- 4 个 guest 时，每个 guest 分到的 TA RAM 太小，xtest 跑不下。这和 [2026-12-09-optee-virt-guest-ta-ram](../../debug/2026-12-09-optee-virt-guest-ta-ram.md) 记录的是同一个机制。

## 证据（`rk3588-gates/`）

- **三次失败的日志**（`xvcall/gate/optee-dmtee.log`、`optee-dmtee-develop0368.log`、`optee-dmtee-old5c0da09e.log`）：
  - BL1、BL2、BL31 都是 `Built : 11:38:50, Dec  9 2026`，这是 `flash.bin` 的构建时间；本机 `hv-artifacts/optee/flash.bin` 的日期也是 12-09。
  - 每个日志里 `XTEST rc=1` 两次，`dm_tee: FAIL`。
- **重跑**（`tee/sum`、`tee/optee-dm_tee-g2-425324f9.log`）：

```
develop 425324f9 optee-check dm_tee flash-g2.bin rc=0 time=101s [optee-check: D slot 0, Music/hv-artifacts/wt/dmtee-g2.s0, ca]
```

  - BL1、BL2、BL31 是 `Built : 05:51:20, Dec 11 2026`；本机 `flash-g2.bin` 的日期是 12-11。
  - `regression_1001` 到 `1006` 每个都是 4 次 OK，`test cases of which 0 failed` 4 次，VM2 两次启动都是 `XTEST rc=0`，最后 `dm_tee: PASS`。
  - 安全世界日志在 `I/TC: Added guest 1` 之后，是 6 对 `Added guest 3` / `Removing guest 3`，也就是 ARARARARARAR。
  - 据协调者转述，这次用的是新的 DM `0e1c8f10`。日志里看不到 DM 的 sha，我没有核对。

## 修复（仓库外）

- `optee-check.sh` 的第 12 行改成：`case ${2:-} in dm_tee|dm_tee_full) FW=${3:-flash-g2.bin} ;; esac`。也就是说，dm_tee 和 dm_tee_full 不带固件参数时都默认用 `flash-g2.bin`。
- 改之前的版本备份为 `optee-check.sh.pre-dmteefw`，和新版只差这一行。
- 仓库里的代码和测试都没有改。

## 经验

- OP-TEE 相关的失败，先看日志里 `BL1: Built :` 那一行的日期，确认跑的是哪个固件：12-09 是 4 个 guest 的 `flash.bin`，12-11 是 `flash-g2.bin`。
- 「在旧的 head 上也一样失败」只能排除代码回归，不能排除 gate 调用本身的问题。
