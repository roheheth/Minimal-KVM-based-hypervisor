#!/bin/bash
set -e

DIR="$(cd "$(dirname "$0")" && pwd)"
cd "$DIR"

echo "[+] Setting up initramfs root directory..."
rm -rf initramfs_root initramfs.cpio.gz
mkdir -p initramfs_root/bin initramfs_root/sbin initramfs_root/usr/bin initramfs_root/usr/sbin
mkdir -p initramfs_root/proc initramfs_root/sys initramfs_root/dev initramfs_root/etc initramfs_root/root

# Create essential static device nodes
mknod -m 600 initramfs_root/dev/console c 5 1 2>/dev/null || true
mknod -m 666 initramfs_root/dev/null c 1 3 2>/dev/null || true
mknod -m 666 initramfs_root/dev/ttyS0 c 4 64 2>/dev/null || true
mknod -m 666 initramfs_root/dev/tty c 5 0 2>/dev/null || true
mknod -m 666 initramfs_root/dev/kmsg c 1 11 2>/dev/null || true

# Copy static busybox binary
cp /usr/bin/busybox initramfs_root/bin/busybox
chmod +x initramfs_root/bin/busybox

cd initramfs_root

# Install all symlinks
for app in $(./bin/busybox --list); do
    if [ "$app" != "busybox" ]; then
        ln -sf busybox "bin/$app" 2>/dev/null || true
    fi
done

cat << 'EOF' > init
#!/bin/busybox sh

/bin/busybox mount -t proc proc /proc 2>/dev/null || true
/bin/busybox mount -t sysfs sysfs /sys 2>/dev/null || true
/bin/busybox mount -t devtmpfs devtmpfs /dev 2>/dev/null || true

# Write to kmsg (guaranteed console output via kernel printk)
/bin/busybox echo "" > /dev/kmsg
/bin/busybox echo "================================================================" > /dev/kmsg
/bin/busybox echo "  [SUCCESS] Custom KVM Hypervisor - Linux Kernel Boot Complete!" > /dev/kmsg
/bin/busybox echo "  Running BusyBox userspace inside custom KVM MicroVM" > /dev/kmsg
/bin/busybox echo "================================================================" > /dev/kmsg
/bin/busybox echo "[*] OS: $(/bin/busybox uname -s) $(/bin/busybox uname -r) $(/bin/busybox uname -m)" > /dev/kmsg
/bin/busybox echo "[*] Memory Status:" > /dev/kmsg
/bin/busybox free -m > /dev/kmsg
/bin/busybox echo "[*] Network Interfaces in VM:" > /dev/kmsg
/bin/busybox ip link show > /dev/kmsg 2>&1 || true
/bin/busybox echo "================================================================" > /dev/kmsg
/bin/busybox echo "  Userspace Process PID 1 execution verified!" > /dev/kmsg
/bin/busybox echo "================================================================" > /dev/kmsg

while true; do
    /bin/busybox sleep 10
done
EOF

chmod +x init

echo "[+] Creating initramfs.cpio.gz..."
find . -print0 | cpio --null -ov --format=newc | gzip -9 > ../initramfs.cpio.gz

cd "$DIR"
ls -lh initramfs.cpio.gz
echo "[+] Done!"
