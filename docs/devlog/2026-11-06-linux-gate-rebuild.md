# Linux gate 重建与复验（2026-11-06）

> 状态：复验完成，三 gate 全绿。本文记录从零重建 Linux gate 的步骤与 `poweroff -f` 陷阱，
> 供后续复验复用；本轮复验结论与已知限制见
> [本轮报告](../reports/2026-11-06-m11-c-reverification.md)。
> 关联：[当前架构](../reference/arm/current-architecture.md)、
> [M11 片 C 回归修复 devlog](2026-11-05-m11-c-regression-fix.md)。

## 是什么

Linux gate 是 `make test` 之外的第二道硬件验收：用未改动的 arm64 Linux `Image` + BusyBox
initramfs 起两个真实 VM，验证 2×2-on-2 共享拓扑下 vtimer、跨 VM SYSTEM_OFF 与幸存 VM 存活。
`make test` 只覆盖裸金属 SVM 场景；Linux gate 覆盖真实 guest 内核路径（PSCI SYSTEM_OFF 经 HVC 陷阱）。

## 前置构建（镜像均为构建产物，不入库）

1. Linux `Image`（内核源 `../linux-6.12.103/`，配置 `guest/arm64/linux-6.12-qemu_virt.config`）：

   ```sh
   cp guest/arm64/linux-6.12-qemu_virt.config ../linux-6.12.103/.config
   cd ../linux-6.12.103
   make ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- olddefconfig
   make -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- Image
   ```

   > **2026-12-01 修订（DM-006/ARM、DM-007）**：配置里 `CONFIG_VIRTIO=m`、`CONFIG_VIRTIO_MMIO=m`、
   > `CONFIG_VIRTIO_CONSOLE=m`（带出 `HVC_DRIVER=y`），目标改为
   > `Image modules`；`drivers/virtio/{virtio,virtio_ring,virtio_mmio}.ko` 放进 initramfs 根目录（见
   > HSM-001 devlog 的 initramfs 配方）。本机实际用的工具链前缀是 `aarch64-none-linux-gnu-`。
   > Image 与 initramfs 两行 sha256 一起更新。

