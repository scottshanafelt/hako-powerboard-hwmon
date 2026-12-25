#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Install the driver through DKMS for every kernel that has headers, and remove
# other versions of it. Run by "make dkms-install".
#
# DKMS builds as root on every kernel upgrade, so it gets its own copy of the
# source: up to 0.3.x it used a link to this checkout, which let anything able
# to write here into the kernel, and a "git pull" change what was built.
set -eu

cd "$(dirname "$0")"
name=hako-powerboard
ver=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"$/\1/p' dkms.conf)
[ -n "$ver" ] || { echo "no PACKAGE_VERSION in dkms.conf" >&2; exit 1; }
src=/usr/src/$name-$ver
running=$(uname -r)

# "name/ver: added" or "name/ver, kernel, arch: installed"
versions() { dkms status "$name" | sed -n "s|^$name/\([^,:]*\)[,:].*|\1|p" | sort -u; }

kernels=
for dir in /lib/modules/*/build; do
    [ -e "$dir/Makefile" ] || continue
    kernel=${dir%/build}
    kernels="$kernels ${kernel##*/}"
done
case " $kernels " in
*" $running "*) ;;
*) echo "no headers for the running kernel, $running" >&2; exit 1 ;;
esac

if versions | grep -qxF "$ver"; then
    dkms remove "$name/$ver" --all
fi
if [ -L "$src" ]; then
    rm "$src"
else
    rm -rf "$src"
fi
install -d "$src/src"
install -m 0644 dkms.conf "$src"
install -m 0644 src/Makefile src/*.c src/*.h "$src/src"
dkms add "$name/$ver"

# Build before touching other versions, so a failure leaves those installed.
built=
for kernel in $kernels; do
    if dkms build "$name/$ver" -k "$kernel"; then
        built="$built $kernel"
    elif [ "$kernel" = "$running" ]; then
        exit 1
    else
        echo "WARNING: not built for $kernel" >&2
    fi
done

for old in $(versions | grep -vxF "$ver"); do
    dkms remove "$name/$old" --all
    if [ -L "/usr/src/$name-$old" ]; then
        rm "/usr/src/$name-$old"
    else
        rm -rf "/usr/src/$name-$old"
    fi
done

for kernel in $built; do
    dkms install "$name/$ver" -k "$kernel" --force
done

echo
echo "Installed $ver. To switch to it without a reboot, stop your fan controller and run:"
echo "  modprobe -r hako_powerboard && modprobe hako_powerboard"
