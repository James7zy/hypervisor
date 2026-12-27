# DM 被杀之后回收它的 VM：`hyper-dm --vmid N --reclaim`

> 日期：2026-12-24。关联：HV-6（Device Model 与 HSM）。设计与调查见 [spec](../superpowers/specs/2026-12-23-dm-reattach.md)，
> RED 调查报告在 `hv-artifacts/rk3588-gates/dmre/red/scope.md`。
> 改动只在 DM：hypervisor、hsm.ko、uapi 都不变。

## 问题（实测）

D 上 arm64 Linux 门禁实测 3 轮（`rk3588-gates/dmre/red/`），用 `kill -9` 杀掉 VM2 的 DM 之后：

- **VM 照常运行**：VM2 的 shell 照常回应，hv `sched` 里两个 vCPU 都是 RUNNING，`vm_list` 里 VM 2 仍是 on。
- **RAM 一直钉着**：Service VM 的 `HugePages_Free` 停在 0/64，VM2 的 128 MB 大页一直没有回来。
- **重新启动被拒绝**：同一个 vmid 再跑一次 `hyper-dm --vmid 2 --kernel …`，得到 `dm: vm2 create: Invalid argument`、rc=1。
  hypervisor 在 VM 不是 EMPTY 时拒绝 create。
- **有欠着的请求时是死结**：
  - VM2 读一次 DM 模拟的 ECAM（`od … 0000:00:00.0/config`）之后，这个 vCPU 一直是 `BLOCKED_IO io 2`，没人回答它。
  - 这时 HSM 的 STOP 和 DESTROY 都返回 EBUSY；pause 能成功，但 destroy 仍是 EBUSY，再 STOP 还是 EBUSY。
  - 只有再起一个仅附着的 `hyper-dm --vmid 2`，接管消费者、把请求按 unhandled 回答掉之后，destroy 才成功，HugePages 回到 64/64。
- **没有欠着的请求时**，测试工具 `hsm_test` 也能手动停掉并销毁 VM2，RAM 能回来。但它靠的是 `hsm_pick` 的“any running”捷径，
  不是产品接口。2026-12-26 补：这条捷径已关，没附着过的 fd 停 DM 模式的消费者回 `EPERM`；`--reclaim` 先 ATTACH 接管，不受影响（[HSM 随机测试](../superpowers/specs/2026-12-26-hsm-ioctl-fuzz.md)）。

所以 ADR-0038 和 ADR-0040 写的“DM 死后拿不回 VM 的 RAM”比实际情况更严重：RAM 能回来，只是产品里没有回收入口，
有欠着的请求时还需要先有人把请求回答掉。

## ACRN 的做法

读的是 Linux 的 ACRN HSM（`drivers/virt/acrn/`）和 `acrn-hypervisor`：

- `acrn_dev_release` 先调 `acrn_vm_destroy`，再无条件 `kfree(vm)`（`hsm.c:425-432`）。
- `hcall_destroy_vm` 只在 VM 已暂停时才销毁（`hypercall.c:266-277`）。一个还在运行的 VM 销毁失败后，`acrn_vm_destroy` 提前返回，
  `acrn_vm_all_ram_unmap` 不执行（`vm.c:67-73`、`:89`）。
- 所以 acrn-dm 被 SIGKILL 时，还在运行的 VM 成了孤儿，页一直钉到 Service VM 重启。ACRN 的 fd 按 VM 分，第二个 DM 也接不上去。

ACRN 既没有接管，也没有回收。我们在这之前就已经能手动回收；这一片把它变成产品里的一个命令。

## 改了什么

| commit | 内容 |
|---|---|
| `a1b0a857` | DM：`launch_reclaim`（`core/launch.c`），`main.c` 的 `--reclaim` 选项（只能和 `--vmid` 一起用），`vmmapi.c` 拆出 `vm_wait_quiesced`。5 个文件，+151/-5。 |
| `03302caa` | arm64 Linux 门禁、x86 DM 门禁的回收步骤；`vmmapi_test` 的回收用例；`hypercall_test` 钉住静态 VM 探测依赖的检查顺序；两份 gate initramfs 换成新 DM。 |

