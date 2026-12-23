#!/bin/sh
# SPDX-License-Identifier: BSD-3-Clause
# build the x86 guest images outside the repo (build products, pinned
# by sha256 in tests/integration/x86-linux-gate.sha256 for make test-x86-linux; only the
# DM goes through the repo's build/dm/):
#   $OUT/bzImage           x86_64 kernel (x86_64_defconfig + x86-linux.config)
#   $OUT/initramfs.cpio.gz static x86_64 busybox, /init starts a shell,
#                          /lib/hcver.ko (the hypercall privilege probe),
#                          /lib/hsm.ko (guest/hsm) and /hsm_test
#                          (tests/guest/hsm_test), /bin/hyper-dm (make dm-x86),
#                          /bin/hyper-trace (make hyper-trace-x86), /resource_peek
#                          (tests/guest/resource_peek, VM2's way into a BAR), the input,
#                          I2C and GPIO gate's /vinput, /vgpio, /lib/i2c_regchip.ko
#                          and /lib/gpio-mockup.ko, the vsock gate's
#                          /vsock_echo, the passthrough gate's
#                          /lib/edu_dma.ko and /lib/e1000e_msix.ko, the ivshmem
#                          doorbell's /lib/ivshmem_msix.ko, the SR-IOV
#                          round's /lib/igb.ko, /lib/i2c-algo-bit.ko and
#                          /lib/igbvf.ko, and /guest/: the same
#                          bzImage and the initramfs without /guest, for the
#                          VM2 the DM boots
# The arm64 kernel tree is configured in place, so it builds from a clean
# copy under $OUT (Kbuild refuses O= on a configured tree); busybox builds
# from its committed tree. objtool needs libelf headers on the build host;
# without root, unpack libelf-dev somewhere and pass HOSTCFLAGS="-I<dir>/usr/include"
# HOSTLDFLAGS="-L<dir>/usr/lib/x86_64-linux-gnu" through the environment.
# The kernel and busybox embed build time, user and host, so a rebuild
# changes both hashes: re-pin tests/integration/x86-linux-gate.sha256 after one. The
# image carries the DM: a change under devicemodel/ or to x86_boot.c reaches
# make test-x86-linux only through a rebuild and a re-pin.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
LINUX_SRC=${LINUX_SRC:-$HOME/Music/virtual/linux-6.12.103}
BUSYBOX_SRC=${BUSYBOX_SRC:-$HOME/Music/virtual/busybox}
OUT=${OUT:-$HOME/Music/virtual/hv-artifacts/x86-linux-gate}
J=${J:-$(nproc)}
mkdir -p "$OUT"

if [ ! -d "$OUT/linux-src" ]; then
    rsync -a --exclude '.git' "$LINUX_SRC/" "$OUT/linux-src/"
    make -C "$OUT/linux-src" mrproper
fi
k="$OUT/linux-build"
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 x86_64_defconfig
"$OUT/linux-src/scripts/kconfig/merge_config.sh" -m -O "$k" "$k/.config" "$here/x86-linux.config"
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 olddefconfig
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 -j"$J" bzImage modules
cp "$k/arch/x86/boot/bzImage" "$OUT/bzImage"
# Out-of-tree module from a copy: Kbuild writes its objects next to the source.
rm -rf "$OUT/hcver" && cp -r "$here/hcver" "$OUT/hcver"
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 M="$OUT/hcver" modules
h="$here/../../../guest/hsm"
rm -rf "$OUT/hsm" && mkdir "$OUT/hsm" && cp "$h/hsm_main.c" "$h/hsm_trace.c" "$h/hsm_eventfd.c" "$h/hsm_ioeventfd.h" "$h/hsm_hc.h" "$h/hsm_uapi.h" "$h/Makefile" "$OUT/hsm/"
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 M="$OUT/hsm" modules
g="$here/../../guest"
rm -rf "$OUT/regchip" && cp -r "$g/i2c_regchip" "$OUT/regchip"
make -C "$OUT/linux-src" O="$k" ARCH=x86_64 M="$OUT/regchip" modules
for m in edu_dma e1000e_msix ivshmem_msix; do
    rm -rf "$OUT/$m" && cp -r "$g/$m" "$OUT/$m"
    make -C "$OUT/linux-src" O="$k" ARCH=x86_64 M="$OUT/$m" modules
