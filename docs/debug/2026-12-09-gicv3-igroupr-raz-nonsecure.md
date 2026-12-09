# GICv3：有 EL3 固件时 IGROUPR 从非安全侧读不出分组

> 2026-12-09，OP-TEE 第 2a 片在 QEMU `secure=on` + TF-A 下发现。

## 现象

RK3588 片加的 `gic_rdist_check` 在 pCPU0 停机：`[hv] BUG: pCPU0 GICR affinity 0x0, kick SGI 15 group 0`；kick SGI 换成 7 后仍是 `group 0`。
普通 QEMU（无 EL3，`make test`）从不触发。

## 原因

GICD_CTLR.DS = 0（GIC 支持两个安全状态，有 EL3 固件时都是如此）下，`GICD_IGROUPR<n>` / `GICR_IGROUPR0` 是安全寄存器，
非安全访问 RAZ/WI。EL2 读到的永远是 0，写也不生效——分组完全由 EL3 固件定。普通 QEMU 的 GIC 只有一个安全状态（DS 视为 1），
寄存器可读写，所以测不出来。

## 做法

判断某个中断是否归非安全侧，用它的使能位：安全中断的 `ISENABLER` 位对非安全访问同样 RAZ/WI，写 1 后读回为 0；非安全的读回为 1。
`gic_init` / `secondary_main` 里写 IGROUPR 的语句在 DS=0 下是空操作，无害，保留（DS=1 的平台需要）。

## 教训

“QEMU 能读写”不等于“真机能读写”：凡是依赖 GIC 安全寄存器的自检或配置，先在 QEMU `secure=on` + TF-A 环境跑一遍
（见本机 OP-TEE 环境说明），再上板。