### `--reclaim` 做什么

1. **只收 DM 拉起的 VM**：
   - Service VM 看 `VM_QUERY` 的 bit 16，拒绝。
   - 静态 VM 用一次不会生效的 `SET_AFFINITY` 探测：带 PMU、不带实时。hypervisor 对静态 VM 回 EPERM，对 post-launched VM
     在任何生命周期状态下都回 EINVAL，两种回答都不改任何配置。回 EPERM 就拒绝（`not a post-launched VM`），回别的也按错误拒绝。
   - 空槽（lc 为 EMPTY）拒绝（`empty, nothing to reclaim`）。
2. **DM 还活着就拒绝**：先给这个 VM 登记一次生命周期事件（`SETUP_VM_EVENT_FD`）。活着的 DM 在启动 VM 之前就登记了，
   直到它的 HSM fd 关闭才释放，被杀也一样。（2026-12-26 补：别的进程销毁这个 VM 时登记也会结束，所以旧 DM 活着却与这个 VM 无关时，不再挡住新 VM 的 `--reclaim`；见 [VM 被别的进程销毁之后](../superpowers/specs/2026-12-26-vm-event-after-destroy.md)。）所以：
   - EBUSY：DM 还活着，拒绝（`its device model is still running`）；
   - 其他任何错误（包括没有 upcall 线的 ENODEV）也拒绝；
   - 登记成功：DM 已经不在。这份登记一直占着，直到销毁之前才放开，下一次启动就能拿到电源事件。
3. **接管并回答欠着的请求**：ATTACH（接管死掉的 DM 留下的消费者；实时 VM 的 DM 从来没有消费者，这时新起一个），再查一次状态，
   还在运行就 pause，然后进 `dm_run`：欠着的请求按 unhandled 回答，再 STOP 消费者。
4. **等静默，销毁**：`vm_wait_quiesced`，然后 `launch_stop`：`virtio_reset_all`、`vm_destroy`。destroy 成功之后 HSM 才解除固定，
   RAM 回到 Service VM。
5. 任何一步失败都报错，不释放任何东西。关掉 HSM fd 就放开了消费者，命令可以直接再跑一次。

### 为什么不做别的

- **完整接管，连同 virtio 设备状态**：ring 和 feature 的状态都在死掉的 DM 进程里，重建等于实现一次热迁移，不在这一片。
- **HSM 在最后一个 fd 关闭时自己暂停或销毁 VM**：和已经接受的接管设计冲突（kill -9 之后新 DM 接管并服务重新排队的请求），
  要改 GPL 模块，还会把“DM 一崩 VM 就没了”变成硬策略，ACRN 也不这么做。实时 VM 按设计可以在 DM 退出后继续运行，所以回收
  只能由操作者显式执行。

### 第 1 轮审查：FAIL

第一版的判断依据是“DM 还活着时 ATTACH 会得到 EBUSY”。这不成立：HSM 只在消费者运行时才回 EBUSY，而实时 VM 的 DM 从来
不附着，普通 DM 在创建和附着之间也没有消费者。所以第一版会**销毁一个 DM 还活着的实时 VM**。

- 审查在合入之前发现了这个问题（M1）。
- 用第一版 DM 跑新的测试，在 D 上复现了它：`--reclaim` 打印 `dm: vm2 attached, ABI 1.10`、`dm: vm2 destroyed`、rc=0，
  而 `kill -0` 显示 DM 还活着（`rk3588-gates/dmre/green/demo-olddm.log`）。
- 修正：改用生命周期事件的登记来判断 DM 是否还活着（上面第 2 步），并补了实时 VM 的正反两个门禁步骤。
- 第 2 轮审查：PASS with nits。

