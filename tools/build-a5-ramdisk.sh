#!/bin/sh
# Build the Apple A5 NetBSD ramdisk payload end to end.
#
#   kernel (APPLE_A5) -> static init and utilities -> FFS ramdisk -> payload
#
# The NetBSD parts run on a builder reachable over ssh; the payload is put
# together locally by tools/make-a5-payload.py.  The ramdisk init is
# tools/a5-ramdisk-init.S, which opens /dev/console on fds 0-2 and execs an
# interactive /bin/sh.
#
# Environment overrides:
#   D13           ssh target of the NetBSD builder (default root@d13.local)
#   D13_SRC       NetBSD source tree on the builder (default /usr/src/netbsd)
#   D13_OBJ       object root on the builder (default /usr/obj)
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
TOOLDIR=${TOOLDIR:-}
DTB=${DTB:-}
SIZE=${SIZE:-10m}
JOBS=${JOBS:-12}
SKIP_KERNEL=0
RUN_TEST=0

usage() {
	cat <<EOF
usage: $0 [options]

  --dtb PATH       board DTB (K93AP ipad2.dtb works for the emulator)
  --out DIR        output directory (default $OUT)
  --size SIZE      FFS image size (default $SIZE)
  --skip-kernel    reuse OUT/netbsd-APPLE_A5 (or fetch the built kernel)
  --test           run the payload under qemu-system-arm afterwards
  -h, --help       this message
EOF
}

while [ $# -gt 0 ]; do
	case $1 in
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--size) SIZE=$2; shift 2 ;;
	--skip-kernel) SKIP_KERNEL=1; shift ;;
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

if [ -z "$TOOLDIR" ]; then
	TOOLDIR=$(ssh_d13 "ls -d $D13_OBJ/tooldir.* 2>/dev/null | head -n 1")
fi
[ -n "$TOOLDIR" ] || {
	echo "no tooldir under $D13_OBJ on $D13; build tools first" >&2
	exit 1
}

if [ "$SKIP_KERNEL" -eq 0 ]; then
	echo "== kernel APPLE_A5 =="
	ssh_d13 "cd $D13_SRC/sys/arch/evbarm/conf && $TOOLDIR/bin/nbmake-evbarm -j$JOBS APPLE_A5"
	scp -q "$D13:$D13_OBJ/sys/arch/evbarm/compile/APPLE_A5/netbsd" \
		"$OUT/netbsd-APPLE_A5"
else
	echo "== kernel (skipped) =="
	if [ ! -f "$OUT/netbsd-APPLE_A5" ]; then
		scp -q "$D13:$D13_OBJ/sys/arch/evbarm/compile/APPLE_A5/netbsd" \
			"$OUT/netbsd-APPLE_A5"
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
scp -q "$ROOT/tools/a5-ramdisk-init.S" "$ROOT/tools/a5-init.ld" "$D13:/tmp/"
ssh_d13 "$TOOLDIR/bin/armv7--netbsdelf-eabihf-gcc -mfloat-abi=soft -nostdlib -static \
	-Wl,-T,/tmp/a5-init.ld -Wl,-z,max-page-size=0x1000 \
	-Wl,-z,common-page-size=0x1000 /tmp/a5-ramdisk-init.S -o /tmp/a5-init"

echo "== FFS ramdisk =="
ssh_d13 "R=/tmp/a5root O=$D13_OBJ SIZE=$SIZE T=$TOOLDIR sh -s" <<'REMOTE'
set -eu
rm -rf "$R"
mkdir -p "$R/sbin" "$R/bin" "$R/etc" "$R/dev"
cp /tmp/a5-init "$R/sbin/init"
for b in sh ls cat echo ps df mkdir rm; do
	cp "$O/bin/$b/$b" "$R/bin/$b"
done
cat > "$R/etc/rc" <<'RC'
#!/bin/sh
PATH=/bin:/sbin
TERM=dumb
export PATH TERM
echo "ramdisk: root mounted, init running"
exec /bin/sh
RC
chmod 755 "$R/etc/rc"
mknod "$R/dev/console" c 2 0
mknod "$R/dev/null" c 0 2
mknod "$R/dev/zero" c 0 3
mknod "$R/dev/tty" c 1 0
chmod 600 "$R/dev/console"
"$T/bin/nbmakefs" -t ffs -s "$SIZE" -o bsize=4096,fsize=512,version=1 \
	/tmp/ramdisk-a5.img "$R"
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
python3 "$ROOT/tools/make-a5-payload.py" \
	--kernel "$OUT/netbsd-APPLE_A5" --dtb "$DTB" \
	--trampoline "$OUT/a5-trampoline.bin" --initrd "$OUT/ramdisk-a5.img" \
	--dtb-out "$OUT/ipad2-initrd.dtb" \
	--out "$OUT/netbsd-a5-trampoline-ramdisk.bin"

if [ "$RUN_TEST" -eq 1 ]; then
	echo "== qemu test =="
	python3 "$ROOT/tools/test-a5-qemu.py" \
		--payload "$OUT/netbsd-a5-trampoline-ramdisk.bin" \
		--dtb "$OUT/ipad2-initrd.dtb" --console --run 60 --timeout 90
fi
