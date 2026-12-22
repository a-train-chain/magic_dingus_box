#!/usr/bin/env bash
#
# Magic Dingus Box - make a captured image fit every 64 GB card
#
# Runs on the OPERATOR'S MAC, on a finished clone_live_sd.sh capture. "64 GB"
# cards differ by over 1 GB: the source card holds 63.86 GB and a card this
# image must fit holds 62.53. This shrinks the root filesystem and its
# partition so the image is SIZE bytes; first_boot.sh grows them back to the
# card. Offline it can also blank every free block, which a fill on the
# running box cannot promise.
#
# The capture is only read. Work files go next to the output and need about
# twice the card's size there.
#
# Usage: ./finalize_image.sh --image capture.img.gz --output golden.img.gz [--size BYTES]
#
# Needs e2fsprogs (brew install e2fsprogs) and python3.
# Run scan_image_for_secrets.sh on the OUTPUT afterwards, with --expect-bytes SIZE.

set -euo pipefail

IMAGE="" OUTPUT="" SIZE=60129542144   # 56 GiB
while [[ $# -gt 0 ]]; do
    case "$1" in
        --image)  IMAGE="$2"; shift 2 ;;
        --output) OUTPUT="$2"; shift 2 ;;
        --size)   SIZE="$2"; shift 2 ;;
        -h|--help) sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit 0 ;;
        *) echo "Unknown arg: $1" >&2; exit 2 ;;
    esac
done
die() { echo "ERROR: $*" >&2; exit 1; }
say() { echo "$(date +%H:%M:%S) $*"; }
[[ -f "$IMAGE" && -n "$OUTPUT" ]] || { echo "--image and --output are required" >&2; exit 2; }
[[ ! -e "$OUTPUT" ]] || die "$OUTPUT already exists"
[[ "$SIZE" =~ ^[0-9]+$ ]] && (( SIZE % 1048576 == 0 )) || die "--size must be whole MiB"

PATH="$PATH:/opt/homebrew/opt/e2fsprogs/sbin:/usr/local/opt/e2fsprogs/sbin:/usr/sbin:/sbin"
for tool in e2fsck resize2fs dumpe2fs python3 gzip; do
    command -v "$tool" >/dev/null || die "$tool not found (brew install e2fsprogs)"
done
GZIP="$(command -v pigz || command -v gzip)"

WORK="$(mktemp -d "$(dirname "$OUTPUT")/.finalize.XXXXXX")"
trap 'rm -rf "$WORK"' EXIT
trap 'exit 130' INT TERM HUP

say "unpacking into boot part + root filesystem"
gzip -dc "$IMAGE" | python3 -c '
import struct, sys
src, work = sys.stdin.buffer, sys.argv[1]
head = src.read(512)
if len(head) != 512 or head[510:] != b"\x55\xaa": sys.exit("no MBR partition table")
parts = [struct.unpack("<B3xB3xII", head[446+16*i:462+16*i]) for i in range(4)]
start, count = parts[1][2] * 512, parts[1][3] * 512
if parts[1][1] != 0x83 or any(p[1] for p in parts[2:]): sys.exit("partition 2 is not the last, Linux partition")
total = 512
with open(work + "/head", "wb") as f:
    f.write(head)
    while total < start:
        b = src.read(min(1 << 20, start - total))
        if not b: sys.exit("image ends inside the boot part")
        f.write(b); total += len(b)
with open(work + "/root", "wb") as f:
    while True:
        b = src.read(1 << 22)
        if not b: break
        f.write(b); total += len(b)
if total < start + count: sys.exit("image is truncated: %d bytes, partition 2 ends at %d" % (total, start + count))
open(work + "/start", "w").write(str(start)); print("  %d bytes read" % total)
' "$WORK" || die "could not unpack $IMAGE"
START="$(cat "$WORK/start")"
(( SIZE > START )) || die "--size is smaller than the boot part"

# 0 = clean, 1 = it replayed the journal of a filesystem captured while mounted.
fsck() { local rc=0; e2fsck "$@" > "$WORK/fsck.log" 2>&1 || rc=$?; (( rc <= 1 )) || { cat "$WORK/fsck.log"; die "e2fsck $1 exited $rc"; }; return 0; }
say "checking the root filesystem"
fsck -fy "$WORK/root"
say "shrinking it to $(( SIZE - START )) bytes"
resize2fs "$WORK/root" "$(( (SIZE - START) / 512 ))s" > "$WORK/resize.log" 2>&1 \
    || { cat "$WORK/resize.log"; die "resize2fs failed (more content than fits?)"; }

say "blanking free blocks"
dumpe2fs "$WORK/root" 2>/dev/null > "$WORK/groups"
python3 - "$WORK" "$(( SIZE - START ))" <<'PY' || die "blanking failed"
import os, re, sys
work, size = sys.argv[1], int(sys.argv[2])
text = open(work + "/groups").read()
bs = int(re.search(r"^Block size:\s+(\d+)", text, re.M).group(1))
blocks = int(re.search(r"^Block count:\s+(\d+)", text, re.M).group(1))
if blocks * bs > size: sys.exit("filesystem is still larger than its partition")
fixed = free = 0
with open(work + "/root", "r+b") as f:
    f.truncate(size)
    for line in re.findall(r"^  Free blocks: (\d.*)$", text, re.M):
        for r in line.split(", "):
            a, _, b = r.partition("-")
            at, end = int(a) * bs, (int(b or a) + 1) * bs
            free += end - at
            while at < end:
                n = min(1 << 22, end - at)
                f.seek(at); buf = f.read(n)
                if buf.count(0) != n:
                    fixed += sum(1 for q in range(0, n, bs) if buf.count(0, q, q + bs) != bs)
                    f.seek(at); f.write(bytes(n))
                at += n
print("  %.2f GiB free; %d block(s) still held old data" % (free / 2**30, fixed))
PY
e2fsck -fn "$WORK/root" > "$WORK/fsck.log" 2>&1 || { cat "$WORK/fsck.log"; die "the shrunk filesystem is not clean"; }

python3 - "$WORK/head" "$(( (SIZE - START) / 512 ))" <<'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(446 + 16 + 12); f.write(struct.pack("<I", int(sys.argv[2])))
PY

say "packing $(basename "$OUTPUT")"
cat "$WORK/head" "$WORK/root" | "$GZIP" -1 > "$WORK/out.gz"
GOT="$(gzip -dc "$WORK/out.gz" | wc -c | tr -d ' ')"
[[ "$GOT" == "$SIZE" ]] || die "packed image unpacks to $GOT bytes, expected $SIZE"
mv "$WORK/out.gz" "$OUTPUT"
say "done: $OUTPUT ($SIZE bytes unpacked)"
echo "Next: scan_image_for_secrets.sh --image '$OUTPUT' --pi <source box> --expect-bytes $SIZE"