```mermaid
sequenceDiagram
    participant Op as 操作者
    participant R as hyper-dm --reclaim
    participant HSM as hsm.ko
    participant HV as hypervisor
    Op->>R: hyper-dm --vmid 2 --reclaim
    R->>HSM: VM_QUERY
    HSM->>HV: 查询
    R->>HSM: SET_AFFINITY(PMU，不带 RT)
    HSM->>HV: 探测
    HV-->>R: EINVAL（post-launched；静态 VM 回 EPERM）
    R->>HSM: SETUP_VM_EVENT_FD
    alt EBUSY：DM 还活着
        HSM-->>R: EBUSY
        R-->>Op: its device model is still running，rc=1
    else 登记成功：DM 已经不在
        R->>HSM: ATTACH（接管或新起消费者）
        R->>HSM: VM_PAUSE（还在运行时）
        HSM->>HV: 暂停
        R->>HSM: 回答欠着的请求（unhandled），STOP
        R->>HSM: 等静默
        R->>HSM: 放开事件登记
        R->>HSM: VM_DESTROY
        HSM->>HV: 销毁
        HV-->>HSM: 成功
        HSM->>HSM: 解除 RAM 固定
        R-->>Op: dm: vm2 destroyed，rc=0
    end
```

## 怎么用

```sh
# VM2 的 DM 被 kill -9 之后，VM2 还在跑、RAM 还钉着
hyper-dm --vmid 2 --reclaim      # 回收：成功时打印 "dm: vm2 destroyed"，rc=0
hyper-dm --vmid 2 --kernel …     # 之后照常重新启动
```

- `--reclaim` 只能和 `--vmid` 一起用，带任何启动类选项（`--kernel`、`--vcon` 等）都打印 usage，rc=2。
- 拒绝的情况都是 rc=1、不动 VM：DM 还活着（`its device model is still running`）、静态 VM 或 Service VM
  （`not a post-launched VM`）、空槽（`empty, nothing to reclaim`）。
- 一个由 DM 的 SIGTERM 留下继续运行的实时 VM，也用这个命令收回：它的 DM 已经退出，登记已经放开。

## 门禁

D 上的 QEMU（`rk3588-gates/dmre/gate2/sum`）。第一轮跑在 test `f3911b79` 上；`03302caa` 只把 `SCHED_PICKS` 里的 `rm` 改成 `{bb}rm`，再重跑了受影响的项：

| 项目 | head | 次数 | 结果 |
|---|---|---|---|
| `make test` | f3911b79 | 1 | rc=0，58 个场景 ALL PASS |
| `make test-linux` | f3911b79 | 2 | rc=0，`Linux XVM PASS` |
| `make test-linux` | 03302caa | 1 | rc=0，`Linux XVM PASS` |
| `make test-x86-dm` svm | f3911b79 | 2 | rc=0，`x86 DM PASS` |
| `make X86=vmx test-x86-dm` | f3911b79 | 2 | rc=0，`x86 DM PASS` |
| `make test-x86-linux` svm / vmx | f3911b79 | 各 1 | **rc=2**：`SCHED_PICKS` 用了裸 `rm`，x86 Service VM 里没有（`/bin/sh: rm: not found`），每次都失败 |
| `make test-x86-linux` svm / vmx | 03302caa | 各 1 | rc=0，`x86 Linux PASS (SVM)` / `(VMX)` |
| `make test-soak` | f3911b79 | 1 | rc=0，`SOAK PASS seconds=1801` |
| `optee-check dm_tee` | f3911b79 | 1 | rc=0 |
| 探针：OP-TEE 客户端回收 | f3911b79 + 临时探针 | 1 | rc=0，见「已知缺口」 |
| 探针：svm 直通回收 | f3911b79 + 临时探针 | 1 | rc=0，见「已知缺口」 |

- 本机（`sum.local`）：host-test rc=0（98 行 PASS、0 行 FAIL、san=0）；Python 自检和两个提交的 commit-msg 检查都 rc=0。
- 所有日志里的故障关键字（BUG、Oops、stall、lockup、hung、TimeoutError 等）都是 0 次。
- x86 的 QEMU 是 D 上打过补丁的 9.2.4（`b0ac6e0e`）。

门禁里的回收步骤：