2. BusyBox initramfs（`../busybox/busybox` 已构建，applet 集合见其 `.config`）：

   ```sh
   mkdir -p /tmp/ir/{bin,dev,proc,sys,etc,tmp}
   cp ../busybox/busybox /tmp/ir/bin/busybox
   cd /tmp/ir/bin && ./busybox --install -s .   # 全部 applet 软链，见下方 2026-11-07 修订
   cd /tmp/ir && cp <repo>/guest/initramfs-init.sh init && chmod +x init
   find . | cpio -o -H newc | gzip -9 > /tmp/initramfs.cpio.gz
   ```

   > **2026-11-07 修订（片 D 发现）**：原来此处枚举 `sh ash hush mount cat echo mdev mknod
   > sync poweroff reboot sleep dd ls ps`，漏了 `make test-linux` 驱动需要的 `grep` 与
   > `taskset`——按那份清单重建出来的镜像跑到幸存者阶段就红（`taskset: not found`）。
   > 改为 `busybox --install -s`（软链只占目录项），不再枚举。也因此：**2026-11-06 报告
   > 里"三 gate 全绿"那一次用的镜像不是这份配方产出的 `addf42a`**，两者不是同一个文件；
   > 当天结论在引擎上仍成立，但该段的口径以本修订为准。

   > **2026-11-27 修订（HV-004 T3 复验）**：本机 busybox 的 `busybox --install -s .` 生成的是
   > 指向构建目录绝对路径的软链（`bin/sh -> /tmp/ir/bin/busybox`），initramfs 进 guest 后
   > 全部悬空，内核报 `No working init found`。改用相对软链：
   > `for app in $(./busybox --list); do ln -sf busybox "$app"; done`。
   > 重建后的镜像 sha256 已更新到 `tests/integration/linux-gate.sha256` 第 2 行。

   > **2026-12-02 修订（DM-002/ARM）**：VM0 的 initramfs 还带着 DM 拉起 VM2 用的镜像。VM2 的 initrd 是同一份 busybox
   > rootfs，只是不放 HSM、DM 与 virtio 模块（`init` 照常读 `hv.vm=`，打印 `HSM: vm2 module missing` 属正常）：
   >
   > ```sh
   > mkdir ir2 && cp -a ir/bin ir/dev ir/etc ir/proc ir/sys ir/tmp ir/init ir2/
   > cp ir/virtio.ko ir/virtio_ring.ko ir/virtio_mmio.ko ir/virtio_console.ko ir2/   # DM-005/ARM：VM2 的 hvc0
   > (cd ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n > ../vm2-initrd.cpio.gz)
   > mkdir -p ir/vm2 && cp vm2-initrd.cpio.gz ir/vm2/initrd.cpio.gz
   > cp ../linux-6.12.103/arch/arm64/boot/Image ir/vm2/Image     # 与 VM0/VM1 同一个 Image
   > (cd ir && find . | sort | cpio -o -H newc --quiet | gzip -9n > /tmp/initramfs.cpio.gz)
   > ```
   >
   > 压缩后约 4.9 MB，仍在 DTS 里 16 MB 的 initrd 上界之内。只改了 `tests/integration/linux-gate.sha256` 第 2 行。

   > **2026-12-02 修订（DM-008）**：内核配置加 `CONFIG_BLK_DEV=y`、`CONFIG_VIRTIO_BLK=m`、`CONFIG_EXT2_FS=m`（不开
   > `EXT2_FS_XATTR`，免得要 `mbcache.ko`），重建 `Image modules`；**Image 变了，两行 sha256 都更新**，`hsm.ko` 与 virtio
   > 模块都要按新内核重建 / 重拷。VM2 initrd 再加 `drivers/block/virtio_blk.ko`、`fs/ext2/ext2.ko`；VM0 initramfs 加
   > VM2 的磁盘镜像（种子目录里放 `hello.txt` 与 `bin/busybox`，`hello.txt` 的 md5 写在 `tests/integration/run_linux_xvm_test.py` 的
   > `VBLK_SEED_MD5`）：
   >
   > ```sh
   > mkdir -p seed/bin && printf 'hyper virtio-blk seed file\n' > seed/hello.txt && cp ir/bin/busybox seed/bin/
   > mke2fs -q -t ext2 -b 1024 -O ^ext_attr,^resize_inode -E root_owner=0:0 -d seed ir/vm2/disk.img 8M
   > ```
   >
   > 压缩后约 6.2 MB。

   > **2026-12-02 修订（DM-009）**：内核配置再加 IPv4（`NET`、`INET`、`NETDEVICES`）、`TUN=m`、`VIRTIO_NET=m`（自动带出
   > `NET_FAILOVER=m`、`FAILOVER=m`），关 `IPV6`、`NETFILTER`、`WLAN`、`ETHERNET`、`UNIX`；Image 约 6.4 MB，**两行 sha256 都更新**，
   > `hsm.ko` 与全部模块按新内核重建 / 重拷。VM0 initramfs 根目录加 `drivers/net/tun.ko`；VM2 initrd 加 `net/core/failover.ko`、
   > `drivers/net/net_failover.ko`、`drivers/net/virtio_net.ko`。压缩后约 6.9 MB。

   > **2026-12-02 修订（HSM-007/AMD）**：`guest/hsm/hsm.c` 改了（hypercall 封装分架构，arm64 的 vendor 前缀移进封装），内核没变。
   > 只换 initramfs 根目录的 `hsm.ko`，**只更新第 2 行 sha256**。不在源目录里构建：
   >
   > ```sh
   > T=$(mktemp -d) && mkdir "$T/m" "$T/ir"
   > cp guest/hsm/hsm.c guest/hsm/hsm_hc.h guest/hsm/hsm_uapi.h guest/hsm/Makefile "$T/m/"
   > make -C ../linux-6.12.103 ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M="$T/m" modules
   > (cd "$T/ir" && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet) && cp "$T/m/hsm.ko" "$T/ir/"
   > (cd "$T/ir" && find . | sort | cpio -o -H newc --quiet | gzip -9n) > "$T/new.cpio.gz"
   > cp "$T/new.cpio.gz" /tmp/initramfs.cpio.gz
   > ```

   > **2026-12-02 修订（DM-002/AMD）**：DM 的启动代码拆成 core 与 `arch/arm64/` 两半，arm64 行为不变。按上面的办法只换 initramfs 根目录的 `/hyper-dm`（`make dm` 的 `build/dm/hyper-dm`），**只更新第 2 行 sha256**。

   > **2026-12-03 修订（H-244）**：`guest/hsm/hsm.c` 改了（arm64 线上号段 `0x86`、加载前查 SMCCC 1.1 通道与 Call UID），内核没变。
   > 按上面 HSM-007/AMD 的办法只换 initramfs 根目录的 `hsm.ko`，**只更新第 2 行 sha256**。旧 `hsm.ko` 在新 hypervisor 上拒绝加载（VERSION 调用回 NOT_SUPPORTED）。

   > **2026-12-03 修订（H-224）**：DM 从 Service VM 的 `/sys/firmware/fdt` 派生 VM2 的设备树，`hyper-dm` 变了，内核没变。
   > 按上面 DM-002/AMD 的办法只换 initramfs 根目录的 `/hyper-dm`，**只更新第 2 行 sha256**。镜像先打在 worktree 的
   > `build/gate/initramfs.cpio.gz`（`make test-linux LINUX_INITRD=$PWD/build/gate/initramfs.cpio.gz` 验证），合入后才复制到
   > `/tmp/initramfs.cpio.gz`，避免并行的 gate 读到半途换掉的共享镜像。VM0 的内核要有 `CONFIG_OF_EARLY_FLATTREE` 与 `CONFIG_SYSFS`
   > （`/sys/firmware/fdt` 由 `of_fdt_raw_init` 创建），本配置都有。

   > **2026-12-03 修订（H-169）**：DM 给 VM2 加了 PL031（`hyper-dm` 变了），内核没变。gate 内核既没有 RTC 驱动（`RTC_CLASS` 关）
   > 也没有 `/dev/mem`（`DEVMEM` 关），VM2 读写 RTC 寄存器靠树外模块 `tests/guest/mmio_peek/`，它放进 **VM2 的 initrd**。
   > 换 `/hyper-dm` 之外再套一层，**只更新第 2 行 sha256**：
   >
   > ```sh
   > T=$(mktemp -d) && mkdir "$T/m" "$T/ir" "$T/ir2"
   > cp tests/guest/mmio_peek/mmio_peek.c tests/guest/mmio_peek/Makefile "$T/m/"
   > make -C ../linux-6.12.103 ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M="$T/m" modules
   > (cd "$T/ir" && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd "$T/ir2" && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet) && cp "$T/m/mmio_peek.ko" "$T/ir2/"
   > (cd "$T/ir2" && find . | sort | cpio -o -H newc --quiet | gzip -9n) > "$T/ir/vm2/initrd.cpio.gz"
   > cp build/dm/hyper-dm "$T/ir/hyper-dm"
   > (cd "$T/ir" && find . | sort | cpio -o -H newc --quiet | gzip -9n) > build/gate/initramfs.cpio.gz
   > ```
   >
   > 之后的票只换 `/hyper-dm` 时，以装好的 `/tmp/initramfs.cpio.gz` 为底，`mmio_peek.ko` 自然保留。下次因别的原因重建
   > Image 时，加 `CONFIG_RTC_CLASS=y`、`CONFIG_RTC_DRV_PL031=y`，gate 改查 `/dev/rtc0` 与 `hwclock`（后续票）。

   > **2026-12-03 修订（H-234，顺带 H-282）**：内核配置加 `CONFIG_PCI=y`、`CONFIG_PCI_HOST_GENERIC=y`（VM2 用 pci-host-generic 枚举 DM 的
   > ECAM 总线）和 `CONFIG_RTC_CLASS=y`、`CONFIG_RTC_DRV_PL031=y`、`CONFIG_RTC_HCTOSYS=y`（VM2 绑定 DM 的 PL031，`/dev/rtc0`、`hwclock`），
   > 其余是 `olddefconfig` 的连带项；`VIRTIO_PCI` 不开。Image 约 6.8 MB。**Image 变了，两行 sha256 都更新**；`hsm.ko`、`mmio_peek.ko`
   > 与全部内核模块按新内核重建 / 重拷，`/vm2/Image` 换成新 Image，`/hyper-dm` 也换了。VM0 / VM1 的树没有 `pci` 节点，行为不变。
   > 并行的 gate 读着共享的源目录与 `/tmp` 镜像，所以**在源目录的私有副本里构建**，产物先放 worktree，合入后再换装：
   >
   > ```sh
   > cp -a ../linux-6.12.103 ../linux-6.12.103-pci && K=../linux-6.12.103-pci
   > cp guest/arm64/linux-6.12-qemu_virt.config $K/.config
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
   > make -C $K -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- Image modules
   > T=$(mktemp -d) && mkdir "$T/hsm" "$T/peek" "$T/ir" "$T/ir2"
   > cp guest/hsm/hsm.c guest/hsm/hsm_hc.h guest/hsm/hsm_uapi.h guest/hsm/Makefile "$T/hsm/"
   > cp tests/guest/mmio_peek/mmio_peek.c tests/guest/mmio_peek/Makefile "$T/peek/"
   > for m in hsm peek; do make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M="$T/$m" modules; done
   > (cd "$T/ir" && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd "$T/ir2" && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > # 两层里的每个 .ko 换成新的：hsm.ko、mmio_peek.ko 用上面两个；其余取 $K 下的
   > # drivers/virtio/{virtio,virtio_ring,virtio_mmio}.ko drivers/char/virtio_console.ko
   > # drivers/net/{tun,virtio_net,net_failover}.ko net/core/failover.ko
   > # drivers/block/virtio_blk.ko fs/ext2/ext2.ko
   > cp $K/arch/arm64/boot/Image "$T/ir/vm2/Image"
   > (cd "$T/ir2" && find . | sort | cpio -o -H newc --quiet | gzip -9n) > "$T/ir/vm2/initrd.cpio.gz"
   > make dm && cp build/dm/hyper-dm "$T/ir/hyper-dm"
   > (cd "$T/ir" && find . | sort | cpio -o -H newc --quiet | gzip -9n) > build/gate/initramfs.cpio.gz
   > make test-linux LINUX_IMAGE=$K/arch/arm64/boot/Image LINUX_INITRD=$PWD/build/gate/initramfs.cpio.gz
   > ```
   >
   > 模块的 vermagic 仍是 `6.12.103-hv+ SMP mod_unload aarch64`。压缩后约 7.1 MB。gate 不再需要 `mmio_peek.ko` 读 RTC 的时间（rtc0 就有），
   > 它留着做寄存器级与坏访问的检查（DM-015、DM-012/ARM）。

   > **2026-12-03 修订（H-193）**：DM 加了 virtio-rnd（`hyper-dm` 变了）。内核配置加 `CONFIG_HW_RANDOM=m`、`CONFIG_HW_RANDOM_VIRTIO=m`，
   > 并显式关掉 `olddefconfig` 默认带出的 `HW_RANDOM_ARM_SMCCC_TRNG`（hypervisor 不实现 SMCCC TRNG）。**只编模块，Image 不变，只更新第 2 行
   > sha256**：`make modules` 不重链 vmlinux，树里也没有内建对象依赖 `HW_RANDOM*`；本配置没有 `MODVERSIONS`，vermagic 一致即可加载。
   >
   > ```sh
   > cp -a ../linux-6.12.103 ../linux-6.12.103-rng && K=../linux-6.12.103-rng
   > cp guest/arm64/linux-6.12-qemu_virt.config $K/.config
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
   > make -C $K -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- modules
   > modinfo -F vermagic $K/drivers/char/hw_random/virtio-rng.ko     # 6.12.103-hv+ SMP mod_unload aarch64
   > G=build/gate && mkdir -p $G/work/ir $G/work/ir2
   > (cd $G/work/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd $G/work/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > cp $K/drivers/char/hw_random/rng-core.ko $K/drivers/char/hw_random/virtio-rng.ko $G/work/ir2/
   > (cd $G/work/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/work/ir/vm2/initrd.cpio.gz
   > make dm && cp build/dm/hyper-dm $G/work/ir/hyper-dm
   > (cd $G/work/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 单独编两个 `.ko`（`make drivers/char/hw_random/virtio-rng.ko`）不行：单目标的 modpost 不读整树的符号表，报 virtio 符号未定义。
   > 共享源目录的 `.config` 仍是旧的；之后在共享树里编模块的票先把本配置拷进去，或以 `../linux-6.12.103-rng` 为 `make -C` 的树。

   > **2026-12-03 修订（H-191）**：HSM 加了 trace / log 设备（`hsm.c` 改名 `hsm_main.c`，新增 `hsm_trace.c`），VM0 加收集器 `/hyper-trace`。
   > 内核、VM2 的 initrd 都不变，**只更新第 2 行 sha256**。增量只有两个文件（`hsm.ko` 换新、`/hyper-trace` 新增），以装好的 `/tmp/initramfs.cpio.gz`
   > （`285aa53c…`）为底；并行的票在这之上再换自己的文件即可：
   >
   > ```sh
   > K=../linux-6.12.103-rng G=build/gate && mkdir -p $G/hsm $G/ir
   > cp guest/hsm/hsm_main.c guest/hsm/hsm_trace.c guest/hsm/hsm_hc.h guest/hsm/hsm_uapi.h guest/hsm/Makefile $G/hsm/
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M=$PWD/$G/hsm modules
   > make hyper-trace                                    # build/trace/hyper-trace，静态 arm64
   > (cd $G/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > cp $G/hsm/hsm.ko $G/ir/hsm.ko && cp build/trace/hyper-trace $G/ir/hyper-trace
   > (cd $G/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 模块的源文件从此是两个：以后的配方拷 `hsm_main.c` 和 `hsm_trace.c`（`tests/x86/linux/build.sh` 已改）。压缩后约 7.3 MB。

   > **2026-12-03 修订（H-171）**：DM 加了 ivshmem-plain（`hyper-dm` 变了），VM2 的 initrd 多一个用户态工具 `/resource_peek`（mmap sysfs 的
   > PCI resource 文件，单条 LDR/STR 读写）。内核与模块都不变，**只更新第 2 行 sha256**。以装好的 `/tmp/initramfs.cpio.gz` 为底（H-191 之后的
   > `3380f217…`），增量只有这两项，底换了就照原样重跑：
   >
   > ```sh
   > G=build/gate && rm -rf $G/work && mkdir -p $G/work/ir $G/work/ir2
   > (cd $G/work/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd $G/work/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > aarch64-none-linux-gnu-gcc -static -O2 -s -Wall -Wextra -Werror -o $G/work/ir2/resource_peek \
   >     tests/guest/resource_peek/resource_peek.c
   > (cd $G/work/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/work/ir/vm2/initrd.cpio.gz
   > make dm && cp build/dm/hyper-dm $G/work/ir/hyper-dm
   > (cd $G/work/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > sed -i "2s/^[0-9a-f]*/$(sha256sum $G/initramfs.cpio.gz | cut -d' ' -f1)/" tests/integration/linux-gate.sha256
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 解包没有 `-m`，文件时间是解包时刻，所以每次重建的 sha256 都不同，以第 2 行为准。Service VM 的 `/dev/shm` 由 gate 自己挂 tmpfs
   > （`init` 不挂），镜像里不需要。

   > **2026-12-03 修订（H-190）**：HSM 加了 ioeventfd / irqfd（新源文件 `hsm_eventfd.c`、头 `hsm_ioeventfd.h`），`/hsm_test` 加了 `iofd`，
   > DM 的 virtio-rnd 改走 eventfd（`hyper-dm` 变了）。内核与 VM2 的 initrd 都不变，**只更新第 2 行 sha256**。以装好的
   > `/tmp/initramfs.cpio.gz`（H-171 之后的 `5ab68917…`）为底，换三个文件：
   >
   > ```sh
   > K=../linux-6.12.103-rng G=build/gate && rm -rf $G/hsm $G/work && mkdir -p $G/hsm $G/work/ir
   > cp guest/hsm/hsm_main.c guest/hsm/hsm_trace.c guest/hsm/hsm_eventfd.c guest/hsm/hsm_ioeventfd.h \
   >     guest/hsm/hsm_hc.h guest/hsm/hsm_uapi.h guest/hsm/Makefile $G/hsm/
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M=$PWD/$G/hsm modules
   > make dm
   > (cd $G/work/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > cp $G/hsm/hsm.ko $G/work/ir/hsm.ko && cp build/dm/hyper-dm $G/work/ir/hyper-dm
   > aarch64-none-linux-gnu-gcc -static -O2 -s -Iguest/hsm -o $G/work/ir/hsm_test tests/guest/hsm_test/hsm_test.c
   > (cd $G/work/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > sed -i "2s/^[0-9a-f]*/$(sha256sum $G/initramfs.cpio.gz | cut -d' ' -f1)/" tests/integration/linux-gate.sha256
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 模块的源文件从此是三个加一个头：以后的配方拷 `hsm_eventfd.c` 和 `hsm_ioeventfd.h`（`tests/x86/linux/build.sh` 已改）。
   > 版本期望是 1.6（hypervisor 与 HSM 一起升，ADR-0035 的 H-190 修订）。

   > **2026-12-04 修订（H-194）**：DM 加了 virtio-input（`hyper-dm` 变了）。内核配置加 `CONFIG_INPUT_EVDEV=m`、`CONFIG_INPUT_MISC=y`
   > （菜单开关，下面只开 `CONFIG_INPUT_UINPUT=m`）、`CONFIG_VIRTIO_INPUT=m`。**只编模块，Image 不变，只更新第 2 行 sha256**：`make modules`
   > 不重链 vmlinux（`Image` 的时间戳与 `bd67015b…` 都不变），树里没有一个 `.cmd` 依赖 `include/config/{INPUT_EVDEV,INPUT_MISC,INPUT_UINPUT,VIRTIO_INPUT}`。
   > 模块树是私有副本 `../linux-6.12.103-input`（从 `-rng` 复制，`-rng` 与共享树不动）。Service VM 根目录加 `evdev.ko`、`uinput.ko`、`/vinput`
   > （`tests/guest/vinput/vinput.c`）并换 `/hyper-dm`；VM2 的 initrd 加 `evdev.ko`、`virtio_input.ko`、`/vinput`。以 H-190 的 initramfs（`0b536d4e…`）为底：
   >
   > ```sh
   > cp -a ../linux-6.12.103-rng ../linux-6.12.103-input && K=../linux-6.12.103-input
   > cp guest/arm64/linux-6.12-qemu_virt.config $K/.config
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig    # 与 guest 配置逐字相同
   > make -C $K -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- modules
   > modinfo -F vermagic $K/drivers/virtio/virtio_input.ko                     # 6.12.103-hv+ SMP mod_unload aarch64
   > grep -rlE 'include/config/(INPUT_EVDEV|INPUT_MISC|INPUT_UINPUT|VIRTIO_INPUT)\b' --include='*.cmd' $K   # 空
   > G=build/gate && rm -rf $G/work && mkdir -p $G/work/ir $G/work/ir2
   > (cd $G/work/ir && zcat <H-190 的 initramfs.cpio.gz> | cpio -id --quiet)
   > (cd $G/work/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > aarch64-none-linux-gnu-gcc -static -O2 -s -Wall -Wextra -Werror -o $G/work/vinput tests/guest/vinput/vinput.c
   > cp $K/drivers/input/evdev.ko $K/drivers/virtio/virtio_input.ko $G/work/vinput $G/work/ir2/
   > (cd $G/work/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/work/ir/vm2/initrd.cpio.gz
   > make dm && cp build/dm/hyper-dm $G/work/ir/hyper-dm
   > cp $K/drivers/input/evdev.ko $K/drivers/input/misc/uinput.ko $G/work/vinput $G/work/ir/
   > (cd $G/work/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > sed -i "2s/^[0-9a-f]*/$(sha256sum $G/initramfs.cpio.gz | cut -d' ' -f1)/" tests/integration/linux-gate.sha256
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 压缩后约 8.2 MB（DTS 的 initrd 上界 16 MB）。之后在模块树里编模块的票以 `../linux-6.12.103-input` 为 `make -C` 的树（它的 `.config`
   > 就是当前的 guest 配置）。

   > **2026-12-04 修订（H-195）**：DM 加了 virtio-i2c（`hyper-dm` 变了），VM0 加测试适配器 `i2c_regchip.ko`（`tests/guest/i2c_regchip/`）。
   > 内核配置加 `CONFIG_I2C=m`、`CONFIG_I2C_CHARDEV=m`、`CONFIG_I2C_VIRTIO=m`。**只编模块，Image 不变，只更新第 2 行 sha256**。
   > `I2C=m` 时 `I2C_BOARDINFO`（无提示的 bool）是 `y`，`i2c-boardinfo.o` 本该进 vmlinux；钉住的 vmlinux 没有它，`make modules` 的
   > modpost 报 `__i2c_board_list` 等三个符号 undefined。私有树里改 `drivers/i2c/Makefile` 一行，把它链进 `i2c-core.ko`；下次重建
   > Image 时撤掉这行。私有树是 `-rng` 的副本（`-rng` 与 `-input` 只读），`.config` 用本仓库的 guest 配置（含 H-194 的输入项，
   > 所以树里也编出 `evdev.ko` 等；只取 i2c 的三个，它们与只开 I2C 时编出的逐字节相同）。以装好的 `/tmp/initramfs.cpio.gz`
   > （H-194 之后的 `d904ccb9…`）为底：
   >
   > ```sh
   > cp -a ../linux-6.12.103-rng ../linux-6.12.103-i2c && K=../linux-6.12.103-i2c G=build/gate
   > cp guest/arm64/linux-6.12-qemu_virt.config $K/.config
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- olddefconfig
   > sed -i 's/^obj-\$(CONFIG_I2C_BOARDINFO)\t+= i2c-boardinfo.o$/i2c-core-$(CONFIG_I2C_BOARDINFO)\t+= i2c-boardinfo.o/' \
   >     $K/drivers/i2c/Makefile
   > make -C $K -j"$(nproc)" ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- modules
   > sha256sum $K/arch/arm64/boot/Image                        # 仍是 bd67015b…（vmlinux 未重链）
   > modinfo -F vermagic $K/drivers/i2c/i2c-core.ko             # 6.12.103-hv+ SMP mod_unload aarch64
   > mkdir -p $G/regchip && cp tests/guest/i2c_regchip/i2c_regchip.c tests/guest/i2c_regchip/Makefile $G/regchip/
   > make -C $K ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- M=$PWD/$G/regchip modules
   > make dm && rm -rf $G/work && mkdir -p $G/work/ir $G/work/ir2
   > (cd $G/work/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd $G/work/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > cp $K/drivers/i2c/i2c-core.ko $K/drivers/i2c/i2c-dev.ko $G/regchip/i2c_regchip.ko build/dm/hyper-dm $G/work/ir/
   > cp $K/drivers/i2c/i2c-core.ko $K/drivers/i2c/i2c-dev.ko $K/drivers/i2c/busses/i2c-virtio.ko $G/work/ir2/
   > (cd $G/work/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/work/ir/vm2/initrd.cpio.gz
   > (cd $G/work/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/initramfs.cpio.gz
   > sed -i "2s/^[0-9a-f]*/$(sha256sum $G/initramfs.cpio.gz | cut -d' ' -f1)/" tests/integration/linux-gate.sha256
   > make test-linux LINUX_INITRD=$PWD/$G/initramfs.cpio.gz
   > ```
   >
   > 两边的 busybox 已有 `i2cget`、`i2cset`、`i2ctransfer`。压缩后约 8.2 MB。i2c-stub 不能当后备：它只有 SMBus，没有 `master_xfer`。
   > 之后在模块树里编模块的票以 `../linux-6.12.103-i2c` 为 `make -C` 的树（`.config` 是当前 guest 配置，`drivers/i2c/Makefile` 有上面那行）。

   > **2026-12-04 修订（H-196）**：DM 加了 virtio-gpio（`hyper-dm` 变了）。内核配置加 `CONFIG_GPIOLIB=y`、`CONFIG_GPIO_CDEV=y`、
   > `CONFIG_GPIO_VIRTIO=m`、`CONFIG_GPIO_MOCKUP=m`、`CONFIG_DEBUG_FS=y`（gpio-mockup 的拉高 / 拉低在 debugfs），其余是 `olddefconfig`
   > 的连带项。`GPIOLIB` 是 bool，**Image 变了，两行 sha256 都更新**。这次顺带把 `-rng`、`-input`、`-i2c` 三棵私有模块树合成一棵：
   > 两层 initramfs 里**每个** `.ko` 和 `/vm2/Image` 都从同一个 `O=` 目录换新，H-195 对 `drivers/i2c/Makefile` 的那行补丁撤掉
   > （Image 重建后 `i2c-boardinfo.o` 照 kbuild 原意进 vmlinux）。共享源目录有树内构建，不能直接 `O=`；从它的 git HEAD 导出一份
   > 干净源码，树外构建，`nice -n 19`、`-j4`。干净副本没有 `.git`，`setlocalversion` 不再加 `+`，所以显式 `LOCALVERSION=+`，release
   > 仍是 `6.12.103-hv+`。以装好的 `/tmp/initramfs.cpio.gz`（H-195 之后的 `773c25f7…`）为底，`hsm.ko`、`/hsm_test`、`/hyper-dm` 取
   > develop `f75adb9`（含 H-286 的 `hsm_eventfd.c` / `hsm_uapi.h` / `hsm_test.c` 改动）之上的本分支：
   >
   > ```sh
   > B=../linux-build-gpio S=$B/src O=$B/out G=$B/ir
   > mkdir -p $S $O && git -C ../linux-6.12.103 archive HEAD | tar -x -C $S
   > cp guest/arm64/linux-6.12-qemu_virt.config $O/.config        # 本票的配置
   > KM="make -C $S O=$O ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- LOCALVERSION=+"
   > $KM olddefconfig                                        # 与 guest 配置逐字相同
   > nice -n 19 $KM -j4 Image modules
   > cat $O/include/config/kernel.release                    # 6.12.103-hv+
   > grep -c __i2c_board_list $O/System.map                  # 2：boardinfo 在 vmlinux 里
   > mkdir -p $B/m/hsm $B/m/peek $B/m/regchip
   > cp guest/hsm/hsm_main.c guest/hsm/hsm_trace.c guest/hsm/hsm_eventfd.c guest/hsm/hsm_ioeventfd.h \
   >     guest/hsm/hsm_hc.h guest/hsm/hsm_uapi.h guest/hsm/Makefile $B/m/hsm/
   > cp tests/guest/mmio_peek/mmio_peek.c tests/guest/mmio_peek/Makefile $B/m/peek/
   > cp tests/guest/i2c_regchip/i2c_regchip.c tests/guest/i2c_regchip/Makefile $B/m/regchip/
   > for m in hsm peek regchip; do $KM M=$B/m/$m modules; done
   > rm -rf $G && mkdir -p $G/ir $G/ir2
   > (cd $G/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd $G/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet)
   > # 两层里每个 .ko 换成新的：hsm / mmio_peek / i2c_regchip 取 $B/m 下的，其余按文件名在 $O 下找（名字唯一）
   > for k in $G/ir/*.ko $G/ir2/*.ko; do n=$(basename $k); case $n in
   >     hsm.ko) cp $B/m/hsm/$n $k;; mmio_peek.ko) cp $B/m/peek/$n $k;; i2c_regchip.ko) cp $B/m/regchip/$n $k;;
   >     *) cp $(find $O -name $n | head -1) $k;; esac; done
   > aarch64-none-linux-gnu-gcc -static -O2 -s -Iguest/hsm -o $G/ir/hsm_test tests/guest/hsm_test/hsm_test.c   # H-286 改了它
   > aarch64-none-linux-gnu-gcc -static -O2 -s -Wall -Wextra -Werror -o $B/vgpio tests/guest/vgpio/vgpio.c
   > cp $O/drivers/gpio/gpio-mockup.ko $G/ir/
   > cp $O/drivers/gpio/gpio-virtio.ko $B/vgpio $G/ir2/
   > for k in $G/ir/*.ko $G/ir2/*.ko; do modinfo -F vermagic $k; done | sort | uniq -c   # 30 × 6.12.103-hv+ SMP mod_unload aarch64
   > cp $O/arch/arm64/boot/Image $G/ir/vm2/Image
   > (cd $G/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $G/ir/vm2/initrd.cpio.gz
   > make dm && cp build/dm/hyper-dm $G/ir/hyper-dm
   > (cd $G/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $B/initramfs.cpio.gz
   > sed -i "1s/^[0-9a-f]*/$(sha256sum $O/arch/arm64/boot/Image | cut -d' ' -f1)/;2s/^[0-9a-f]*/$(sha256sum $B/initramfs.cpio.gz | cut -d' ' -f1)/" \
   >     tests/integration/linux-gate.sha256
   > make test-linux LINUX_IMAGE=$O/arch/arm64/boot/Image LINUX_INITRD=$B/initramfs.cpio.gz
   > ```
   >
   > 合入后把 `$O/arch/arm64/boot/Image` 拷到钉住的 `../linux-6.12.103/arch/arm64/boot/Image`、`$B/initramfs.cpio.gz` 拷到
   > `/tmp/initramfs.cpio.gz`，再 `sha256sum -c`。共享源目录的树内构建（`.config`、对象）不动，它不再是模块的来源。
   > **从此编模块的票都用 `$KM M=…`**（`../linux-build-gpio`），`-rng`、`-input`、`-i2c` 三棵私有树作废。压缩后约 8.5 MB。

   > **2026-12-04 修订（H-138）**：hypercall ABI 升到 1.10（`INJECT_MSI`），`hsm.ko`、`/hyper-dm` 变了；VM2 的 initrd 加树外模块
   > `tests/guest/ivshmem_msix/`（绑定 ivshmem 的 MSI-X 向量，只计数）。内核没变，**两边都只更新第 2 行 sha256**。ARM 以钉住的
   > `/tmp/initramfs.cpio.gz`（`636abd4a…`）为底：
   >
   > ```sh
   > H=../hv-artifacts/h138 KM="make -C ../hv-artifacts/linux-build-gpio/src O=../hv-artifacts/linux-build-gpio/out LOCALVERSION=+ ARCH=arm64"
   > mkdir -p $H/hsm $H/mod $H/arm/ir $H/arm/ir2
   > cp guest/hsm/hsm_*.c guest/hsm/*.h guest/hsm/Makefile $H/hsm/ && \
   >     cp tests/guest/ivshmem_msix/ivshmem_msix.c tests/guest/ivshmem_msix/Makefile $H/mod/
   > $KM M=$H/hsm modules && $KM M=$H/mod modules
   > (cd $H/arm/ir && zcat /tmp/initramfs.cpio.gz | cpio -id --quiet)
   > (cd $H/arm/ir2 && zcat ../ir/vm2/initrd.cpio.gz | cpio -id --quiet) && cp $H/mod/ivshmem_msix.ko $H/arm/ir2/
   > (cd $H/arm/ir2 && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $H/arm/ir/vm2/initrd.cpio.gz
   > make dm && cp build/dm/hyper-dm $H/arm/ir/hyper-dm && cp $H/hsm/hsm.ko $H/arm/ir/hsm.ko
   > (cd $H/arm/ir && find . | sort | cpio -o -H newc --quiet | gzip -9n) > $H/arm/initramfs.cpio.gz
   > make test-linux LINUX_INITRD=$PWD/$H/arm/initramfs.cpio.gz
   > ```
   >
   > x86 的 gate 从 ARM gate 导入 `ABI`，也要新 `hsm.ko`：以钉住的 `../hv-artifacts/x86-linux-gate/initramfs.cpio.gz`（H-292 之后的
   > `a835df63…`）为底，只换 `lib/hsm.ko`（对着出那个 bzImage 的内核树编：`X=../hv-artifacts/h292/x86-img`，
   > `make -C $X/linux-src O=$X/linux-build ARCH=x86_64 M=…`，**环境里不能有 arm64 的 `CROSS_COMPILE`**）与
   > `bin/hyper-dm`（`make dm-x86`），按 `tests/x86/linux/build.sh` 的 `pack` 打包（`touch -d @0`、`--reproducible`），
   > `make test-x86-linux test-x86-dm X86_LINUX_INITRD=…` 验证。VM2 那层 x86 initrd 不动（它不加载 HSM）。合入后再拷到钉住的路径。

   > **2026-12-06 修订（MSI-X 端到端）**：两边 VM2 那层 initrd 加树外模块 `tests/guest/e1000e_msix/`（ARM 放 `/e1000e_msix.ko`，x86 放
   > `/lib/e1000e_msix.ko`，x86 外层 `/lib` 也放一份）。内核、DM、HSM 都没变，**两边都只更新第 2 行 sha256**。做法同上：ARM 用
   > `$KM M=…` 编、解开钉住的 `/tmp/initramfs.cpio.gz` 与其中的 `vm2/initrd.cpio.gz`、放入模块、按原样打包；x86 对着
   > `../hv-artifacts/x86-linux-gate/linux-build` 编、按 `pack` 打包。完整脚本见 [spec](../superpowers/specs/2026-12-06-hv061d-msix-e2e.md) 的“镜像”。

   > **2026-12-10 修订（SR-IOV 门禁）**：内核配置加 `CONFIG_PCI_IOV=y`、`CONFIG_ETHERNET=y`、`CONFIG_NET_VENDOR_INTEL=y`、
   > `CONFIG_IGB=m`、`CONFIG_IGBVF=m`，`olddefconfig` 连带 `PCI_ATS=y`、`I2C_ALGOBIT=m` 和其余厂商菜单（只是菜单，不开驱动）。
   > igb 必须是模块：`IGB=y` 会把 `I2C` 拉成 `y`，门禁要 insmod 的 `i2c-core.ko` 就没了。**Image 变了，两行 sha256 都更新**，
   > 全部模块对着新树重编，包括 `guest/hsm/`、`tests/guest/` 下的树外模块以及 SP805 的两个模块（源同 H-172 的 `wdt-mod`，配置里没开 `WATCHDOG`）。
   > 外层加 `i2c-algo-bit.ko`、`igb.ko`，`vm2/initrd` 加 `igbvf.ko`，`vm2/Image` 换新内核：
   >
   > ```sh
   > A=../hv-artifacts B=$A/linux-build-sriov O=$B/out
   > KM="make -C $A/linux-build-gpio/src O=$O ARCH=arm64 CROSS_COMPILE=aarch64-none-linux-gnu- LOCALVERSION=+"
   > mkdir -p $O && cp guest/arm64/linux-6.12-qemu_virt.config $O/.config && $KM olddefconfig && $KM -j$(nproc) Image modules
   > mkdir -p $B/m/hsm && cp guest/hsm/hsm_*.c guest/hsm/*.h guest/hsm/Makefile $B/m/hsm/
   > $KM M=$B/m/hsm modules
   > for d in i2c_regchip mmio_peek e1000e_msix edu_dma ivshmem_msix; do
   >     mkdir -p $B/m/$d && cp tests/guest/$d/$d.c tests/guest/$d/Makefile $B/m/$d/
   >     $KM M=$B/m/$d modules
   > done
   > mkdir -p $B/m/wdt && cp $A/archive/h172/wdt-mod/{Kbuild,*.c,*.h} $B/m/wdt/ && $KM M=$B/m/wdt modules
   > # 解开钉住的 initramfs 与其中的 vm2/initrd，每个 .ko 按名字换成 $B/m/*/ 或 $O 里的同名新模块，再加上面三个模块
   > cp $O/arch/arm64/boot/Image $B/ir/vm2/Image   # 两层按原样 find | sort | cpio -o -H newc | gzip -9 打包
   > ```
   >
   > 40 个模块的 vermagic 都是 `6.12.103-hv+ SMP mod_unload aarch64`。压缩后约 8.7 MB。之后编模块用 `$KM M=…`
   > （`../hv-artifacts/linux-build-sriov/out`），`linux-build-gpio/out` 作废（`src` 仍共用）。

   > **2026-12-12 修订（大页）**：内核配置加 `CONFIG_HUGETLBFS=y`（连带 `HUGETLB_PAGE`）、`CONFIG_ARM64_PSEUDO_NMI=y`、
   > `CONFIG_MAGIC_SYSRQ=y`，并显式关掉 `MAGIC_SYSRQ_SERIAL`（串口 BREAK 不该能触发 sysrq）。树换成
   > `../hv-artifacts/linux-build-huge/out`，做法与 SR-IOV 修订相同（`scripts/config -e …` 后 `olddefconfig`），40 个模块全部重编，
   > 不增删模块；外层 `/init` 换成仓库里的 `guest/initramfs-init.sh`（VM0 启动时预留 64 个 2 MB 页），`/hyper-dm` 与 `vm2/Image`
   > 换新。**两行 sha256 都更新**。依据见 [spec](../superpowers/specs/2026-12-12-mem-region-runs.md) 第 2 片。

   > **2026-12-12 修订（pseudo-NMI 检查）**：外层根目录加 `tests/guest/pnmi_test/` 编出的 `pnmi_test.ko`（`$KM M=…` 对着
   > `linux-build-huge/out`），其余不变，**只更新第 2 行 sha256**。见 [spec](../superpowers/specs/2026-12-12-arm-gate-pseudo-nmi.md)。

   > **2026-12-13 修订（PMU 直通）**：配置再打开 `PERF_EVENTS`、`HW_PERF_EVENTS`、`ARM_PMU`、`ARM_PMUV3`
   > （`guest/arm64/linux-6.12-qemu_virt.config` 即全文），树换成 `../hv-artifacts/linux-build-perf/out`，做法同上；全部模块（32 个，
   > 两个 initramfs 共 44 份）按新树重编，`hsm.ko` 用仓库里的 `guest/hsm`。外层根目录和 `vm2/initrd.cpio.gz` 的根目录都加
   > `tests/guest/pmu_count/pmu_count.c` 编出的静态 `pmu_count`（编法见源文件开头）；`/hyper-dm`、`vm2/Image` 换新。initramfs 里有
   > 设备节点，非 root 解包重打会丢，所以这次不解包：逐项替换 newc 条目、在 trailer 前追加新文件，其余条目逐字节保留。
   > **两行 sha256 都更新**。见 [spec](../superpowers/specs/2026-12-13-arm-pmu-passthrough.md) 第 2 片。

   > **2026-12-13 修订（PMU 溢出中断）**：两处的 `pmu_count` 换成带 `sample` 模式的新版，`/hyper-dm` 换新（PMU 节点带
   > 中断），做法同上（替换 newc 条目，不解包）；Image 不变，**只更新第 2 行 sha256**。见同一 spec 第 3 片。

   > **2026-12-14 修订（vhost-net）**：配置加 `VHOST_MENU=y`、`VHOST_NET=m`，`olddefconfig` 带出 `VHOST=m`、`VHOST_IOTLB=m` 和
   > 内建的 `VHOST_TASK=y`，其余不变。vhost 依赖内核本体里的 `VHOST_TASK`，做不成树外模块，所以 Image 必须重编。树换成
   > `../hv-artifacts/linux-build-vhost/out`（复制 perf 树后只改配置）。32 个模块按新树重编后与旧的逐字节相同，initramfs
   > 里只换 `vm2/Image`，外层根目录追加 `vhost_iotlb.ko`、`vhost.ko`、`vhost_net.ko`，做法同上。**两行 sha256 都更新**。
   > Linux 门禁加载这三个模块，并确认 `/dev/vhost-net` 能打开。

   > **2026-12-14 修订（vsock）**：配置把 `VSOCKETS`、`VIRTIO_VSOCKETS`、`VHOST_VSOCK` 编成模块（关掉
   > `VSOCKETS_DIAG`、`VSOCKETS_LOOPBACK`）。这些全是模块，Image 逐字节不变（仍是 `a7bd1242`），已有模块也不变；树换成
   > `../hv-artifacts/linux-build-vsock/out`。
   >
   > - 外层根目录追加 `vsock.ko`、`vmw_vsock_virtio_transport_common.ko`、`vhost_vsock.ko`。
   > - `vm2/initrd.cpio.gz` 追加 `vsock.ko`、`vmw_vsock_virtio_transport_common.ko`、`vmw_vsock_virtio_transport.ko`。
   > - 两处都加 `tests/guest/vsock_echo/vsock_echo.c` 编出的静态 `vsock_echo`（编法见源文件开头）。
   >
   > 做法同上。**只更新第 2 行 sha256**。

   > **2026-12-14 修订（USB）**：配置打开 `USB_SUPPORT`、`HID_SUPPORT`，`USB`、`USB_XHCI_HCD`、`USB_XHCI_PCI`、`HID`、
   > `HID_GENERIC`、`USB_HID` 编成模块，其余 USB 主控、gadget、Type-C、USB 存储和串口驱动，以及厂商 HID 驱动全部关掉。
   > `USB_PCI=y` 和 `HID_SUPPORT=y` 往内核本体里加了代码，**Image 变成 `2f10d95c`**。已有模块都不依赖新开的选项，没有重编，
   > 逐字节不变。树换成 `../hv-artifacts/linux-build-usb/out`（复制 vsock 树后只改配置）。
   >
   > - `vm2/initrd.cpio.gz` 追加 `usb-common.ko`、`nls_base.ko`、`usbcore.ko`、`xhci-hcd.ko`、`xhci-pci.ko`、`hid.ko`、
   >   `usbhid.ko`、`hid-generic.ko`。
   > - 外层只换 `vm2/Image`。
   >
   > **两行 sha256 都更新**。备份 `*.pre-usb`（Image `a7bd1242`、initramfs `a4d399a4`）在本机、archive 和 D。

   > **2026-12-16 修订（x86 内核带网络）**：上面 x86 那段的内核树已经过时。x86 配置打开 `NET`、`INET`、`UNIX`、`TUN`、`VIRTIO_NET`
   > 等，关掉 `ETHERNET`；新树是 `../hv-artifacts/archive/x86net/x86-img`（`linux-src`、`linux-build`；`h292` 的树已移到
   > `archive/h292/x86-img`），以后 x86 的树外模块对着新树编。initramfs 以钉住的版本为底，用 `cpio_multi.py` 只换 `guest/bzImage`、
   > `lib/` 下 5 个树外模块，以及 `guest/initramfs.cpio.gz` 里同样 5 个模块加 `hsm.ko`；`build.sh` 自己打的包没有用（它会重新生成无关的用户态）。
   > 上面“VM2 那层 x86 initrd 不动（它不加载 HSM）”也不再成立：VM2 会加载那层的 `hsm.ko`，换 `hsm.ko` 时两层都换。
   > **两行 sha256 都更新**：bzImage `5418cbec`、initramfs `0952fae6`，备份 `*.pre-net` 在本机和 D。见 [报告](../reports/2026-12-16-x86-gate-kernel-net.md)。

3. guest DTB + hypervisor ELF：

   ```sh
   make guest     # build/guest/guest.dtb + guest-vm1.dtb（psci method=hvc）
   make all       # build/hypervisor.elf（HV_GUEST=linux）
   ```

## 怎么工作（gate 序列）

控制台协议：物理 RX 由 EL2 仲裁——初始焦点 VM0；Ctrl-T（`0x14`）切换 EL2 shell；
`vm_console <n>` 设焦点并退回 guest；TX 不仲裁，两个 VM 输出直达物理 UART。

```mermaid
sequenceDiagram
    participant D as gate driver
    participant H as EL2 shell
    participant G0 as VM0
    participant G1 as VM1
    D->>D: sleep 60 等双 VM 到 shell
    D->>G0: cat /proc/interrupts（timer 快照 T0）
    D->>H: Ctrl-T(0x14)
    D->>H: vm_console 1
    D->>G1: cat /proc/interrupts
    D->>H: Ctrl-T; vm_list（关机前：两 VM on）
    D->>H: vm_console 1
    D->>G1: poweroff -f
    G1->>H: PSCI SYSTEM_OFF（HVC）→ 全 vCPU 停
    D->>H: Ctrl-T; vm_list（VM1 halted）
    D->>H: vm_console 0
    D->>G0: cat /proc/interrupts（T1）+ echo VM0_ALIVE
```

## poweroff -f 陷阱（关键）

busybox 的 `poweroff` 不带 `-f` 时**不会调 `reboot(RB_POWER_OFF)`**，而是向 PID 1 发
`SIGUSR2`（`init/halt.c`：`kill(1, signals[which])`，poweroff 对应 `signals[1]=SIGUSR2`）。
本工程 PID 1 是 `exec /bin/sh` 出来的 busybox shell，不处理该信号 → `poweroff` 静默返回、
VM 不关机。必须 `poweroff -f` 才走 `reboot()` → `kernel_power_off()` → PSCI SYSTEM_OFF（HVC）。

## 验证证据

| 检查项 | 证据 |
|---|---|
| 双 VM 启动 | `busybox rootfs up — vm0/vm1 interactive shell` |
| 拓扑 | `vm_list`：`0  0-1 on` / `1  0-1 on` |
| timer | VM0 arch_timer `(125,109)→(142,117)`；VM1 `(124,125)` |
| SYSTEM_OFF | `poweroff -f` → `reboot: Power down` → `[hv] PSCI: VM1 SYSTEM_OFF - stopping all vCPUs` |
| VM1 停机 | 关机后 `vm_list`：`1  0-1 halted` |
| VM0 存活 | 关机后 `echo VM0_ALIVE` → `VM0_ALIVE` |
