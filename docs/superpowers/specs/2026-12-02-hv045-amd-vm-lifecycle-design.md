# HV-045/AMD：VM 建立 / 销毁 / 复位 —— 设计

> 日期：2026-12-02。Linear [H-253](https://linear.app/jamestam/issue/H-253)（父票 HV-045，批次 AMD-Core）。
> 前置：HV-052（静态 NPT、VMCB 复位）。对应 ARM：HV-045/ARM（Stage-2 拆除、VMID 与槽位静态绑定）。
> 时间盒：≤ 1 天。风险等级 **R3**（VM 隔离、页表回收、TLB）。

## 目标

通用 VM 状态机（ADR-0037）在 AMD 上可用：Service VM 的 CREATE / DESTROY 循环不泄漏 NPT 页，销毁后重建的 VM 能再跑。

## 范围决定（架构师裁定，记入 ADR-0037 的 HV-045/AMD 修订与 H-253）

1. **ASID 与槽位静态绑定（ASID = `vmid`），不做分配器与代际号。** 与 HV-045/ARM 的 VMID 做法一致。旧化身的 TLB 项不会被新化身用到，
   原因有三：
   - create / reset / destroy 都把该 VM 的 vCPU 置为“未 launch”（`vcpus_off`）；
   - 它们下次进入必走 `vcpu_arch_load`，load 会把 `TLB_CONTROL` 置 1，在该 pCPU 刷新全部 ASID；
   - vCPU 静态绑核，旧化身留下 TLB 项的 pCPU 正是新化身首次 load 的那些。

   代际号只在 VM 数超过 ASID 数（TCG 上是 15 个可用）时才需要：`ponytail:` 注记，触发条件是动态 VM 数超过 ASID 数，
   或 vCPU 可迁移。票面的“host-test：ASID 分配 / 代际逻辑”相应作废，换成 NPT 构建 / 拆除的 host 测试。
2. **NPT 来自通用页池**（`pgpool.h`，同 ARM 的 Stage-2）：每 VM 一个根页加中间表，只映射 2 MB 页（4 KB 页与编辑归 HV-046/AMD）。
   去掉 HV-052 的“整段在同一个 1 GB 内”限制。
3. **SYSTEM_RESET 等价物不在本票**（票面已排除）。
4. **票面“create → run → destroy 100 次”改为**：一次 reset 加 20 次 create → start → 运行 → 暂停 → destroy（走暂停 / 静默与
   已运行 vCPU 的拆除），再加 300 次 create → destroy（证明不漏页，同 HV-045/ARM）。运行 100 次只多耗 QEMU 时间，
   不多覆盖路径；“ASID 计数回到初值”在静态方案下恒成立，不另测。

## 设计

```mermaid
sequenceDiagram
    participant S as Service VM（VM0）guest
    participant H as hypercall.c / vm_lifecycle.c（通用）
    participant A as svm/svm.c
    participant N as svm/npt.c
    S->>H: HC_VM_PAUSE(1)，轮询 HC_VM_QUERY 到 quiesced
    S->>H: HC_VM_DESTROY(1)
    H->>A: vm_arch_destroy(m)
    A->>N: npt_teardown(pool, root)；pg_pool_free(root)
    H->>A: vcpu_arch_destroy(每个 vCPU)：清 VMCB、GPR、FXSAVE 区
    loop 300 次
        S->>H: HC_VM_CREATE(1) → vm_arch_create：根页 + npt_map_2m
        S->>H: HC_VM_DESTROY(1)
    end
    S->>H: HC_VM_CREATE(1)，HC_VM_START(1)
    Note over A: VM1 的 vCPU 未 launch → load → TLB_CONTROL = 1
```

1. **`svm/npt.c`**（纯逻辑，host 可测）：
   - `int npt_map_2m(pool, root, gpa, hpa, size)`：按需从池里取中间表（表项 `pa | P | RW | U`），叶子是 2 MB 页
     （`hpa | P | RW | U | PS`）；参数不对齐、目标已被映射或池用尽时返回 −1，已取的页留在树里，由调用方拆除。
   - `void npt_teardown(pool, root)`：释放根以下的每张表（PDPT、PD，以及 PD 下的 4 KB 表——HV-046/AMD 才会有），遇到 PS 叶子即停；
     根页本身由调用方释放。
   - 范围检查写成 `hpa > 2^52 − size` 的形式，不会回绕。
2. **`vm_arch_create`**：拒绝与其他静态配置同 `vmid` 的 VM（共用 ASID 就会命中对方的翻译）；第一次调用时初始化页池
   （256 页，放在 hypervisor 镜像里，同 ARM；链接脚本断言镜像结束在 16 MB 以下，那里是测试 profile 的 VM0 RAM）；在 `npt_lock` 下取根页、映射
   `[mem_base, mem_base + mem_size) → ram_pa`；失败时拆树、还根页并返回失败（槽位保持 EMPTY）。ASID 检查不变。
3. **`vm_arch_destroy`**：在 `npt_lock` 下拆树、还根页、`npt_root` 清 0，返回 0；VM 不在运行（ADR-0037），没人走这张表。
4. **`vcpu_arch_destroy`**：清 VMCB、GPR 与 FXSAVE 区（HV-052 已清前两者）。
5. **钩子从 `stub/hooks.c` 移走**：`vm_arch_destroy`。

### 模块关系

```mermaid
flowchart LR
    LC["common/vm/vm_lifecycle.c"] -->|vm_arch_create / destroy| SVM["svm/svm.c"]
    SVM -->|npt_map_2m / npt_teardown| NPT["svm/npt.c"]
    NPT --> POOL["common/mm/pgpool.c"]
    HT["tests/host/npt_test.c"] --> NPT
```

## 设计模式检查（GoF）

- 复用通用页池（已有的对象池），不另建分配器。
- NPT 的建 / 拆是两个函数，不做“页表对象”。HV-046/AMD 加编辑时，如果 ARM 的 `s2_table` 与 NPT 能抽出共同的
  **Template Method**（遍历框架 + 每级描述符格式），再在那张票里考虑；本票不提前抽象。
- 放弃：ASID 分配器（范围决定 1）。

## 测试

- **host-test `npt_test`**：
  - 映射一段跨 1 GB 边界的范围，检查每级表项与叶子；
  - 拆除后页池只剩根页；
  - 池太小时映射失败，拆除后页数回到初值；
  - 未对齐的参数被拒；
  - 重复映射同一 GPA 被拒。
- **场景 `lifecycle`**（`make test-x86` 的第二次 QEMU 运行，同一 svm_xvm2 镜像）：
  - VM0 装 `lifecycle` guest，VM1 装 `basic` guest；
  - VM0 依次做：HLT 让出 → 停 VM1（暂停、有界轮询到 quiesced）→ 复位 → 启动 → HLT → 停 → 销毁；
    20 次：创建 → 启动 → HLT → 停 → 销毁；300 次：创建 / 销毁；最后创建 → 启动，
    然后用 `HC_GUEST_DONE` 报告失败位，再无退出地空转；
  - VM0 只在 VM1 刚入队时 HLT：x86 还没有唤醒源（HV-042/AMD），空队列上的 HLT 会让 VM0 永远阻塞；
  - VM1 的每个中间化身在被暂停前最多跑一个时间片，三轮要 0.3 s 以上，所以 `done VM1 (x1=0x3)` 只能来自最后的化身；
  - 300 次循环里只要每次漏一页，256 页的池就会耗尽，某次 CREATE 失败，失败位就会置上。
- **共用的 guest 启动代码**：32 位入口与进长模式的那段抽成 `tests/x86/guest/boot.S`，两个 guest 共用。
- **变异**：
  - `vm_arch_destroy` 不还根页 → 某次 CREATE 返回 EBUSY；
  - `npt_teardown` 不递归 → 同上；
  - `npt_teardown` 不释放 PD 下的表 → host-test 失败；
  - `vcpu_arch_load` 不置 `TLB_CONTROL` → TCG 上测不到（QEMU 换 CR3 时整体刷新），记为真机缺口；
  - 静默轮询的上界只靠审查：去掉给 pCPU1 的 kick 会先让 `boot.txt` 的 kick 握手失败，到不了 lifecycle 那次运行。

## 已知限制

- 静态 ASID：动态 VM 数超过 ASID 数时需要代际号；ASID 复用的正确性依赖 vCPU 绑核与 load 时刷新全部 TLB（`ponytail:`）。
- 只映射 2 MB 页；`dev_win`、io_req 页、peer RAM 窗口仍不映射（HV-046/AMD、AMD-DM）。
- 页池在镜像里，256 页。
- 重建的 VM 不清内存（HV-035）。
- `vcpu_arch_destroy` 把 FXSAVE 区清成全 0（FCW、MXCSR 也是 0）；只有 vCPU0 经 `vcpu_arch_reset` 拿回默认值。以后不经
  reset 就启动的 vCPU（SIPI 仿真，HV-054）要在 load 或 reset 时初始化 FX 区。
- ASID 唯一性只查静态 `vm_configs`；运行期由 DM 提供的配置（DM-004 的 x86 部分）要一并检查。

## 关卡①（2026-12-02，R3，approve with changes，2 major / 3 minor / 3 nit；全部处理）

1. （major）票面的“运行 100 次”被悄悄收窄，暂停 / 静默与复位在 x86 上没被走到 → 范围决定 4；场景加一次 reset 与 20 次运行循环。
2. （major）静态 ASID 的决定要记在下一位读者会看的地方 → ADR-0037 加 HV-045/AMD 修订（决定、触发条件、为什么 destroy 时
   不必刷、QEMU 看不到的）；钩子契约表三行改为实现状态；H-253 评论记录收窄。
3. （minor）ASID 唯一性成了隔离的唯一依赖 → `vm_arch_create` 拒绝同 `vmid` 的配置。
4. （minor）拆除只到 PD → 也释放 PD 下的 4 KB 表，host-test 补一条。
5. （minor）镜像大小没有约束 → 链接脚本断言 `__bss_end` ≤ 16 MB。
6. （nit）`hpa + size` 可能回绕 → 改写比较，host-test 补两条。
7. （nit）静默轮询有上界（已有）；VM0 只在 VM1 入队时 HLT，写进场景说明；`boot.S` 进 guest 构建规则的依赖（已有）。
8. （nit）清零后的 FX 区 → 记入已知限制。

## 关卡②（2026-12-02，R3，approve with changes，1 major / 2 minor / 5 nit；全部处理）

1. （major）`vm_arch_create` 对 post-launched 槽也按 `ram_pa`（为 0）映射：默认 x86 profile 的 VM2 被 CREATE 时会拿到
   HPA 0–128 MB，包括 hypervisor 镜像与 `npt_mem`，等于逃逸。改为同 ARM：只有 `VM_LOAD_STATIC` 映射 RAM，post-launched
   槽的 NPT 是空的，等 HV-046/AMD 的 `vm_arch_mem_region` 由 DM 映射。（潜在：默认 profile 只链接不运行。）
2. （minor）guest 的 ELF 成了中间文件被删 → `.SECONDARY`，同仓库其他 guest 链。
3. （minor）过时注释：`svm.c` 文件头、`arch/vm.h`、`pgpool.h`、通用 `vm.h` 的 `vm_arch_destroy` 契约（AMD 把失效推迟到下次全新
   装载）、`current-architecture.md` 的 x86 段。
4. （nit）1 GB 叶子路径没有测试 → host-test 补：映射不走进 1 GB 叶子，拆除不把它当表释放。
5. （nit）`npt.h` 的部分失败说明补上“已写的 2 MB 叶子也留在树里”。
6. （nit）ASID 唯一性与建表失败回滚没有可执行检查：`svm.c` 不在 host 构建里、静态配置触发不了；审查确认不会拒绝合法配置。记为已知。
7. （nit）覆盖范围：svm_xvm2 里两个 vCPU0 同在 pCPU0，被暂停的 VM1 从不在另一个 pCPU 上运行，`sched_pause_exclude` 保存
   运行中 vCPU 的路径在 x86 上没走到（HV-046/AMD 或多核场景再补）；中间化身能再跑只由“没有 parked、VM0 不挂”间接证明，
   只有最后一个化身有正面证据（`x1=0x3`）。
8. （nit）`lifecycle.S` 的 `#define` 顺序、`svm.c` 的长注释行。

## 验收

- `make test-x86` 的两次运行都绿：`boot.txt` + `svm.txt`，以及 `lifecycle.txt`（VM0 的结论行、`done VM1 (x1=0x3)`、无 `parked`）。
- host-test `npt_test` 绿；`make test`（ARM）、`check-arch-boundary`、`test-x86-stub` 不变绿。
