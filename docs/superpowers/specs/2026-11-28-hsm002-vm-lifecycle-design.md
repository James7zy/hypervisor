# HSM-002a：VM query/pause/resume ioctl（静态模型子集）

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-110](https://linear.app/jamestam/issue/H-110/hsm-002-vm-生命周期管理)。
> 前置：HSM-001（`/dev/acrn_hsm` + version ioctl）已合入。

## 背景与事实

项目的 VM 生命周期是 **静态两 VM**（ADR-0014）：`vm[]` 在启动时构建，没有
create/destroy/start/reset 的 hypercall。已有的生命周期能力是：

| hypercall | id | 语义 |
|---|---|---|
| `HC_VM_QUERY` | `0x87000100` | `a1=vmid`，`x1` = vmid[15:0] / service[16] / online[31:17] / paused[32] / quiesced[33] |
| `HC_VM_PAUSE` | `0x87000101` | Service-only；`a1=vmid`；拒绝自身 `HC_EINVAL`，重复 `HC_EBUSY` |
| `HC_VM_RESUME` | `0x87000102` | Service-only；同上 |

错误码：`HC_OK=0`、`HC_EINVAL=-1`、`HC_EPERM=-2`、`HC_ENOSYS=-3`、
`HC_ENODEV=-4`、`HC_EBUSY=-5`。HSM-001 已有 misc 设备与 HVC 包装。

## 目标

1. UAPI 增加：
   - `HV_HSM_IOCTL_VM_QUERY`：`struct hv_hsm_vm_query { unsigned int vmid;
     unsigned int flags; unsigned long long state; }`，`_IOWR('H', 1, ...)`；
   - `HV_HSM_IOCTL_VM_PAUSE` / `HV_HSM_IOCTL_VM_RESUME`：参数 `unsigned int vmid`，
     `_IOW('H', 2/3, ...)`。
2. 模块把这些 ioctl 转成对应 hypercall，并把 `HC_*` 错误映射为 Linux errno；
   query 的 `flags` 必须为 0（否则 `-EINVAL`）。
3. `hsm_test` 扩展：version + query self；负路径覆盖 `flags!=0` → `EINVAL`、
   vmid 2（不存在）→ `ENODEV`；VM0 额外 query peer、pause peer、query PAUSED 位、
   重复 pause → `EBUSY`、resume、重复 resume → `EBUSY`、pause self → `EINVAL`；
   VM1 pause peer → `EPERM`；输出固定行供 gate 精确匹配。
4. Linux gate 的每个 VM 聚焦断言改为精确的多行块。

## 非目标（H-110 的剩余缺口）

> 2026-12-02：create / start / reset / destroy 已由 HSM-002 第二片交付（ABI 1.2），见
> [HSM-002 生命周期 ioctl 设计](2026-12-02-hsm002-lifecycle-ioctls-design.md)；创建 vCPU 与设置初始寄存器不做（理由见那里）。

- `create/destroy/start/reset`、创建 vCPU、设置初始寄存器/亲和：静态模型没有对应
  hypercall；需要动态 VM 管理，属后续大特性。H-110 保持 In Progress。
- 不等待 `EXEC_QUIESCED`：测试只验证 pause 后的 PAUSED 位，随即 resume；Linux
  gate 后续对 VM1 的聚焦隐含验证 resume 生效。
- 不做 DM、不做 io_req、不做中断注入。

## 设计

### UAPI

```c
struct hv_hsm_vm_query {
    unsigned int       vmid;
    unsigned int       flags;   /* MBZ */
    unsigned long long state;   /* HC_VM_QUERY word */
};

#define HV_HSM_IOCTL_VM_QUERY  _IOWR(HV_HSM_IOCTL_MAGIC, 1, struct hv_hsm_vm_query)
#define HV_HSM_IOCTL_VM_PAUSE  _IOW(HV_HSM_IOCTL_MAGIC, 2, unsigned int)
#define HV_HSM_IOCTL_VM_RESUME _IOW(HV_HSM_IOCTL_MAGIC, 3, unsigned int)

#define HV_HSM_HC_VM_QUERY     0x87000100U
#define HV_HSM_HC_VM_PAUSE     0x87000101U
#define HV_HSM_HC_VM_RESUME    0x87000102U
#define HV_HSM_VM_QUERY_PAUSED (1ULL << 32)   /* hypercall.h */
#define HV_HSM_HC_EINVAL (-1)
#define HV_HSM_HC_EPERM  (-2)
#define HV_HSM_HC_ENOSYS (-3)
#define HV_HSM_HC_ENODEV (-4)
#define HV_HSM_HC_EBUSY  (-5)
```

### 模块

- `hsm_hvc(u64 id, u64 a1, u64 *ret)` 返回 `(s64)res.a0`，`*ret = res.a1`。
- `hsm_errno(s64 rc)`：`0`→0；`-1..-5`→对应 `-EINVAL/-EPERM/-ENOSYS/-ENODEV/-EBUSY`；
  其它→`-EIO`。
- query：`copy_from_user` 结构；`flags != 0` → `-EINVAL`；HVC；`state` 回填；
  `copy_to_user`。
- pause/resume：`copy_from_user` vmid；HVC；映射 rc。

### 测试与 gate

`hsm_test <vm>` 输出块（精确匹配）：

- VM0：
  ```
  HSM: vm0 version 0.4
  HSM: vm0 query self ok
  HSM: vm0 query peer ok
  HSM: vm0 pause/resume ok
  HSM: vm0 negative ok
  ```
- VM1：
  ```
  HSM: vm1 version 0.4
  HSM: vm1 query self ok
  HSM: vm1 pause denied
  HSM: vm1 negative ok
  ```

query self 校验 `state[15:0] == vm`；VM0 query peer 校验 `state[15:0] == 1`；
pause 后 query 校验 PAUSED 位；暂停后再 pause → `EBUSY`；resume 后再 resume →
`EBUSY`；pause self → `EINVAL`；VM1 pause peer → `EPERM`；两个 VM 都校验
`flags!=0` 的 query → `EINVAL` 与 vmid 2 的 query → `ENODEV`；pause vmid 2 在
VM0 是 `ENODEV`、在 VM1 是 `EPERM`（角色检查先于参数检查）。
任何失败打印 `HSM: ... failed` 并非零退出。

`hsm_hvc` 直接把 `res.a0` 转成 `s64` 交给映射：HC 错误码是 64 位补码，
`HC_EINVAL(-1)` 本身就是 `~0UL`，不能拿 `~0UL` 当 SMCCC 哨兵；未知 vendor id
由 `hypercall_dispatch` 返回 `HC_ENOSYS(-3)`。

gate 的 `/proc/modules` 检查保留；`/hsm_test <vm>` 的输出从单行改为上面的块。

### 设计模式检查

复用 HSM-001 的 misc 设备/ioctl 分发与 hypercall 包装，不新增框架；UAPI 结构是
DM/测试的唯一边界。pause/resume 的异步语义沿用 hypervisor 现有实现。

## 验证

- `make hsm` 构建；`modinfo` vermagic 仍为 `6.12.103-hv+`。
- 重建 initramfs（替换 `.ko`/`hsm_test`），更新 pin 第 2 行。
- `make test-linux` exit 0：两个 VM 的精确输出块；`Linux XVM PASS`。
- 负路径由测试内部的 `EINVAL`/`EPERM` 覆盖。
- `make test` 不受影响。

## 风险与已知缺口

- 静态模型没有 create/destroy/start/reset；H-110 保持 In Progress。
- VM0 在 gate 中 pause/resume VM1：pause 异步、立即 resume；只查 PAUSED 位，不等
  quiesced。gate 先跑 VM0，此时 VM1 可能仍在 boot；`sched_vm_resume` 会把
  ON_PENDING/RUNNABLE 重新入队，低风险，但属未观测时序；gate 之后对 VM1 的聚焦
  隐含验证 resume。
- UAPI 的 HC id/错误码/PAUSED 位是复制常量，需与 `hypercall.h` 同步；guest 侧
  字面量仍靠人工/gate。
- query 的 `state` 位定义是 hypervisor ABI；测试只校验 vmid 与 PAUSED 位。
