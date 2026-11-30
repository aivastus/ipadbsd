#!/bin/sh
# Build the Apple A5 NetBSD ramdisk payload end to end.
#
#   kernel (APPLE_A5) -> static init pair and utilities -> FFS ramdisk -> payload
#
# The NetBSD parts run on a builder reachable over ssh; the payload is put
# together locally by tools/make-a5-payload.py.
#
# The image uses two init stages.  /sbin/init is a tiny assembly wrapper that
# opens /dev/console and execs /sbin/init.real; the C init forks a child, calls
# setsid()/TIOCSCTTY, reopens the console and runs /bin/sh -i with job control.
# The stock NetBSD init is not used: it idles before opening the console under
# this kernel.
#
# Environment overrides:
#   D13           ssh target of the NetBSD builder (default root@d13.local)
#   D13_SRC       NetBSD source tree on the builder (default /usr/src/netbsd)
#   D13_OBJ       object root on the builder (default /usr/obj)
#   D13_DESTDIR   static userland on the builder (default /usr/obj/destdir.evbarm)
#   TOOLDIR       cross toolchain on the builder (default: first tooldir.*)
#   OUT           output directory (default build/a5)
#   DTB           board DTB (default: artifacts/ipad2.dtb or ipad2.dtb)
#   SIZE          FFS image size (default 10m; must fit below 0x81000000)
#   JOBS          make -j value (default 12)
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
OUT=${OUT:-"$ROOT/build/a5"}
D13=${D13:-root@d13.local}
D13_SRC=${D13_SRC:-/usr/src/netbsd}
D13_OBJ=${D13_OBJ:-/usr/obj}
D13_DESTDIR=${D13_DESTDIR:-/usr/obj/destdir.evbarm}
TOOLDIR=${TOOLDIR:-}
DTB=${DTB:-}
DTS=${DTS:-}
SIZE=${SIZE:-10m}
JOBS=${JOBS:-12}
SKIP_KERNEL=0
RUN_TEST=0
VERBOSE=0
BUNDLE=0

usage() {
	cat <<EOF
usage: $0 [options]

  --dtb PATH       board DTB (K93AP ipad2.dtb works for the emulator)
  --dts PATH       compile a board DTS into OUT/ipad2-net.dtb
  --out DIR        output directory (default $OUT)
  --size SIZE      FFS image size (default $SIZE)
  --skip-kernel    reuse OUT/netbsd-APPLE_A5 (or fetch the built kernel)
  --verbose        add bootargs "-v" to the payload DTB
  --bundle         also emit a loader+payload+DTB bundle for iBEC
  --test           run the payload under qemu-system-arm afterwards
  -h, --help       this message
EOF
}

while [ $# -gt 0 ]; do
	case $1 in
	--dtb) DTB=$2; shift 2 ;;
	--dts) DTS=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--size) SIZE=$2; shift 2 ;;
	--skip-kernel) SKIP_KERNEL=1; shift ;;
	--verbose) VERBOSE=1; shift ;;
	--bundle) BUNDLE=1; shift ;;
	--test) RUN_TEST=1; shift ;;
	-h | --help) usage; exit 0 ;;
	*) echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
	esac
done

ssh_d13() {
	ssh -o BatchMode=yes "$D13" "$@"
}

mkdir -p "$OUT"
OUT=$(CDPATH= cd -- "$OUT" && pwd)

if [ -n "$DTS" ]; then
	command -v dtc >/dev/null 2>&1 || {
		echo "--dts needs dtc in PATH" >&2
		exit 1
	}
	dtc -I dts -O dtb -o "$OUT/ipad2-net.dtb" "$DTS"
	DTB=$OUT/ipad2-net.dtb
fi

if [ -z "$TOOLDIR" ]; then
	TOOLDIR=$(ssh_d13 "ls -d $D13_OBJ/tooldir.* 2>/dev/null | head -n 1")
fi
[ -n "$TOOLDIR" ] || {
	echo "no tooldir under $D13_OBJ on $D13; build tools first" >&2
	exit 1
}
CC=$TOOLDIR/bin/armv7--netbsdelf-eabihf-gcc
STRIP=$TOOLDIR/bin/armv7--netbsdelf-eabihf-strip

