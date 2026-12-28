# vGIC：CPU_OFF 留下待决中断、MSI 锁外置待决、销毁后的中断

三处都由[vITS 多线程测试](../superpowers/specs/2026-12-27-vits-race-test.md)找到，都不跨 VM。

## 1. CPU_OFF 把待决集合里的中断留在自己身上（00b4eec2）

**现象**：`vgic_race_test` 收尾时报 “an SPI routed away stranded on a vCPU gone off”，少数是 LPI。修复前 316 次长跑里 12 次是这一类（`red/long/red-long.fails`）。

**原因**：`vgic_cpu_off` 只转交 list register 里的副本。下面几种情况，中断在这个 vCPU 自己的待决集合里，CPU_OFF 不看它：
- 改路由（或 MOVI）之后，换出时被挤回这个 vCPU 待决集合的副本；
- 设备的 raise 读到旧路由，在改路由之后才置到这个 vCPU 上。

于是它一直等到这个 vCPU 下次 CPU_ON。

```mermaid
sequenceDiagram
    participant G as guest（vCPU 1）
    participant V0 as vCPU 0（pCPU 0）
    participant D as 设备 raise（pCPU 1）
    D->>D: 读路由：SPI 52 → vCPU 0
    G->>V0: 写 IROUTER：SPI 52 → vCPU 1
    V0->>V0: PSCI CPU_OFF：转交 LR 里的副本
    Note over V0: 修复前：待决集合不看
    D->>V0: 按旧路由把 SPI 52 置到 vCPU 0 的待决集合
    Note over V0,G: SPI 52 停在已下线的 vCPU 0 上，直到下次 CPU_ON
    Note over V0: 修复后：先置 lr_off，再在 spi_lock 下扫待决集合
    D->>D: 置待决之后看到 lr_off，自己按新路由转交（off_move）
    V0->>G: 扫到的 SPI 按路由、LPI 按映射转交给 vCPU 1
```

**修复**：
- `lr_off` 置位之后，CPU_OFF 在一段 `spi_lock` 内找出待决集合里不为 0 的字（有 vITS 时也扫 LPI 的字），再逐个交给 `off_move`。
- SPI 按路由转交，在目标的 `spi_lock` 下置待决；下线 vCPU 上记着的清除仍然能拿走它。
- LPI 在 vITS 锁下移动（`vits_lpi_off`），和 MSI 置待决一样，查找和置待决之间不会插进 DISCARD、CLEAR 或 MOVI。锁序是 vITS 锁 → `spi_lock`，一次只拿一个 `spi_lock`。
- 晚到的 raise 置待决之后读 `lr_off`，自己转交。两边谁取到待决位谁转交，所以只转交一次。
- 转交到另一个也在下线的 vCPU 时，沿新路由继续，至多 `VCPUS_PER_VM` 跳（`ponytail:`）。

  2026-12-27 补：沿路由继续的只有 SPI。LPI 只转交一跳，之后的 MOVI 会带走它；LR 里的 SPI 也先放回自己的集合，由同一次扫描转交。这次修复还引入了一处“清除之后仍投递”，见[清除记录的调试记录](2026-12-27-vgic-late-clear.md)。
  2026-12-28 补：SPI 也不再沿路由继续：整跳在 `vgic_lock` 内，转交时不看清除记录，见[SPI 转交的缺口](../superpowers/specs/2026-12-28-spi-handover-gaps.md)。

## 2. MSI 在 vITS 锁外置待决（177afc71）

**原因**：`vits_inject_msi` 在 vITS 锁内翻译 (DeviceID, EventID)，放锁之后才调 `vgic_inject_spi`。DISCARD、CLEAR 或 MOVI 可以落在这中间：
- DISCARD 或 CLEAR 已经返回，LPI 仍然出现；
- MOVI 刚把事件移走，LPI 仍出现在旧 vCPU 上。

**修复**：和 INT 命令一样，在锁内用同一个 `lpi_pend` 置待决；放锁之后再 flush、kick、唤醒目标（`lpi_woken`）。定向用例 `case_msi_across_its_cmd`。

## 3. 销毁之后、创建之前的中断（1604c647）

**原因**：销毁开始时关掉 VM 的中断源（`irq_shut`），结束时就放开，这时 VM 是 EMPTY。一个直通中断在释放之前读到了绑定，销毁之后才拿到 `irq_lock`，就会进到 EMPTY 的 VM：它从 vGIC 读这条线的路由，而下一次创建可能正在清零 vGIC。属主检查最后把它丢掉，guest 看不到，但读和清零同时发生。

**修复**：销毁留着 `irq_shut`，由创建在 VM 建好之后放开。测试里原来要求两次调用之间 `irq_shut` 为 0 的检查，现在允许 EMPTY 的 VM 置着它。定向用例 `vm_vgic_race_test` 的 `case_raise_after_destroy`。

## 教训

- 转交 CPU_OFF 的东西时，要看全这个 vCPU 能留下的所有地方：LR、待决集合、正在路上的 raise。
- 锁内翻译、锁外生效，等于没有锁住：生效那一步要和翻译放在同一段锁里。
- 一个状态的“开”和“关”要配在同一个生命周期两端：销毁关、创建开，中间的 EMPTY 不算可用。
