#!/bin/sh
# make-grub.sh - build the GRUB files that grub-install writes to disk.
# Run on the build machine before making the ISO.
# Needs grub-mkimage and the BIOS modules (Debian/Ubuntu: grub-common grub-pc-bin).
set -eu

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
lib=${GRUB_LIB:-/usr/lib/grub/i386-pc}
font=${GRUB_FONT:-/usr/share/grub/unicode.pf2}
out="$here/../targets/AMD64/iso/appdata/grub-install"

for f in "$lib/boot.img" "$font"; do
    [ -f "$f" ] || { echo "make-grub: missing $f" >&2; exit 1; }
done
command -v grub-mkimage >/dev/null || { echo "make-grub: grub-mkimage not found" >&2; exit 1; }

cfg=$(mktemp)
trap 'rm -f "$cfg"' EXIT

# Runs inside core.img: find the disk that grub-install marked. The installer
# ISO has no marker, so it is never picked by mistake.
cat > "$cfg" <<'CFG'
search --no-floppy --file --set=root /ModuOS/System64/boot/grub/moduos.installed
set prefix=($root)/ModuOS/System64/boot/grub
CFG

mkdir -p "$out"
# Everything grub.cfg uses is built in, so no .mod files are needed on disk.
grub-mkimage -d "$lib" -O i386-pc -c "$cfg" -p /ModuOS/System64/boot/grub \
    -o "$out/core.img" \
    biosdisk part_msdos fat ext2 search search_fs_file normal configfile \
    multiboot2 all_video gfxterm font test echo ls halt reboot sleep

cp "$lib/boot.img" "$out/boot.img"
cp "$font" "$out/unicode.pf2"

size=$(wc -c < "$out/core.img")
# Must fit in the 1 MiB gap before the first partition and in low memory.
[ "$size" -le 491520 ] || { echo "make-grub: core.img too large ($size bytes)" >&2; exit 1; }
echo "make-grub: core.img is $size bytes, written to $out"
