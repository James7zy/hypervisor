# Jira HV-1 下的切片：x86 同一 VM 的 vCPU 共用 pCPU

状态：完成（结果见文末）

## 背景

- ARM 的 Linux 门禁让 VM2 带四个 vCPU，按 `--cpu_affinity 2,3,2,3` 两两共用 pCPU，四个 CPU 都上线，
  网络正常（`tests/run_linux_xvm_test.py`「VM2 with four vCPUs on pCPUs 2,3,2,3」）。
- x86 不允许这样做：`vintr.c` `start_ap` 发现目标与兄弟 vCPU 绑在同一个 pCPU 上，就打印
  `shares pCPU%u with a sibling: no SIPI`，不启动它。原因写在 `svm.c` `vm_arch_create` 的 `ponytail:`：
  - 同一 VM 的 vCPU 共用一个 ASID；
  - `vcpu_arch_resume` 不刷 TLB；
  - 所以兄弟在同一个 pCPU 上切换时，后一个会命中前一个的线性地址翻译。
  - 解除条件写的是"每 vCPU 一个 ASID，或者补一次 flush"。
- VMX 的 VPID 已经按 vCPU 分配，`start_ap` 的拒绝只是"保持同一规则"。

这是 x86 相对 ARM 的调度功能缺口，QEMU 上可复现。

## 设计

模式对照：沿用现有的"按需刷新"写法（`vm_arch_mem_region` 置 `VMCB_TLB_CONTROL`），不引入 ASID 分配器。
放弃"每 vCPU 一个 ASID"：它要改 ADR-0037 的 vmid = ASID 约定，并扩大 ASID 用量；按切换刷新只在
兄弟共用 pCPU 时才有代价。

1. **SVM**：每个 pCPU 为每个 VM 记住它上一次进入 guest 的 vCPU（`last_entered[NR_CPUS][NR_VMS]`）。
   这次进入的 vCPU 若与该 VM 在这个 pCPU 上的上一个不同，进入前把 `VMCB_TLB_CONTROL` 设为按 ASID 刷新
   （没有 flush-by-ASID 时刷全部），与 `vm_arch_mem_region` 的写法一致。
   （审查 M1 修正：最初写的是"每个 pCPU 只记一个、换到别的 VM 不需要刷新"，这是错的。
   A → 别的 VM → 同 VM 的 B 这个序列里，别的 VM 的 ASID 不会清掉 A 留下的翻译，必须按 VM 记录。）
2. **VMX**：VPID 已按 vCPU 区分。VPID 不可用时（`invvpid_type == 0`），每次 VM entry/exit 都会刷线性映射。
   RED 要确认是否还有别的按 pCPU 共享的状态需要处理（VMCS 已按 `[vm][vcpu][pcpu]` 分页）。
3. **`start_ap`**：去掉兄弟共用 pCPU 的拒绝。`svm.c` 的 `ponytail:` 改写成剩余的限制。
4. 其余按 pCPU 的状态（LAPIC timer 队列、posted-interrupt 通知、`vlapic` kick）由 RED 逐项确认对同一 VM 的
   兄弟是否成立：它们今天已经支持不同 VM 的 vCPU 共用一个 pCPU。

## 验收

- x86 DM 门禁（`run_x86_dm_test.py`，VMX 与 SVM）新增一个场景：VM2 带四个 vCPU，`--cpu_affinity 2,3,2,3`。
  - 四个 CPU 都上线（`online` 为 `0-3`）。
  - 每个 CPU 上 `taskset` 跑一个任务。
  - 在 guest 里跑一个跨 CPU 的内存压力（例如四个 CPU 上同时写读并校验各自的区域），用来暴露 TLB 串用。
  - hypervisor 日志不出现 `shares pCPU`。
- 若 RED 能做出 SVM 不刷新时稳定失败的用例，作为 RED 证据。
- 现有 x86 门禁全部不变；arm64 不受影响。

## 不做

- 每 vCPU 一个 ASID、ASID 分配器、vCPU 迁移。
- 静态 VM（VM0/VM1）的 affinity 配置改动。

## RED 修正（2026-12-22，RED 测试 1662020c，原型 hv-artifacts/share/prototype.patch）

- **第二个阻碍在 DM**：x86 DM 的 MADT 写死 `.ncpus = GUEST_NR_VCPUS`（2），guest 只看到两个 CPU。
  - 改法：取 `ctx->nr_vcpus`，没给时回退到 2，与 arm64 一致。
  - 门禁 initramfs 的 `bin/hyper-dm` 要按换镜像流程更换，并重新 pin。
