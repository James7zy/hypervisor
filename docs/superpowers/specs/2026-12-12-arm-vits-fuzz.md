# ARM vITS：随机寄存器写与随机命令

日期：2026-12-12 · 架构：ARM64 · 范围：`tests/svm/cases/smmu.c`、smmu 期望文件

## 背景与决定

[vGIC MMIO 随机访问](2026-12-12-arm-vgic-mmio-fuzz.md)只打了 GICD/GICR，vITS 留在「不做」里。vITS 比它们更暴露：guest 给出
表的地址和大小，vITS 按命令读写 guest 内存，命令还会经 `ptdev_msi_retarget` 改物理 ITS 上直通设备的映射。

决定（2026-12-12）：在 smmu 场景 VM1 的现有检查之后加一个随机阶段，作为第 19 项检查。只加测试，hypervisor 不改；
打出问题再另开修复切片。进展记在 epic HV-3。时间盒半天。

## 设计

- 3000 步，xorshift 固定种子（失败可复现），屏蔽 IRQ。各步的比例：
  - 八分之一写 CTLR 使能位，八分之一写 CBASER，八分之一写 BASER0/1；
  - 八分之一把 CWRITER 推到 4 页内任意位置（其中 1/32，即全部的 1/256，改为在帧内任意偏移写一个字，但避开 CBASER 到 BASER1）；
  - 其余一半排一条随机命令再推 CWRITER。操作码八分之七取已解码的九种（MOVI、SYNC、MAPD、MAPC、MAPTI、MAPI、INV、
    INVALL、DISCARD），八分之一任意字节。DeviceID 一半是 edu 的 0x10，一半随机到 0xFFF；EventID 取 0..15、ICID 取 0..1、
    RDbase 取 0..3（2、3 不存在），LPI 一半超出 64 个——范围取小，映射才会碰上，MAPTI、MOVI、INV、DISCARD 才有对象。
- **不让 guest 写坏自己**：vITS 只往给它的表里写（`its_mem` 已限制在 VM 自己的 RAM 内），所以随机值里的表地址一律换成草稿区
  （0x40380000 起，用到 0x403A0000，开始前清零），大小压小：
  - BASER 都是 4 KB 页、1~4 页，地址字段 PA[51:12] 整体替换；
  - MAPD 的 ITT 放在草稿区，EventID 位数 1~10（ITT 至多 8 KB，起点至多 55 KB 处，整个落在 64 KB 的 ITT 区内）；
  - 命令队列地址固定在 ITS_CMDQ，只随机大小（1~4 页）等其它位。队列里只有第 4 步留下的命令、这里排进去的命令和零。
    CBASER 每次被写都会让 CREADR 归零，第 4 步那几条命令（它们的 ITT 是原来的 ITS_ITT）会被重放，写在原来的表页里。
- **收尾**：关 ITS，清零原来的表，按第 4 步重建（BASER、CBASER、MAPD/MAPC/MAPTI/SYNC），检查 CREADR 已追上 CWRITER，打开 IRQ。
  edu 再发一次 MSI，必须作为 LPI 8192 在 200 ms 内由 vCPU0 收到，否则打印 `vITS fuzz WRONG at check J`（被禁止）。
- 设计模式：沿用 smmu 用例已有的 `its_cmd` 和检查编号方式，不新增结构。

## 验证

- `make test-qemu-smmu` 三个变体 PASS（含桥后 edu 的 smmu-bridge）；本机把超时压到 4 s 仍通过。
- 临时在 `its_process` 里按操作码计数（未提交），整个 VM1 运行中被接受的命令：MAPD 138、MAPC 189、MAPTI 51、INV 22、
  INVALL 384、SYNC 508、MOVI 5、DISCARD 3、MAPI 0；被拒 21846（主要是 CWRITER 扫过队列里的零）。计数也包括第 1~18 项检查
  自己的命令和收尾重建的 4 条，合起来只有十几条。
- 变异：去掉 `its_process` 里「CWRITER/CREADR 越过队列」的检查 → 随机的 CWRITER 让 EL2 在命令循环里转不出来，
  这一行期望缺失，FAIL。
- 关卡② 第一轮评审 FAIL：`fz_table` 的掩码漏了 PA[51:48]，CBASER 十六次有十五次指到 RAM 外，MAPTI/MOVI/INV/DISCARD
  一次都没成功；注释与 spec 的比例也不对。已改正，上面的计数是改正之后的。

## 不做

- 和 vGIC 那一片一样，抓不到 guest 自己内存里的静默写坏，也看不到 vITS 内部计数（`cmd_err`）。命令被接受还是被拒，用例不区分。
  vITS 自己数组的越界已由 [host 上在 ASan/UBSan 下随机使用](2026-12-12-arm-vits-host-fuzz.md) 补上。
- 草稿区把大小压小后，表项越界检查（`table_entry` 的页数上界、ITT 的 EventID 上界）即使去掉，写也落在草稿区里，用例分不出来。
  这些由 host 测试 `vits_test` 断言：ITT 的 EventID 上界和 Devbits 上界（MSI 注入路径），以及表的 Size 上界（Size 0 的表上
  MAPC 600 被拒，「Past the table's Size, though inside mapped RAM」）。
- MAPI 从不成功：它的 EventID 就是 LPI 号（≥ 8192），而 ITT 至多 1024 项，只走到拒绝路径。MOVI、DISCARD 成功次数很少。
- 收尾只看虚拟侧的送达；物理 ITS 上直通设备的改投（`ptdev_msi_retarget`）guest 看不见，只能由它不出错、MSI 照常到达间接说明。
- GITS_TRANSLATER 的 CPU 写已知是 WI，没有单独打设备侧的随机 MSI。
