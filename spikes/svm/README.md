# HV-048：AMD SVM / NPT 可行性 spike

一次性的证据程序，不是 hypervisor 代码，不进 `make test`。结论见
[报告](../../docs/reports/2026-12-02-hv048-svm-spike.md)，计划见
[spec](../../docs/superpowers/specs/2026-12-02-hv048-svm-spike-design.md)。

## 怎么跑

```sh
make spike-svm          # x86_64-linux-gnu-gcc 构建，QEMU TCG（-cpu qemu64,+svm,+npt）跑一次
```

通过 = QEMU 退出码 33（`isa-debug-exit`：(0x10 << 1) | 1）**且**输出里有 `SPIKE: PASS`；3 表示某项检查失败，1 是 QEMU 自己出错。

## 它做了什么

```mermaid
sequenceDiagram
    participant B as boot.S
    participant H as svm.c（host）
    participant G as guest（64 位）
    B->>B: Multiboot 入口 → 恒等映射 1 GB → 长模式
    B->>H: spike_main
    H->>H: CPUID 探测；EFER.SVME；VM_HSAVE_PA
    H->>H: NPT：GPA 0x200000 → HPA 0x600000（2 MB，U = 1）；VMCB（ASID 1，NP_ENABLE）
    loop 5 次
        H->>G: VMRUN
        G->>H: VMMCALL（#VMEXIT 0x81，RAX = 序号）
        H->>H: RIP += 3（无 NRIPS）
    end
    H->>G: 第 3 次之后 EVENTINJ 向量 0x20
    G->>H: 处理函数 VMMCALL 0x20，IRETQ 回去
    G->>H: 写 GPA 0x400000（嵌套表里没有）→ #VMEXIT NPF 0x400
    H->>H: 检查 EXITINFO1/2、计数落在 HPA 0x604000、恒等 HPA 未被写
```

## 文件

- `boot.S`：Multiboot 头、进长模式、`svm_run`（保存 / 装入 guest 的通用寄存器，`CLGI; VMRUN; STGI`）、guest 代码。
- `svm.c`：探测、NPT 与 guest 页表、VMCB、退出循环与检查。
- `linker.ld`：链接到 1 MB；64 位链接后 `objcopy -O elf32-i386`（QEMU 的 Multiboot 装载器不收 x86-64 ELF）。
- `run.sh`：跑 QEMU、报墙钟时间与退出码。
