# OP-TEE 中介层的随机测试

- 状态：完成
- Jira：HV-8（追踪与安全）

## 问题

`optee_med.c` 在 EL2 解析 guest 内存里的参数页，把其中的地址翻译成物理地址后交给安全世界。
漏检一个地址，guest 就能借 OP-TEE 读写别的 VM 或宿主的内存。它只有定向测试，QEMU 里也没有随机测试
（见文末的普查，排第一）。

普查读代码另外发现一处缺陷：MEM_REGION 对 OP-TEE 客户端 RAM 的保护只看设备模型的标志，静态客户端不受保护。

## 方案

1. host 测试编译真实的 `optee_med.c`，配一个假 OP-TEE；三个 VM，参数随机，并在中介层两次读之间改写 guest 页。
2. 假 OP-TEE 按真 OP-TEE 解引用的方式检查交给它的一切；guest 一侧检查写回的数据。
3. 同一份源码再编一个多线程版本，在 ThreadSanitizer 下运行。
4. MEM_REGION 的保护改为覆盖所有 OP-TEE 客户端，先有失败用例再修。

## 不做

- 真实 OP-TEE 的行为：由 D 上的 `optee-check` 覆盖，不进 `make test`。
- RK3588 上的 OP-TEE：等用户决定是否刷固件。

## 静态客户端的漏洞

- 守卫：MEM_REGION 对已 STARTED（含暂停）的 OP-TEE 客户端，凡与它 RAM 窗口重叠的 MAP、UNMAP、PROTECT 一律回 EBUSY，因为 OP-TEE 一直持有客户端共享内存的物理地址，直到 `VM_DESTROYED`（[RAM 钉住一片](2026-12-15-tee-client-ram-pinned.md)）。
- 缺陷：守卫只问 `target->config->tee`，这个标志只有设备模型拉起的客户端才有。板级配置标成客户端的静态 VM（`vm_config_arch.tee_client`，例如 `linux_tee_clients` 里的 VM1）SMC 照样放行、照样向 OP-TEE 登记，却不受守卫保护。
- 谁能对谁做什么：
  - 动手的只能是 Service VM：MEM_REGION 是它的 hypercall。它能对静态客户端的 RAM 做 UNMAP、降权 PROTECT，或把别的页 MAP 进去，而 OP-TEE 可能还握着原来的物理地址（登记过的共享内存、挂起调用的页表）。
  - 只动 VM1 自己的静态 RAM 时，这些物理地址仍是 VM1 的，到不了别的 VM 手里。
  - 要伤到别人，需要 Service VM 配合：VM1 是 CREATED 时（复位之后），Service VM 先把自己的一页 MAP 进 VM1 的 RAM 窗口；VM1 运行后把这页登记给 OP-TEE；Service VM 再 UNMAP 收回。此后 VM1 能借 OP-TEE 写这页 Service VM 的内存，OP-TEE 自己的写也会落进去。
  - 所以这是一处低危缺陷：单靠一个 guest 做不到。
- 修复（73925538）：守卫改问 SMC 放行和登记用的同一个谓词 `vm_tee_client`，声明挪到通用头 `vm.h`。arm64 照旧回答；x86 没有 TEE，回 false；链接 hypercall 代码的 host 桩各自回答自己的 VM。
- 失败用例（`hypercall_test` 的 `test_mem_region_static_tee`）：暂停的静态客户端，对它 RAM 的 UNMAP、PROTECT、MAP 都要回 EBUSY，表和 IOMMU 不动；复位后（CREATED）Service VM 可以 MAP 一页进去，启动后再暂停，这页就收不回来；不是客户端的静态 VM 照旧可以。修复前 7 条断言失败（`red/hypercall-red.txt`）。

## 随机测试

`optee_med_fuzz_test`（ASan/UBSan）与 `optee_med_race_test`（同一份源码加 `-DOPTEE_FUZZ_THREADS`，TSan）都进 `make host-test`。后者和其它 TSan 测试一起，缺 TSan 时 SKIP。

