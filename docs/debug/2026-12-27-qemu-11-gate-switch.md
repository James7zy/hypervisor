# 门禁 QEMU 换成 11.1.4：AMD-Vi 故障事件补丁，以及 S 主机的校准

**结论**：
- 2026-12-27 起，D 上的门禁用 QEMU 11.1.4，和 GitHub CI 同一个版本。
- D 的 x86_64 二进制在 CI 那套 x86 补丁之外，多打一个 `remote-gate/amdvi-fault-bus.patch`。没有它，`X86=svm make test-x86-dm` 因 IOMMU 故障预算失败。测试本身没改。
- 主机 S 可以跑 host 测试和没有时间窗口的场景，不能当合入门禁。

## D 上的二进制

| 二进制 | sha256 前 8 位 | 内容 |
|---|---|---|
| `qemu-system-aarch64` | ~~bc8c25a5~~ 17eed773 | 11.1.4 + arm-stxr-event、arm-eret-clrex-event（见下） |
| `qemu-system-x86_64` | 20d535f8 | 11.1.4 + ignne、h317（EVENTINJ 重投）、amdvi-legacy-pt + amdvi-fault-bus |

- 2026-12-28 补：aarch64 换成 17eed773，`/opt/qemu` 指向 `qemu-11.1.4-wfe`（x86_64 不变）。原来的 bc8c25a5 会让 `LDXR` 之后被打断的 WFE 一直睡着，见[事件寄存器](2026-12-28-qemu-wfe-event-register.md)。GitHub CI 的 QEMU 没有这两个补丁。
- 前三个补丁和 `.github/patches/qemu-11.1.4-x86.patch` 改的是同样的文件（`fpu_helper.c`、`svm_helper.c`、`amd_iommu.c/h`）。两者内容一致，是从文件列表推断的，没有逐行比对。
- 构建脚本是 `remote-gate/qbuild-faultbus.sh`。`/opt/qemu` 指向 `qemu-11.1.4-faultbus`；`qemu-11.1.4`、`qemu-9.2.4` 留在旁边做对比。
- 9.2.4 上手工补的 virqrace（`svm_helper.c` 里 VIRQ 位的原子读-改-写）不用再打：11.1.4 已经改用原子操作（[11.1.4 事件日志记录](2026-12-24-qemu-11-amdvi-event-log.md)第 5 节）。

## amdvi-fault-bus.patch

修的就是[11.1.4 事件日志记录](2026-12-24-qemu-11-amdvi-event-log.md)第 2、3 节那两处。只改报告，不改翻译和权限：
- `amdvi_setevent_bits()` 的掩码改用 `bitpos`（`start % 64`）。原来按 `start` = 64 移位，事件里的地址读出来是 0。
- 页故障和 PTE 读失败的 DeviceID 带上总线号（`PCI_BUILD_BDF(pci_bus_num(as->bus), as->devfn)`）。原来只有 devfn，根端口后面的功能被报成 bus 0 上的设备，门禁记成 `dev 0x0 (unassigned)`，用光了共用的“从未分配”额度。

带补丁跑 `X86=svm make test-x86-dm` 通过（这次运行的日志不在本记录引用的目录里）。

## S 主机的校准（develop a1a1d746，`remote-gate/run-s.sh`，`remote-gate/s/cal/`）

S 是 2.0 GHz 的 Xeon，门禁在限了 CPU 和内存的 Docker 容器里跑。`cal/sum` 里的结果：

| 目标 | rc | 用时 |
|---|---|---|
| `make host-test` | 0 | 346 s |
| `X86=vmx make test-x86` | 0 | 133 s |
| `make test` | 2 | 371 s |
| `make test-linux`（两次） | 2 | 669 s、652 s |
| `X86=svm make test-x86-dm` | 2 | 141 s |
| `X86=vmx make test-x86-dm` | 2 | 48 s |

- `test-qemu-throttle` 通过（`cal/thr0.log`：ALL PASS）。
- `test-linux` 失败在时间窗口上：复位后 RAM 回来用了 20.8 s 和 21.6 s，上限是 15 s（`cal/lin1.log`、`lin2.log`）。
- `make test` 和 `test-x86-dm` 也是在时间窗口上失败；本记录只核对了 `cal/sum` 的 rc，没有逐个摘日志。
- 所以合入门禁留在 D。S 用来跑 host 竞态 / 随机测试的长跑，和没有时间窗口的测试。
