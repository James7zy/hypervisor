# HSM-001：HSM 内核模块骨架与 ioctl ABI

> **Status:** 设计（关卡①）。日期 2026-11-28。范围锁：单切片、一个会话。
> Linear [H-111](https://linear.app/jamestam/issue/H-111/hsm-001-hsm-内核模块骨架与-ioctl-abi)。
> 前置：guest 内核已启用模块（`20dee35`）并重建 Image；`guest/linux-6.12-qemu_virt.config`
> 与 gate pin 已更新。

## 背景与事实

DM 只能通过 HSM 触达 EL2；HSM-001 先交付这条通道的最小闭环：
`/dev/acrn_hsm` 同型字符设备 + ioctl 契约 + 一次真实 HVC。不是完整 HSM。

已确认：

- vendor hypercall `HC_VERSION = 0x87000000`，ABI 0.4；约定 `x0 = HC_OK/负数`，
  `x1 = 版本 (major<<16 | minor)`（`vmexit.c:handle_hvc`）。
- guest 内核 `CONFIG_MODULES=y`、`CONFIG_DEVTMPFS=y`；initramfs 的 `/init` 是
  repo 的 `guest/initramfs-init.sh`（busybox），启动后 `exec /bin/sh`。
- Linux gate（`tests/run_linux_xvm_test.py`）在 QEMU 里驱动两个 VM 的控制台；
  init 的额外输出会进入 transcript，可做固定字符串断言。
- initramfs 是外部构建产物，`tests/linux-gate.sha256` 第 2 行固定其 sha。

## 目标

1. `guest/hsm/` 内核模块：
   - misc 字符设备 `acrn_hsm`（`/dev/acrn_hsm`，mode 0600）；
   - `HV_HSM_IOCTL_VERSION`：用 `arm_smccc_1_1_hvc()` 执行 HVC `HC_VERSION`
     （helper 固定 r0-r3 并声明 clobber），`res.a0 == ~0UL` → `-ENOSYS`，
     其它非 0 → `-EIO`；成功把 `res.a1` 版本经 `copy_to_user` 返回 `unsigned int`；
     未知 ioctl → `-ENOTTY`；`file_operations.owner = THIS_MODULE`。
2. `guest/hsm/hsm_uapi.h`：DM/测试共用的 ioctl 号与 HC id（注释指向
   `hypervisor/include/hypercall.h`）。
3. `guest/hsm/hsm_test.c`：静态 aarch64 用户态测试：打开设备、ioctl，
   同时验证未知 ioctl 返回 `ENOTTY`；成功打印
   `HSM: vm<N> version <major>.<minor>`；任一失败打印 `HSM: ... failed` 并非零退出。
4. 构建：`make hsm HSM_KERNEL_DIR=<linux tree>` 产出 `build/hsm/hsm.ko` 与
   `build/hsm/hsm_test`；不在默认 `make`/`make test` 中（需要内核树）。
5. initramfs：`guest/initramfs-init.sh` 在 boot 时**只加载**模块（失败打印
   `HSM: vm<N> load failed`）；Linux gate 在聚焦到每个 VM 后运行 `/hsm_test <vm>`，
   并检查 `/proc/modules` 含 `acrn_hsm`；重建 initramfs，更新 pin 第 2 行。
   boot 阶段不跑 ioctl：两 VM 的 TX 共享同一 UART、会逐字节交错。

## 非目标

- 不做 VM 创建/io_req/中断注入等真实 HSM ioctl（HSM-002/007）。
- 不做用户态 DM（DM-001）。
- 不做模块签名/权限策略；设备 0600、root 可访问。
- 不区分 Service VM/User VM 的 HSM 角色；同一 initramfs 在两个 VM 都加载模块，
  `HC_VERSION` 对任何 VM 可用。最终模型里只有 Service VM 用它。
- 不把内核模块/测试二进制入库；只入库源码、init 脚本、构建入口与 pin。

## 设计

### UAPI

```c
/* guest/hsm/hsm_uapi.h */
#define HV_HSM_IOCTL_MAGIC          'H'
#define HV_HSM_IOCTL_VERSION        _IOR(HV_HSM_IOCTL_MAGIC, 0, unsigned int)
#define HV_HSM_HC_VERSION           0x87000000U   /* hypercall.h HC_VERSION */
```

### 模块

```mermaid
flowchart LR
    T["hsm_test (userspace)"] -->|open/ioctl| D["/dev/acrn_hsm (misc)"]
    D --> M["hsm.c: hsm_ioctl"]
    M -->|hvc #0 x0=HC_VERSION| E["EL2 handle_hvc"]
    E -->|x0=rc, x1=version| M
    M -->|copy_to_user| T
```

- `hsm_hvc_version(u32 *out)`：`struct arm_smccc_res res;
  arm_smccc_1_1_hvc(HV_HSM_HC_VERSION, 0, &res);`；`res.a0 == ~0UL` → `-ENOSYS`，
  非 0 → `-EIO`，否则 `*out = (u32)res.a1`。不使用裸 `"r"` 约束，避免编译器把
  参数放进非 x0/x1 寄存器。
- `hsm_ioctl`：只处理 `HV_HSM_IOCTL_VERSION`；`copy_to_user` 失败 `-EFAULT`；
  其它命令 `-ENOTTY`。
- `file_operations`：`.owner = THIS_MODULE`（无它时打开 fd 不钉住模块，`rmmod`
  会 use-after-free）；`unlocked_ioctl`；`llseek = no_llseek`。
- `misc_register` / `misc_deregister`；`MODULE_LICENSE("GPL")`。
- 设备名 `acrn_hsm`；`.mode = 0600`。

### 构建

- `guest/hsm/Makefile`：`obj-m := hsm.o`。
- repo `Makefile` 目标 `hsm`：
  - 要求 `HSM_KERNEL_DIR` 非空（本地路径不入库）；
  - `$(MAKE) -C $(HSM_KERNEL_DIR) M=$(abspath guest/hsm) ARCH=arm64
    CROSS_COMPILE=$(CROSS_COMPILE_arm64) modules`；
  - `$(CROSS_COMPILE_arm64)gcc -static -O2 -Iguest/hsm -o build/hsm/hsm_test
    guest/hsm/hsm_test.c`；
  - 把 `.ko` 拷到 `build/hsm/`。

### initramfs 与 gate

- `guest/initramfs-init.sh` 在 `exec /bin/sh` 之前**只加载模块**：
  ```sh
  if [ -e /hsm.ko ]; then
      insmod /hsm.ko || echo "HSM: vm${VM} load failed"
  else
      echo "HSM: vm${VM} module missing"
  fi
  ```
- initramfs 重建：解包现有 `/tmp/initramfs.cpio.gz`，放入 `hsm.ko`/`hsm_test`
  （`hsm_test` 0755），替换 `init`，保留 busybox 的相对软链，重新打包；
  `tests/linux-gate.sha256` 第 2 行更新。
- `tests/run_linux_xvm_test.py` 在每个 VM 聚焦后：
  ```python
  assert re.search(r"^hsm\s", q.command("cat /proc/modules"), re.M)
  out = q.command(f"/hsm_test {vm}")
  assert out.strip() == f"HSM: vm{vm} version 0.4"
  ```
  模块名是 `hsm`，设备名是 `acrn_hsm`；版本 0.4 与当前 `HC_VERSION` 一致，
  ABI 升版时同步更新。
- boot 阶段不跑 `/hsm_test`：两个 VM 的输出会逐字节交错，固定字符串断言会抖。

### 设计模式检查

复用 Linux misc 设备模式、repo 现有 initramfs/gate 构建流程与 hypercall 表；
不引入新的 HSM 框架或 ioctl 分发抽象。UAPI 头是 DM/HSM/测试的唯一边界。

## 验证

- `make hsm HSM_KERNEL_DIR=<tree>`：`hsm.ko` 与静态 `hsm_test` 生成；
  `modinfo -F vermagic hsm.ko` 与 Image 的 `6.12.103-hv+` 一致。
- 重建 initramfs，更新 pin 第 2 行；`make test-linux` exit 0，`Linux XVM PASS`；
  每个 VM 聚焦后 `/proc/modules` 含 `acrn_hsm`，`/hsm_test <vm>` 输出精确等于
  `HSM: vm<vm> version 0.4`（测试内部同时验证未知 ioctl 的 `ENOTTY`）。
- 负路径由 `hsm_test` 内部的未知 ioctl 覆盖；设备缺失/模块未加载时聚焦测试失败。
- `make test` 不受影响（无 hypervisor 源码变化）。

## 风险与已知缺口

- UAPI 的 `HV_HSM_HC_VERSION` 是复制常量；`make test` 已钉住 `HC_VERSION` 的 id
  与 0.4，Linux gate 再兜住 guest 路径。后续可拆一个 freestanding 的
  `hypercall_ids.h` 共享给两边（本片不做）。
- 模块在 user VM 也加载；`HC_VERSION` 是 `HC_ROLE_ANY` 的只读调用，不构成权限提升。
- initramfs 是外部产物；重建脚本在 devlog，仓库只存 init 脚本与 pin。
- 静态 glibc 测试二进制会增大 initramfs；当前远低于 64 MB gap。
- 模块无签名；只能加载本地构建的 `.ko`（本切片范围）。
- 设备 0600；DM 以 root 运行时可访问；后续权限策略由 HSM-002/DM 定。