参数：`OPTEE_FUZZ_SEED`（默认 `0xee5eed`）、`OPTEE_FUZZ_STEPS`（默认 100000）。顺序版失败时打印种子和步数，可以重放；多线程版不能。

### guest

- 三个 VM，都是 OP-TEE 客户端，各有自己的 RAM；测试里 `ram[]` 的 host 地址当作物理地址，`HOLE` 那一页不是 RAM。
- 每一步一个 guest 做一件事：
  - `CALL_WITH_ARG`，参数随机：各种参数类型、NONCONTIG 页表（含链式）、NULL memref、恶意的个数、类型和地址；
  - 回答它手里的某个 RPC，次序任意，有时回答一个从没给过它的线程；
  - 快速调用或别的 ID；
  - 或者销毁再创建这个 VM，此时它的调用还挂着。
- 中介层读过一页 guest 内存之后，guest 可以改写它，尤其是参数个数。

### 假 OP-TEE

- 每个客户端 3 个线程，比中介层的调用槽（`OPTEE_CALLS` = 2）多。
- 一次调用或者完成，或者挂起在一个 RPC 上：ALLOC（偶尔超过一页）、CMD（SHM_ALLOC、值参数、带物理地址的 TMEM、一个它从没拿到过的 cookie）、FREE、FOREIGN_INTR，或者谁都不认识的 RPC。
- 它只拿一把锁，和 OP-TEE 自己的入口一样。

### 不变量

假 OP-TEE 一侧，按 OP-TEE 解引用的方式检查：
- 拿到的每个地址都是发起 VM 的：一页别的客户端从没拿到过的 shadow 页（参数、页表、RPC 参数），或这个 VM 的 RAM；没有 guest 地址，没有未检查的参数；
- 一次 resume 指向这个客户端分区里挂起的线程，只带 RPC 的应答；
- 每个客户端挂起的调用不多于中介层的槽；一页 RPC 页不同时属于两个线程。

guest 一侧：
- 中介层写给 guest 的东西（它的页，或 x0..x3）里没有 host 地址（物理地址或 shadow 页）；
- guest 被给过的 RPC，它的 resume 永不被拒。

跑满 10000 步以上时，还要求每种情形都走到过：页表链、乱序应答、挂着调用时销毁、槽用满、未知 RPC、FREE、FOREIGN_INTR。

### 多线程版

- 每个 VM 2 个 vCPU 线程同时调用。
- guest 内存由它的 vCPU 和 EL2 共享，和硬件上一样，所以对它的访问不算 TSan 的（`no_sanitize("thread")`）。
- 销毁要等这个 VM 没有 vCPU 在调用里（读写锁），和 ADR-0037 一致。
- 一次早期运行有 7/60 失败，是测试自己的误报：`pad:ret` 被当成 TSan 堆上的地址读了。改完测试后才做下面的计数（`red/seeds-tsan.txt`）。
- 2026-12-27 补：主机忙时它还会不稳，三处都是测试自己的错：`renew()` 普通地读假页计数（TSan 报竞争）；地址检查又读了一次计数；只 pause 的等待者让 ticket 锁的解锁过不去，2 s 的运行要几分钟。已改成原子地读一次计数，等待者 yield。产品代码不变。见[PCI 配置空间随机测试](2026-12-27-pci-config-fuzz.md)的“顺带修的测试”。

## 植入

在 `optee_med.c` 里各植入一个错误，种子 `0xee5eed`（`red/logs/`、`green/plants/`，两次结果一致，除注明处）：

| 植入 | 顺序版 | 多线程版 |
|---|---|---|
| bound：参数个数不再和上限比 | ASan 堆越界，崩在 `xlate_arg` | TSan 报 SEGV，同一处（RED 时报的是同一处的数据竞争） |
| pa：TMEM 带非零地址也放行 | 第 51 步，“写回 guest 的地址是 host 地址” | 第 34 步（RED 第 28 步） |
| refetch：不把检查过的个数写回 shadow 页 | 第 39 步，个数超过 127 | 第 5 步（RED 第 10 步） |
| wrongvm：销毁时释放了另一个 VM 的槽 | 第 206 步，guest 被给过的 RPC 的 resume 被拒 | 第 19 步，同一检查（RED 第 16 步，挂起数超过槽数） |