done

b="$OUT/busybox-src"                # the committed tree: the checkout may be configured or CRLF
if [ ! -d "$b" ]; then
    mkdir -p "$b"
    git -C "$BUSYBOX_SRC" archive HEAD | tar -x -C "$b"
fi
make -C "$b" defconfig
sed -i -e 's/^# CONFIG_STATIC is not set/CONFIG_STATIC=y/' -e 's/^CONFIG_TC=y/# CONFIG_TC is not set/' "$b/.config"
make -C "$b" oldconfig </dev/null >/dev/null
make -C "$b" -j"$J" busybox
r="$OUT/rootfs"
rm -rf "$r"
mkdir -p "$r/bin" "$r/dev" "$r/proc" "$r/sys" "$r/lib" "$r/tmp"
cp "$b/busybox" "$r/bin/busybox"
cp "$OUT/hcver/hcver.ko" "$r/lib/hcver.ko"
cp "$OUT/hsm/hsm.ko" "$r/lib/hsm.ko"
cp "$OUT/regchip/i2c_regchip.ko" "$OUT/edu_dma/edu_dma.ko" "$OUT/e1000e_msix/e1000e_msix.ko" \
   "$OUT/ivshmem_msix/ivshmem_msix.ko" "$k/drivers/gpio/gpio-mockup.ko" "$r/lib/"
# the SR-IOV round's drivers: igb (and i2c-algo-bit) for VM1, igbvf for VM2
cp "$k/drivers/i2c/algos/i2c-algo-bit.ko" "$k/drivers/net/ethernet/intel/igb/igb.ko" \
   "$k/drivers/net/ethernet/intel/igbvf/igbvf.ko" "$r/lib/"
${CC:-cc} -static -O2 -s -I"$h" -o "$r/hsm_test" "$g/hsm_test/hsm_test.c"
${CC:-cc} -static -O2 -s -o "$r/resource_peek" "$g/resource_peek/resource_peek.c"
for t in vinput vgpio vsock_echo; do ${CC:-cc} -static -O2 -s -Wall -Wextra -Werror -o "$r/$t" "$g/$t/$t.c"; done
make -C "$here/../../.." dm-x86 DM_X86_CC="${CC:-cc}"
cp "$here/../../../build/dm/hyper-dm-x86" "$r/bin/hyper-dm"
make -C "$here/../../.." hyper-trace-x86 TRACE_X86_CC="${CC:-cc}"
cp "$here/../../../build/trace/hyper-trace-x86" "$r/bin/hyper-trace"
for a in sh ls cat echo mount uname nproc; do ln -s busybox "$r/bin/$a"; done
cat > "$r/init" <<'INIT'
#!/bin/sh
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
echo "x86 guest up: $(nproc) cpu"
exec /bin/sh
INIT
chmod +x "$r/init"
# Reproducible: fixed times, sorted names, no gzip timestamp.
pack() {
    find "$r" -exec touch -h -d @0 {} +
    (cd "$r" && find . | LC_ALL=C sort | cpio -o -H newc --quiet --reproducible | gzip -9n) > "$1"
}
pack "$OUT/initramfs-vm2.cpio.gz"
mkdir "$r/guest"
cp "$OUT/bzImage" "$r/guest/bzImage"
cp "$OUT/initramfs-vm2.cpio.gz" "$r/guest/initramfs.cpio.gz"
pack "$OUT/initramfs.cpio.gz"
sha256sum "$OUT/bzImage" "$OUT/initramfs.cpio.gz"