if [ "$SKIP_KERNEL" -eq 0 ]; then
	echo "== kernel APPLE_A5 =="
	# The port's platform glue seeds the entropy pool from /chosen, prefers the
	# A5 PMU RTC, and falls back to /chosen's timestamp for a synthetic TODR.
	# maxusers=64 keeps the first fork from exhausting the default table.
	scp -q "$ROOT/tools/apple_intc.c" \
		"$D13:$D13_SRC/sys/arch/arm/apple/apple_intc.c"
	scp -q "$ROOT/tools/apple_a5_platform.c" \
		"$D13:$D13_SRC/sys/arch/arm/apple/apple_a5_platform.c"
	scp -q "$ROOT/tools/apple_a5_wdog.c" \
		"$D13:$D13_SRC/sys/arch/arm/apple/apple_a5_wdog.c"
	scp -q "$ROOT/tools/apple_clcd.c" \
		"$D13:$D13_SRC/sys/arch/arm/apple/apple_clcd.c"
	scp -q "$ROOT/tools/apple_a5_sdhc.c" \
		"$ROOT/tools/apple_a5_clk.c" \
		"$ROOT/tools/apple_a5_udc.c" \
		"$ROOT/tools/apple_a5_pmu.h" \
		"$D13:$D13_SRC/sys/arch/arm/apple/"
	scp -q "$ROOT/tools/patch-apple-a5-net.py" "$D13:/tmp/"
	ssh_d13 "cd $D13_SRC/sys/arch/evbarm/conf &&
		if grep -q '^maxusers' APPLE_A5; then
			sed -i 's/^maxusers.*/maxusers 64/' APPLE_A5
		else
			echo 'maxusers 64' >> APPLE_A5
		fi
		if ! grep -q 'apple_a5_wdog.c' files.apple_a5_boot; then
			printf '%s\n' '' '# Apple A5 watchdog' \
			    'device applea5wdog: sysmon_wdog' \
			    'attach applea5wdog at fdt with apple_a5_wdog' \
			    'file arch/arm/apple/apple_a5_wdog.c apple_a5_wdog' \
			    >> files.apple_a5_boot
		fi
		if ! grep -q '^applea5wdog' APPLE_A5; then
			printf '%s\n' 'applea5wdog* at fdt?' >> APPLE_A5
		fi
		python3 /tmp/patch-apple-a5-net.py --src $D13_SRC
		if ! grep -q 'apple_a5_sdhc.c' files.apple_a5_boot; then
			printf '%s\n' '' '# Apple A5 SDIO' \
			    'attach sdhc at fdt with apple_a5_sdhc' \
			    'file arch/arm/apple/apple_a5_sdhc.c apple_a5_sdhc' \
			    >> files.apple_a5_boot
		fi
		if ! grep -q 'apple_a5_clk.c' files.apple_a5_boot; then
			printf '%s\n' '' '# Apple A5 PMGR clock gate' \
			    'device applea5clk: clk' \
			    'attach applea5clk at fdt with apple_a5_clk' \
			    'file arch/arm/apple/apple_a5_clk.c applea5clk' \
			    >> files.apple_a5_boot
		fi
		if ! grep -q '^applea5clk\*' APPLE_A5; then
			printf '%s\n' 'applea5clk* at fdt? pass 2' >> APPLE_A5
		fi
		# Ensure interrupt and clock controllers attach before consumers.
		sed -i -e 's|^appleintc\*[[:space:]][[:space:]]*at[[:space:]][[:space:]]*fdt?$|appleintc* at fdt? pass 1|' \
			-e 's|^fclock\*[[:space:]][[:space:]]*at[[:space:]][[:space:]]*fdt?$|fclock* at fdt? pass 1|' \
			-e 's|^applea5clk\*[[:space:]][[:space:]]*at[[:space:]][[:space:]]*fdt?$|applea5clk* at fdt? pass 2|' \
			APPLE_A5
		if ! grep -q 'apple_clcd.c' files.apple_a5_boot; then
			printf '%s\n' '' '# Apple A5 CLCD: scan out the boot framebuffer' \
			    'device appleclcd' \
			    'attach appleclcd at fdt with apple_clcd' \
			    'file arch/arm/apple/apple_clcd.c apple_clcd' \
			    >> files.apple_a5_boot
		fi
		if ! grep -q '^appleclcd\*' APPLE_A5; then
			printf '%s\n' 'appleclcd* at fdt?' >> APPLE_A5
		fi
		if ! grep -q 'apple_a5_udc.c' files.apple_a5_boot; then
			printf '%s\n' '' '# Apple A5 DWC2 device-mode CDC-ECM' \
			    'device applea5udc: ether, ifnet' \
			    'attach applea5udc at fdt with apple_a5_udc' \
			    'file arch/arm/apple/apple_a5_udc.c applea5udc' \
			    >> files.apple_a5_boot
		fi
		if ! grep -q '^sdhc\* at fdt?' APPLE_A5; then
			printf '%s\n' 'sdhc* at fdt?' 'sdmmc* at sdmmcbus?' \
			    'bwfm* at sdmmc?' >> APPLE_A5
		fi
		if ! grep -q '^applea5udc\*' APPLE_A5; then
			printf '%s\n' 'applea5udc* at fdt?' >> APPLE_A5
		fi
		if ! grep -q '^options[[:space:]]*INET' APPLE_A5; then
			printf '%s\n' 'options INET' >> APPLE_A5
		fi
		if ! grep -q '^pseudo-device[[:space:]]*bpfilter' APPLE_A5; then
			printf '%s\n' 'pseudo-device bpfilter' >> APPLE_A5
		fi
		# dev/sdmmc/files.sdmmc already comes in through files.evbarm, so an
		# include here makes config(8) report every sdmmc symbol twice.
		sed -i -e '/^include "dev\/sdmmc\/files\.sdmmc"$/d' \
			-e '/^include dev\/sdmmc\/files\.sdmmc$/d' files.apple_a5_boot
		# The config name and the driver's cfattach must agree, or ioconf
		# references applea5udc_ca while the driver exports apple_a5_udc_ca.
		sed -i 's|^attach applea5udc at fdt$|attach applea5udc at fdt with apple_a5_udc|' \
			files.apple_a5_boot
		if ! grep -q '^pseudo-device[[:space:]]*loop' APPLE_A5; then
			printf '%s\n' 'pseudo-device loop' >> APPLE_A5
		fi
		# The loader leaves the panel scanning out of the DTB's
		# simple-framebuffer node, so genfb can put a console there.
		# MULTICONS keeps the serial console: wsdisplay forwards
		# every byte to the console it replaced.
		if ! grep -q '^genfb\*' APPLE_A5; then
			printf '%s\n' '' '# Framebuffer console (loader leaves the panel on)' \
			    'genfb* at fdt?' \
			    'wsdisplay* at wsemuldisplaydev?' \
			    'options WSEMUL_VT100' \
			    'options WSDISPLAY_DEFAULTSCREENS=1' \
			    'options WSDISPLAY_MULTICONS' \
			    'pseudo-device wsfont' \
			    >> APPLE_A5
		fi
		# config(8) writes into ../compile/APPLE_A5 but will not create it.
		mkdir -p ../compile/APPLE_A5 &&
		$TOOLDIR/bin/nbconfig APPLE_A5 &&
		cd ../compile/APPLE_A5 &&
		# The nbmake-evbarm wrapper sets MAKEOBJDIR in MAKEFLAGS, which moves
		# .OBJDIR to /usr/obj; a kernel build must stay in the config dir or
		# the Makefile's relative -I flags point at the wrong tree.
		$TOOLDIR/bin/nbmake-evbarm MAKEOBJDIR=. depend >/dev/null 2>&1 || true
		$TOOLDIR/bin/nbmake-evbarm MAKEOBJDIR=. -j$JOBS"
	for cand in "$D13_OBJ/sys/arch/evbarm/compile/APPLE_A5/netbsd" \
		"$D13_SRC/sys/arch/evbarm/compile/APPLE_A5/netbsd"; do
		if scp -q "$D13:$cand" "$OUT/netbsd-APPLE_A5" 2>/dev/null; then
			break
		fi
	done