- **改前的行为**：`start_ap` 的拒绝循环遍历的是所有已配置的 vCPU。所以即使只启动两个 CPU，vCPU1 也会因为 vCPU3 绑在 pCPU3 上而被拒绝。
- **审计结论**：只有 SVM 的 ASID 需要处理。
  - VMX：VPID 按 vCPU 分配，VMCS 按 `[vm][vcpu][pcpu]` 分页，posted-interrupt 描述符按 vCPU 各有一份。
  - 两边都已经支持不同 VM 的 vCPU 共用 pCPU，同一 VM 的兄弟走的是同一条路径，包括 LAPIC timer、kick 和 INIT/SIPI 字。
- **SVM 刷新**：
  - 每个 pCPU 记住上一个进入 guest 的 vCPU（`last_entered[NR_CPUS]`）。
  - 在 `vcpu_arch_run` 里、`svm_run` 之前：如果这次进入的是同一 VM 的另一个 vCPU，并且 `TLB_CONTROL` 为 0，就置为 `flush_by_asid ? 3 : 1`。只在为 0 时才置，所以不会削弱 load 时已经要求的全刷。
- **刷新无法在门禁上证伪**：QEMU TCG 在 VMRUN 时加载 CR3，而在分页开启时这一步总会 `tlb_flush()`；nested KVM 下兄弟共用 VPID 也没有出错。
  - "不刷新"和"只在换 VM 时刷新"两个变异体都存活。
  - 决定：照样保留刷新。依据是 APM 的 ASID 语义，以及真 AMD 硬件确实需要它。这条正确性靠审查保证，记为已知缺口，不为它造测试钩子。
- **验收**：DM 门禁新增 VM2 四 vCPU `2,3,2,3` 场景。
  - `online` 为 `0-3`。
  - 四个 CPU 并发做内存校验 10 s，全部通过。
  - CPU2 做一轮下线、上线。
  - 不出现 `shares pCPU`。
  - "保留拒绝"的变异体被杀掉。

## 结果

- **提交**：
    - RED 测试 `1662020c`（12-21 18:20）。
    - GREEN `197fb1e6` / `ecba84fc`（19:06–19:09），第 1 轮门禁跑在这一版上。
    - 修审查 M1 之后，最终是 feat `0d6f9895`、test `3b771ef4`（19:52），提交信息也随之改了。
- **日志**：`hv-artifacts/rk3588-gates/share/`（`red/`、`gate/`、`r2/`）。
- **RED**（`red/`）：
    - **探测**：DM 的 MADT 写死 2 个 CPU。在 develop 上：
        - 用旧 DM 时，`start_ap` 拒绝 vCPU1（`vCPU1 shares pCPU3 with a sibling: no SIPI`），guest 只起来 1 个 CPU；
        - 换上新 DM（`red-newdm-*`）后，vCPU1、vCPU2、vCPU3 都被拒绝，guest 仍然只有 1 个 CPU（`x86 guest up: 1 cpu`）。
    - **审计**：只有 SVM 的 ASID 需要处理，见上面“RED 修正”。
    - **变异**：
        - “保留拒绝”被抓到：`x86 guest up: 1 cpu`。
        - 三个刷新相关的变异都存活，DM 门禁 `none bad`、rc=0：svm 的“不刷新”、svm 的“只在换 VM 时刷新”、vmx 的“兄弟共用 VPID”。原因是 QEMU TCG 每次 VMRUN 加载 CR3 时都会刷 TLB；nested KVM 下兄弟共用 VPID 也没有症状。
- **换镜像**：
    - x86 门禁的 initramfs 从 `b1aac552` 换成 `0a5c3d6e`，pin 随 test 提交一起改。
    - 逐个成员对比，只有外层的 `bin/hyper-dm` 变了（`0767fc78` → `0fc39618`），里层 guest 的 initramfs 没动。
    - 本机的备份是 `hv-artifacts/archive/linux-gate-backup/x86-initramfs.cpio.gz.pre-sharedm`（sha `b1aac552…`）。D 上的备份据协调者已做，我没有核对。
- **第 1 轮门禁**（`ecba84fc`，`gate/sum`）：13/13 rc=0。验收 5 项，关卡② 8 项。