日志里没有时间，只有步数。默认 100000 步，所以四种都在默认短跑里抓得到。

## 运行次数

| 运行 | 规模 | 结果 |
|---|---|---|
| `make host-test` | 两版各 100000 步 | 0a0e85cb 上都 PASS（顺序版 1958909 次检查，多线程版 1809484 次） |
| 顺序版扫种子 | 40 个种子 × 200000 步 | 0 失败（`red/seeds-seq.txt`） |
| 多线程版 | 种子 1–20 各 3 次 × 200000 步，共 60 次 | 0 失败（`red/seeds-tsan.txt`） |

两组扫种子推断是在 RED 的树上跑的（日志没写树）；MEM_REGION 的修复不改 `optee_med.c`。

## 局限

- **假 OP-TEE 是诚实的**：它按协议应答，恶意只体现在测试写明的那几种 RPC 里。真 OP-TEE 的缺陷、或它做了协议之外的事，这里看不到。
- **真 OP-TEE 只在 D 上**：`optee-check`（`tee`、`tee_clients`、`xtest2`、`dm_tee`）在 QEMU 的 TF-A + OP-TEE 环境里跑，不进 `make test`。
- **翻译是假的**：测试的 port 把 IPA 翻成 `ram[]`；vmexit.c 里只把 RAM 窗口内的 IPA 交给 OP-TEE 的那道限制不在测试里。
- **没有弱内存序**：和别的 TSan 测试一样，只看 happens-before。

## 验证

- `make host-test`：73925538 与 0a0e85cb 上 PASS（`green/pc-*`）。
- 构建：arm64、RK3588、x86 SVM / VMX 都是 0 警告（安静模式，日志为空即没有警告），arch 边界检查 PASS。
- D 上门禁：和 [hypercall 多线程测试](2026-12-26-host-race-hypercalls.md)叠在一起跑，全部通过；`optee-check` 的 `tee`、`tee_clients`、`dm_tee`、`xtest2` 也都通过。真实 OP-TEE 上没有演示“拒绝收回已暂停静态客户端的页”：现有程序做不到，这一条只有 host 用例。
- RK3588：通过，用了 2 次上电（第一次因为断电前没有 `sync`，文件是空的，没有结果）。Linux 回归正常，VM1 重启到第一个提示符 1.4 秒。反复创建、销毁 VM2 计划 6 次，只跑了 1 次且正常：驱动脚本的检查误把“refused 0”当成错误而停下。剩下 5 次放进 PCI 配置空间随机测试那一片的板上运行。板上没有 OP-TEE，保护本身没有在板上验证。
- 独立评审：PASS，两条 nit 已折入：销毁时不清 shadow 页、不释放 RPC 登记，这两个变异以前随机测试抓不稳，现在各由一条不变量抓到（顺序版 3/3 个种子）。后一条在多线程版里只靠结束时的覆盖检查。销毁与正在执行的调用并发没有测试：按 ADR-0037，销毁会等 vCPU 退出。

## 普查：guest 可达、但没有随机测试的代码

普查（`rk3588-gates/survey/survey.md`，基线 381ac707 加第二步的测试）用 `--coverage` 跑完 `make host-test`，按“是否解析 guest 数据、是否波及别的 VM 或宿主、近期是否改动、是否涉及并发”排序：
1. `optee_med.c`：本片。
2. `pt_pci.c` + `pci_vdev.c`：guest 的配置写透传到真实硬件，PF 持有者和借走 VF 的 VM 共享状态；只有 QEMU 上的 pfuzz。下一个候选：两个 VM 的 ECAM 随机测试。
3. `vmexit.c`（含 `data_abort.c`）：分派层，叶子函数已有 host 测试，gfuzz 已覆盖编码空间，性价比最低。
4. `guest/vm.c`：改动最多，guest 入口窄。
5. `stage2.c`、`smmuv3.c`、`gic_its.c`：guest 只能间接到达。

普查的覆盖数字只在本机测过；QEMU 一侧的覆盖靠读用例注释判断（EL2 上没有 gcov）。