else
	echo "== kernel (skipped) =="
	if [ ! -f "$OUT/netbsd-APPLE_A5" ]; then
		for cand in "$D13_OBJ/sys/arch/evbarm/compile/APPLE_A5/netbsd" \
			"$D13_SRC/sys/arch/evbarm/compile/APPLE_A5/netbsd"; do
			if scp -q "$D13:$cand" "$OUT/netbsd-APPLE_A5" 2>/dev/null; then
				break
			fi
		done
	fi
fi

echo "== static userland =="
for d in bin/sh bin/ls bin/cat bin/echo bin/ps bin/df bin/mkdir bin/rm; do
	prog=${d##*/}
	ssh_d13 "cd $D13_SRC/$d && $TOOLDIR/bin/nbmake-evbarm cleandir >/dev/null 2>&1 || true
		cd $D13_SRC/$d && $TOOLDIR/bin/nbmake-evbarm MKPIE=no LDSTATIC=-static all"
	if ssh_d13 "$TOOLDIR/bin/armv7--netbsdelf-eabihf-readelf -d $D13_OBJ/$d/$prog | grep -q NEEDED"; then
		echo "$d is still dynamically linked" >&2
		exit 1
	fi
	echo "  $d"
done

echo "== init =="
scp -q "$ROOT/tools/a5-ramdisk-init.S" "$ROOT/tools/a5-init.ld" \
	"$ROOT/tools/a5-ramdisk-init-real.c" "$D13:/tmp/"
ssh_d13 "$CC -mfloat-abi=soft -nostdlib -static \
	-Wl,-T,/tmp/a5-init.ld -Wl,-z,max-page-size=0x1000 \
	-Wl,-z,common-page-size=0x1000 /tmp/a5-ramdisk-init.S -o /tmp/a5-init"
ssh_d13 "$CC -static -O2 -fno-pie -no-pie --sysroot=$D13_DESTDIR \
	/tmp/a5-ramdisk-init-real.c -o /tmp/a5-init-real"
scp -q "$ROOT/tools/a5-console-type.c" "$D13:/tmp/"
ssh_d13 "$CC -static --sysroot=$D13_DESTDIR \
	/tmp/a5-console-type.c -o /tmp/a5-console-type"

echo "== ramdisk utilities =="
scp -q "$ROOT/tools/a5-ramdisk-tools.mk" "$ROOT/tools/a5-ramdisk-tools.list" \
	"$D13:/tmp/"
ssh_d13 "set -eu
	mkdir -p $D13_SRC/ramdisk-tools
	cp /tmp/a5-ramdisk-tools.mk $D13_SRC/ramdisk-tools/Makefile
	cp /tmp/a5-ramdisk-tools.list $D13_SRC/ramdisk-tools/list
	cd $D13_SRC/ramdisk-tools
	$TOOLDIR/bin/nbmake-evbarm ramdisk-tools >/dev/null 2>&1 || true
	if [ ! -f ramdisk-tools.o ] || [ ! -f dmesg.cro ]; then
		echo 'crunch did not generate the .cro objects' >&2
		exit 1
	fi
	if [ ! -x ramdisk-tools ] ||
		$TOOLDIR/bin/armv7--netbsdelf-eabihf-readelf -d ramdisk-tools | grep -q NEEDED; then
		$CC -static --sysroot=$D13_DESTDIR -o ramdisk-tools ramdisk-tools.o \
			dmesg.cro uname.cro date.cro pwd.cro sleep.cro sync.cro \
			mount.cro umount.cro fsck_ffs.cro reboot.cro wdogctl.cro \
			-lkvm -lm -lutil -lprop
	fi
	$STRIP ramdisk-tools
	cp ramdisk-tools /tmp/ramdisk-tools"
scp -q "$D13:$D13_SRC/ramdisk-tools/ramdisk-tools" "$OUT/ramdisk-tools"

echo "== FFS ramdisk =="
ssh_d13 "R=/tmp/a5root O=$D13_OBJ SIZE=$SIZE T=$TOOLDIR RUN_TEST=$RUN_TEST sh -s" <<'REMOTE'
set -eu
rm -rf "$R"
mkdir -p "$R/sbin" "$R/bin" "$R/etc" "$R/dev"
STRIP="$T/bin/armv7--netbsdelf-eabihf-strip"
cp /tmp/a5-init "$R/sbin/init"
cp /tmp/a5-init-real "$R/sbin/init.real"
"$STRIP" "$R/sbin/init" "$R/sbin/init.real"
# Static programs carry their symbol tables otherwise; the image has no room
# for them and nothing in it is debugged.
for b in sh ls cat echo ps df mkdir rm; do
	cp "$O/bin/$b/$b" "$R/bin/$b"
	"$STRIP" "$R/bin/$b"
done
cp /tmp/ramdisk-tools "$R/bin/ramdisk-tools"
for p in dmesg uname date pwd sleep sync mount umount fsck_ffs reboot wdogctl; do
	ln -s /bin/ramdisk-tools "$R/bin/$p"
done
# The watchdog is minor 1 of sysmon.  wdogctl opens /dev/watchdog (paths.h);
# /dev/sysmon is the same node under its canonical name.  evbarm's devsw.c
# puts sysmon at major 101 (majors.std's 250 is not used by this port).
mknod "$R/dev/watchdog" c 101 1
mknod "$R/dev/sysmon" c 101 1
chmod 600 "$R/dev/watchdog" "$R/dev/sysmon"
if [ "${RUN_TEST:-0}" -eq 1 ]; then
	cp /tmp/a5-console-type "$R/bin/a5-console-type"
	"$STRIP" "$R/bin/a5-console-type"
	chmod 755 "$R/bin/a5-console-type"
	# The gate has no way to send keystrokes (no A5 UART model in QEMU),
	# so the test image types the command into the console itself and the
	# harness looks for the shell's answer.
	cat > "$R/etc/wdogtest" <<'EOS'
#!/bin/sh
/bin/a5-console-type 'wdogctl -d; echo WDOG_DISARM:$?'
EOS
	chmod 755 "$R/etc/wdogtest"
fi
mknod "$R/dev/console" c 2 0
mknod "$R/dev/null" c 0 2
mknod "$R/dev/zero" c 0 3
# ctty (major 2 minor 0) backs both names on this kernel; /dev/tty must be
# the ctty alias for the shell's controlling-tty check to succeed.
mknod "$R/dev/tty" c 2 0
chmod 600 "$R/dev/console"
"$T/bin/nbmakefs" -t ffs -s "$SIZE" -f 512 \
	-o bsize=4096,fsize=512,version=1 /tmp/ramdisk-a5.img "$R"
REMOTE
scp -q "$D13:/tmp/ramdisk-a5.img" "$OUT/ramdisk-a5.img"

if [ -z "$DTB" ]; then
	for cand in "$ROOT/artifacts/ipad2.dtb" "$ROOT/ipad2.dtb" "$OUT/ipad2.dtb"; do
		if [ -f "$cand" ]; then
			DTB=$cand
			break
		fi
	done
fi
[ -n "$DTB" ] || {
	echo "--dtb is required; the board DTB is not in the repository" >&2
	exit 1
}

echo "== trampoline =="
clang --target=armv7-none-eabi -march=armv7-a -mfloat-abi=soft \
	-c "$ROOT/tools/a5-trampoline.S" -o "$OUT/a5-trampoline.o"
python3 "$ROOT/tools/elf-section.py" .text.start \
	"$OUT/a5-trampoline.o" "$OUT/a5-trampoline.bin"

echo "== payload =="
PAYLOAD_BOOTARGS=
if [ "$VERBOSE" -eq 1 ]; then
	PAYLOAD_BOOTARGS=-v
fi
python3 "$ROOT/tools/make-a5-payload.py" \
	--kernel "$OUT/netbsd-APPLE_A5" --dtb "$DTB" \
	--trampoline "$OUT/a5-trampoline.bin" --initrd "$OUT/ramdisk-a5.img" \
	--bootargs="$PAYLOAD_BOOTARGS" \
	--dtb-out "$OUT/ipad2-initrd.dtb" \
	--out "$OUT/netbsd-a5-trampoline-ramdisk.bin"

if [ "$BUNDLE" -eq 1 ]; then
	echo "== bundle =="
	# The initrd range lives in /chosen, so the bundle needs the patched DTB
	# (ipad2-initrd.dtb), not the plain board tree.
	python3 "$ROOT/tools/build-a5-bundle.py" \
		--payload "$OUT/netbsd-a5-trampoline-ramdisk.bin" \
		--dtb "$OUT/ipad2-initrd.dtb" \
		--out "$OUT/netbsd-a5-bundle.bin"
fi

if [ "$RUN_TEST" -eq 1 ]; then
	echo "== qemu test =="
	python3 "$ROOT/tools/test-a5-qemu.py" \
		--payload "$OUT/netbsd-a5-trampoline-ramdisk.bin" \
		--dtb "$OUT/ipad2-initrd.dtb" --console --wdog-check \
		--run 60 --timeout 90
fi