```
head ecba84fc make X86=vmx test-x86-dm rc=0 time=209s [on-D-s0]
head ecba84fc make test-x86-dm rc=0 time=344s [on-D-s1]
head ecba84fc make X86=vmx test-x86-linux rc=0 time=224s [on-D-s1]
head ecba84fc make X86=vmx test-x86-dm rc=0 time=249s [on-D-s0]
head ecba84fc make test-x86-linux rc=0 time=306s [on-D-s0]
head ecba84fc make test-linux rc=0 time=343s [on-D-s1]
head ecba84fc make test rc=0 time=844s [on-D-s0]
head ecba84fc make host-test rc=0 time=9s [local]
head ecba84fc rk3588 build rc=0 time=5s [local]
head ecba84fc make test-x86 rc=0 time=123s [on-D-s0]
head ecba84fc make X86=vmx test-x86 rc=0 time=115s [on-D-s1]
head ecba84fc make X86=vmx test-x86-dm rc=0 time=216s [on-D-s1]
head ecba84fc make test-x86-dm rc=0 time=327s [on-D-s0]
```

  - **新场景**：5 次 DM 运行都打印 `VM2 with 4 vCPUs on pCPUs 2,3,2,3: … online 0-3; pinned 1 MiB copy checks for 10 s, runs per CPU […], none bad; CPU2 offline and online; DM exit 0`。
      - 每个 CPU 跑的次数：vmx 1065–1385，svm 159–176；
      - CPU2 的下线、上线都有 `VM2 INIT vCPU2: waiting for SIPI` → `VM2 SIPI vCPU2 at 0x99000`；
      - `shares pCPU` 0 次；
      - 除了既有的 IOMMU DMA 隔离用例的 `DMA blocked … (fault N)`，没有 fault 行。
  - **既有场景**：与 init 第 2 轮相同（据协调者）。
  - **其余**：
      - `make test` 58 项 ALL PASS；
      - `test-linux` 报 `Linux XVM PASS`；
      - `test-x86`：svm 13 项、vmx 11 项通过；
      - host-test 的 `vlapic` 543 条断言。
- **审查**：第一次 FAIL，有一个 Major（M1）。
    - **M1**：`last_entered` 只按 pCPU 记一个。同一 pCPU 上出现 vCPU0 → 别的 VM → vCPU2 这个序列时，会跳过刷新。用 `--cpu_affinity 0,1,0,1` 就能走到。这是架构师的设计错误。
    - **修法**：按 pCPU、按 VM 记录（`last_entered[NR_CPUS][NR_VMS]`，见“设计”第 1 项），折入 `0d6f9895`，提交信息也改了。复审 PASS。
    - **审查方还发现一个既有缺陷**，记为下一片：
        - SVM 在 `svm_run` 之后把 `TLB_CONTROL` 写回 0。如果 vCPU 在 guest 里时，`vm_arch_mem_region` 从另一个 pCPU 要求了一次 NPT 刷新，这次请求会被清掉。
        - 没有任何东西 kick 这个 vCPU，所以 unmap 之后的这次刷新就丢了。
- **第 2 轮门禁**（`3b771ef4`，`r2/sum`）：只跑 SVM，4/4 rc=0。

```
head 3b771ef4 make test-x86 rc=0 time=112s [on-D-s0]
head 3b771ef4 make test-x86-dm rc=0 time=315s [on-D-s1]
head 3b771ef4 make test-x86-linux rc=0 time=300s [on-D-s0]
head 3b771ef4 make host-test rc=0 time=9s [local]
```

  - **VMX 结果沿用**：两轮的 vmx stub 镜像逐字节相同（`stub-sha.txt`：vmx `79f5b4e8…`、vmxpf `ca0aeed4…`）。svm 的 sha 从 `9336f32a…` 变成 `bf330a48…`，因为 M1 改的是 `svm.c`。
  - **结果**：
      - `test-x86` svm 13 项通过；
      - 共用 pCPU 那一行的次数是 `[160, 157, 159, 160]`，`none bad`；
      - DM 日志与第 1 轮相比没有差异行（据协调者）；
      - svm xlin 的 rng 是 1995 次 ioeventfd、127680 B；
      - host-test 的 `vlapic` 543 条断言。
- **已知缺口**：
    - SVM 的刷新在 QEMU 上无法证伪，要等真 AMD 硬件。
    - 没有每 vCPU 一个的 ASID，没有 ASID 分配器，不支持迁移。
    - 上面那个既有的 NPT 刷新丢失缺陷。