- **arm64**（`run_linux_xvm_test.py`）：
  - DM 活着时 `--reclaim` 被拒绝，VM2 不受影响；VM1、VM0 被拒绝（`not a post-launched VM`）；带启动选项打印 usage。
  - `kill -9` DM，rc=137，VM2 的 64 页 2 MB 大页仍钉着；VM2 读一次 ECAM，`sched` 显示有一个 vCPU 是 `BLOCKED_IO`。
  - `--reclaim` 回答 `unhandled read 0x3f000000 size 4`，打印 `destroyed`，rc=0，HugePages 全部回来，VM2 回到 EMPTY。
  - 实时 VM2：DM 活着时被拒绝，之后 watchdog 复位仍由它的 DM 处理；DM 收到 SIGTERM 后 VM2 留下继续运行，再 `--reclaim` 销毁它。
- **x86**（`run_x86_dm_test.py`）：同样的流程，欠着的请求是 CF8/CFC 的端口访问，RAM 用 `MemFree` 的增量核对（不小于 120 MB）。
- **gate 镜像**：两份 initramfs 只有 `hyper-dm` 一个文件不同（arm64 `6535c410` → `f1a7b3db`，x86 `e1ff580d` → `62b36325`），
  旧的留作 `*.pre-reclaim`。

## 已知缺口

- **DM 在 VM_CREATE 和事件登记之间看起来不是活着的**：这几毫秒里（affinity、内存、设备），`--reclaim` 会销毁一个从未运行过的
  CREATED VM，那次启动随即在下一步失败。代码里有 `ponytail:` 注释：如果这中间以后有任何等待，就把登记挪到 `launch_create` 里。
- **“still running” 也可能是另一个 `--reclaim`**：另一个 `--reclaim` 正占着登记时，第二个也会打印 `its device model is still running`。
- **DM 自己关机时跑 `--reclaim`**：它可能抢先完成 destroy，这时 RAM 不经清零回到 Service VM（ADR-0038 的“别人销毁不清零”）。
  回收路径本身也不清零：死掉的 DM 的映射已经没了，Linux 会在下次 fault 时清零大页。代码里有 `ponytail:` 注释。
- **`--launch-test`（只用于门禁）不登记事件**，所以它拉起的 VM 不受这条保护。
- **静态 VM 的探测依赖 hypervisor 的检查顺序**：EPERM 要在其他检查之前返回。这个顺序现在由 `hypercall_test` 钉住。
  hypervisor ABI 1.12 之前不认 PMU 位，静态 VM 也会回 EINVAL；DM 只能看到 HSM 报的 1.10，所以不按 ABI 拒绝，代码里有 `ponytail:` 注释。
- ~~**没有在 RK3588 上跑过**，只在 D 的 QEMU 上验证。~~ 2026-12-24 补：`--reclaim` 已在 RK3588 上通过，两次上电都通过（`hv-artifacts/rk3588-gates/sdma/board/sum`，hypervisor `09deef80`）：DM 活着时被拒绝（`its device model is still running`，rc=1）；`kill -9` 之后 `--reclaim` 打印 `destroyed`，rc=0，HugePages 64 个全部回来（`HugePages_Free` 0 → 64）；VM2 随后又能启动。板上要同时换上当前的 `hsm.ko` 和 DM。
- **`--tee` 和直通的回收各只用临时探针在 D 上跑过一次**，没有固定的门禁步骤：
  - OP-TEE（dm_tee 固件，`gate2/probe-tee.log`）：DM 活着时被拒绝（rc=1）；`kill -9` 之后回收 rc=0，再回收一次得到 `empty`；作为 TEE 客户端重新启动后 xtest `40 subtests of which 0 failed`；OP-TEE 的 `Added guest 3` / `Removing guest 3` 成对出现。
  - 直通（svm 上的 edu，`gate2/probe-pt.log`）：实时 VM2 的 DM 活着时被拒绝；回收后 `PCI 0:6.0 quiesced` 从 2 行变成 3 行，设备能再 assign / deassign（rc 0）；重新启动后 edu 的 DMA 和 4 个中断都正常。
- 新 DM 仍然**不能接管**死掉的 DM 的设备，只能销毁 VM 再重新启动。
