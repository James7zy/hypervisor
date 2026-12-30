# ARM：关着缓存的 guest 改了代码，EL2 解码读到旧指令

> 2026-12-26，EL2 入口随机场景（`test-qemu-gfuzz`）第一次上 RK3588 时发现。QEMU 上看不到。

## 现象

种子 401..406 里有 5 个报告 `a register it does not write changed`。出错的都是 EL2 自己解码（ISV=0）的对模拟设备的访问，结果像是执行了这个槽里以前放过的指令。
每次出错之前，同一个 vCPU 都做过一次 set/way 操作。

在这之前的一次上电停在场景自己：guest 没用 `-mstrict-align` 编译，GCC 把两条 4 字节存储合并成一条非对齐的 8 字节 `stur`。MMU 关闭时这是 Device 访问，真机报对齐异常，QEMU 不报。

## 原因（同一次上电里旧版 3/3 失败、修复后 40/40 通过）

- `guest_insn_fetch` 经 Normal-WB 的 RAM 窗口读取 guest 的指令。
- guest 的 SCTLR_EL1 = 0，用非缓存的存储写代码。
- RK3588 没有 FEAT_S2FWB，stage-2 不会统一两边的属性。
- set/way 模拟把整个 VM RAM 以 WB 映射进同一个窗口，映射期间推测填进的行会留着旧字；EL2 自己以前读这个槽时填进的行也一样。具体是哪一种没有逐次证明。

QEMU 不模拟 cache，所以看不到。

## 做法

读取指令前，用 `cpu_arch_dcache_clean` 把这一行清理并作废到 PoC。EL2 读 guest RAM 的其余路径都已盘点：vITS `its_mem` 不遵守 guest 给的表属性（含 PROPBASER，另一片处理），io_req 页（只映射给 Service VM）的属性没有写进 ABI，这两项记为已知缺口（见 [spec](../superpowers/specs/2026-12-26-arm-guest-entry-fuzz.md)）。

## 教训

- EL2 读取一块 guest 可能用非缓存方式写的内存时，要么先按 PoC 维护缓存，要么按 guest 给的属性访问。这类内存包括指令、guest 自己描述属性的表，以及共享页。在没有 FWB 的核上，“EL2 的 WB 映射”和“guest 写进去的内容”不保证一致。
- 运行时关着 MMU 的裸机 guest，编译时必须带 `-mstrict-align`，否则编译器合并出的非对齐访问只在真机上出错。
  2026-12-30 又遇到一次：GCC 复制字符串时用了一条非对齐的 4 字节 `ldr`，`VBAR_EL1` 又是 0，日志里只剩一次对 0x200 的取指 fault。
  stage 2 打开时 QEMU 不检查这种访问，除非 guest 自己置 `SCTLR_EL1.A`：裸机 guest 置上它，QEMU 就能提前报出来。
- 依赖 cache 或对齐语义的问题，TCG 都打不出来。随机场景要上板跑，QEMU 全部通过不等于真机通过。
