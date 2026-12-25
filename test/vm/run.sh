#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Test the driver in a VM against a simulated board. Needs only Docker, so it
# runs on macOS and in CI and cannot touch a real board. The two halves of
# test/vm/init run in separate VMs at the same time.
set -eu

here=$(cd "$(dirname "$0")" && pwd)
if [ "${1:-}" != inside ]; then
    docker build -q -t hako-vm-test "$here" > /dev/null
    exec docker run --rm -v "$here/../..:/repo:ro" hako-vm-test /repo/test/vm/run.sh inside
fi

ver=$(ls /lib/modules)
work=$(mktemp -d); root=$work/root
mkdir -p "$root/bin" "$root/lib" "$root/proc" "$root/sys" "$root/dev"
cp -r /repo/src "$work/src"
make -s -C "/lib/modules/$ver/build" M="$work/src" modules
cp "$work/src/hako_powerboard.ko" "$root/lib"

# The virtual controller refuses system sleep while a device is attached. To
# test the same driver code, a second build lets just the board go to sleep.
cp -r /repo/src "$work/sleep"
sed -i 's/^\t\.soft_unbind.*/&\n\t.supports_autosuspend = 1,/' "$work/sleep/hako_main.c"
grep -q supports_autosuspend "$work/sleep/hako_main.c"
make -s -C "/lib/modules/$ver/build" M="$work/sleep" modules
cp "$work/sleep/hako_powerboard.ko" "$root/lib/hako_sleep.ko"
gcc -static -O1 -Wall -Wextra -o "$root/bin/fakeboard" "$here/fakeboard.c"
cp /bin/busybox "$root/bin"
cp "$here/init" "$root/init"
cp "$here/../../udev/hako-powerboard-bind" "$root/bin" 2>/dev/null || true
chmod +x "$root/init"

for m in usb-common usbcore usbip-core vhci-hcd cdc-acm; do
    f=$(find "/lib/modules/$ver" -name "$m.ko*")
    [ -n "$f" ] || continue             # built into this kernel
    case $f in *.xz) xz -dc "$f" ;; *) cat "$f" ;; esac > "$root/lib/$m.ko"
    echo "$m.ko"
done > "$root/modules"
# for the hand-over script's modprobe
mkdir -p "$root/lib/modules/$ver"
cp "$work/src/hako_powerboard.ko" "$root/lib/modules/$ver"
echo "hako_powerboard.ko:" > "$root/lib/modules/$ver/modules.dep"
(cd "$root" && find . | cpio -o -H newc 2> /dev/null) | gzip -1 > "$work/initrd"

case $(uname -m) in
aarch64) qemu="qemu-system-aarch64 -M virt -cpu cortex-a72"; tty=ttyAMA0 ;;
*)       qemu="qemu-system-x86_64"; tty=ttyS0 ;;
esac
for part in 1 2; do
    timeout 300 $qemu -m 512 -smp 2 -nographic -no-reboot -nic none \
        -kernel "/boot/vmlinuz-$ver" -initrd "$work/initrd" \
        -append "console=$tty panic=-1 rdinit=/init part=$part quiet no_console_suspend" \
        < /dev/null 2>&1 | tr -d '\r' > "$work/log$part" &
done
wait
cat "$work/log1" "$work/log2"
[ "$(cat "$work/log1" "$work/log2" | grep -c '^RESULT 0 failed')" = 2 ]
