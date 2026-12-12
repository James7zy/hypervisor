# ARM vITS：host 上在 ASan/UBSan 下随机使用

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/host/vits_test.c`、`Makefile`（vits_test 的编译选项）

## 背景与决定

[vITS 随机寄存器写与随机命令](2026-12-12-arm-vits-fuzz.md)跑在 QEMU 里，只能看到崩溃、挂起和中断送不到；vITS 按 guest 给的
表内容去索引自己的数组（`lpi_cfg`、`lpi_pend`、`vgicr[]`、`vcpu[]`），越界读写在 EL2 里是静默的。host 测试编译的是同一份
`vgic_its.c`，加上 ASan 和 UBSan（数组下标越界、移位、溢出）就能当场抓到。

决定（2026-12-12）：在 `vits_test` 末尾加一个随机阶段，只给 vits_test 这一个目标加 `-fsanitize=address,undefined
-fno-sanitize-recover=all`。只加测试，hypervisor 不改；打出问题再另开修复切片。进展记在 epic HV-3。时间盒半天。

## 设计

- 20 万步，xorshift 固定种子（失败可复现），每步十六选一：
  - 十六分之一：帧内任意偏移的 32/64 位寄存器访问；
  - CBASER/BASER0/BASER1：八分之七指向原来的表，其余指向 FOREIGN（Stage-2 映射了、但不是本 VM 的 RAM）、低端 RAM
    任意页或任意地址；Valid 八分之七，1~4 页，页大小八分之一随机（16 KB、64 KB 和 PA[51:48] 的分支）；
  - 使能位或随机 CWRITER；
  - 在 guest RAM 前半（表、队列、ITT 都在这里）随机写一个字，模拟 guest 同时乱改表；
  - PROPBASER 或某个重分发器的 EnableLPIs，随后 `vits_lpis_enabled`；
  - 查询：`vits_lpi_enabled`、`vits_lpi_prio`（只传 LPI 范围内的号，调用方都如此）、`vits_msi_vcpu`、读寄存器；
  - 十六分之二（八分之一）发 MSI：门铃十六分之十五正确，DeviceID/EventID 八分之七取 0..7；
  - 一半排一条命令到 CWRITER 处：八分之七取已解码的九种操作码，ID 取小范围（设备 0..7、事件 0..7、ICID 0..1、RDbase 0..3），
    LPI 一半是 8192..8255（都合法），一半是 16352..16415（跨过上界，其中一半越界），MAPD 的 ITT 八分之七固定在该设备自己的 1 KB 里，映射才建得起来。
- 每步检查：注入的 vCPU 下标（按指针算，不读越界结构里的字段）小于 `VCPUS_PER_VM`、INTID 在 LPI 范围内、
  `vits_msi_vcpu` 不越界；结束时随机阶段没有映射到 VM RAM 之外（`bad_maps` 不变），没有在持锁时调
  `ptdev_msi_retarget`；并要求确实走到了路径：MSI 送达超过 600 次、改投超过 4000 次（计数都只算随机阶段）。
  数组越界真正靠 sanitizer 抓：`vits_inject_msi` 先读 `vgicr[v]` 再调桩，UBSan 在前。
- 设计模式：沿用 vits_test 已有的假 Stage-2、假 RAM 和桩函数，不新增结构。

## 验证

- `make host-test` 通过；vits_test 在 sanitizer 下约 1.4 s。随机阶段 MSI 送达 1123 次、改投 7916 次。关卡② 评审按操作码
  计过被接受的命令：MAPD、MAPC、MAPTI、MOVI、INV、INVALL、SYNC、DISCARD 都上千到数万次，MAPI 0 次（见「不做」）。
- 变异（每次只改一处 `vgic_its.c`）：
  - 去掉 `coll_vcpu` 的 vCPU 上界 → UBSan：`vgicr[2]` 越界，FAIL；
  - 去掉 `ite_vcpu` 的 `lpi_ok` → UBSan：`lpi_pend` 下标 2944 越界，FAIL；
  - 去掉 DISCARD 的 `lpi_ok` → 同上，FAIL；
  - 去掉 MAPTI 的 `lpi_ok`、MAPC 的 RDbase 上界：随机阶段不报，读的时候还有同样的检查兜底；已有的定向断言 FAIL；
  - 去掉 INV 的 `lpi_ok`、`cfg_load` 的 `i + b < VGIC_LPI_NR`：各自单独去掉都被另一处挡住，PASS（两者都去掉才会越界，
    评审实测 UBSan 报 `lpi_cfg` 57344）；
  - 去掉 `its_mem` 的 PA 上界（「映射在 Stage-2 里但不是本 VM 的 RAM」）→ 随机阶段 `bad_maps` 增加 12188，FAIL。
- 第一版直接把任意 INTID 传给 `vits_lpi_enabled`，UBSan 报 `lpi_cfg` 越界；查过调用方（`vgic_prio`、`take`），传的都是
  pending 位图或 LR 里的号，范围内，所以是测试误用，已改测试。

## 不做

- vGIC 的 GICD/GICR 处理（`vgic_v3_mmio.c`）在 host 上还没有测试骨架；[MMIO 随机访问](2026-12-12-arm-vgic-mmio-fuzz.md)
  记下的 GICR 帧号越界那一类仍只能靠金丝雀或骨架来抓，留待以后。已由 [GICD/GICR 在 host 上随机访问](2026-12-12-arm-vgic-mmio-host-fuzz.md) 补上。
- 不测并发：host 上单线程，锁只检查「改投时没持锁」。
- MAPI 的成功路径随机阶段走不到：它的 EventID 就是 LPI 号（≥ 8192），而这里 MAPD 至多 7 位事件号；由定向断言覆盖。
