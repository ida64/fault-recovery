#!/bin/bash
# Runs in the container: /src = this project, /work = build cache, /out = results.
# For each kernel, produces /out/<name>/Image and /out/<name>/initrd.cpio.
set -euo pipefail

mkdir -p /work/guest
cp /src/abi.h /work/
rm -f /work/guest/*.c /work/guest/*.h /work/guest/*.S
cp /src/guest/* /work/guest/
for init in runner trial; do
	gcc -O2 -Wall -Wextra -static -o /work/$init /work/guest/$init.c /work/guest/common.c
done

build() {
	local name=$1 obj=/work/$1
	shift
	mkdir -p "$obj" "/out/$name"
	(cd /src/kernel && cat "$@") > "/work/$name.config"
	make -s -C /linux O="$obj" KCONFIG_ALLCONFIG="/work/$name.config" allnoconfig
	# Kconfig silently drops options whose dependencies are not met.
	if grep -vxFf "$obj/.config" "/work/$name.config"; then
		echo "build.sh: $name: the options above did not stick" >&2
		exit 1
	fi
	make -s -C /linux O="$obj" -j"$(nproc)" Image modules
	make -s -C "$obj" M=/work/guest clean
	make -s -C "$obj" M=/work/guest modules
	cat > "/work/$name.cpio.txt" <<-EOF
		dir /dev 0755 0 0
		nod /dev/console 0600 0 0 c 5 1
		file /init /work/runner 0755 0 0
		file /trial /work/trial 0755 0 0
		file /rbtoy.ko /work/guest/rbtoy.ko 0644 0 0
	EOF
	"$obj/usr/gen_init_cpio" "/work/$name.cpio.txt" > "/out/$name/initrd.cpio"
	cp "$obj/arch/arm64/boot/Image" "/out/$name/Image"
}

build release release.config
build debug release.config debug.config
