#!/usr/bin/env bats
load "$BATS_TEST_DIRNAME/../lib/helpers.bash"

# finalize_image.sh on a small image of the same shape: MBR, boot part, ext4.

FINALIZE="$TESTS_REPO_ROOT/scripts/golden_image/finalize_image.sh"

setup() {
    PATH="$PATH:/opt/homebrew/opt/e2fsprogs/sbin:/usr/local/opt/e2fsprogs/sbin:/usr/sbin:/sbin"
    command -v mke2fs >/dev/null && command -v debugfs >/dev/null || skip "needs e2fsprogs"
    T="$(mktemp -d "${BATS_TMPDIR:-/tmp}/mdb-fin.XXXXXX")"
    mkdir -p "$T/files/opt"; echo hello > "$T/files/opt/keep"
    dd if=/dev/urandom of="$T/files/opt/big" bs=1048576 count=5 2>/dev/null
    python3 - "$T" <<'PY'
import struct, sys
boot, root = 2 << 20, 48 << 20
h = bytearray(boot); h[510:512] = b"\x55\xaa"; h[1 << 20] = 7; h[440:444] = b"SIG!"
h[446:462] = struct.pack("<B3xB3xII", 0, 0x0c, 2048, 2048)
h[462:478] = struct.pack("<B3xB3xII", 0, 0x83, boot // 512, root // 512)
open(sys.argv[1] + "/head", "wb").write(h)
PY
    mke2fs -q -t ext4 -d "$T/files" "$T/root" 48M 2>/dev/null
    # An old key in a free block near the end, and one in a block that stays.
    python3 - "$T" <<'PY'
import re, subprocess, sys
p = sys.argv[1] + "/root"
free = re.findall(r"^  Free blocks: (\d.*)$", subprocess.run(["dumpe2fs", p], capture_output=True, text=True).stdout, re.M)
a, _, b = free[0].split(", ")[-1].partition("-")
with open(p, "r+b") as f:
    bs = 1024 if (48 << 20) // 1024 > 40000 else 4096
    bs = int(re.search(r"^Block size:\s+(\d+)", subprocess.run(["dumpe2fs", "-h", p], capture_output=True, text=True).stdout, re.M).group(1))
    f.seek(int(a) * bs); f.write(b"OLD-SECRET-KEY-123456")
PY
    cat "$T/head" "$T/root" | gzip > "$T/capture.img.gz"
}
teardown() { [ -n "${T:-}" ] && rm -rf "$T"; }

@test "the image shrinks, keeps its files and loses old data in free blocks" {
    gzip -dc "$T/capture.img.gz" | grep -qa OLD-SECRET-KEY-123456
    size=$(( 40 << 20 ))
    run "$FINALIZE" --image "$T/capture.img.gz" --output "$T/out.img.gz" --size "$size"
    echo "$output"; [ "$status" -eq 0 ]
    gzip -dc "$T/out.img.gz" > "$T/out.img"
    [ "$(wc -c < "$T/out.img" | tr -d ' ')" = "$size" ]
    ! grep -qa OLD-SECRET-KEY-123456 "$T/out.img"
    python3 - "$T" "$size" <<'PY'
import struct, sys
T, size = sys.argv[1], int(sys.argv[2]); d = open(T + "/out.img", "rb").read()
assert d[440:444] == b"SIG!" and d[1 << 20] == 7                       # PARTUUID and boot part
start, count = struct.unpack("<II", d[470:478])
assert (start + count) * 512 == size
open(T + "/r2", "wb").write(d[start * 512:])
PY
    e2fsck -fn "$T/r2"
    [ "$(debugfs -R 'cat /opt/keep' "$T/r2" 2>/dev/null)" = hello ]
    debugfs -R "dump /opt/big $T/big2" "$T/r2" 2>/dev/null; cmp "$T/big2" "$T/files/opt/big"
    [ -z "$(ls -d "$T"/.finalize.* 2>/dev/null)" ]
}

@test "a truncated capture and an existing output are refused" {
    gzip -dc "$T/capture.img.gz" | head -c $(( 30 << 20 )) | gzip > "$T/short.img.gz"
    run "$FINALIZE" --image "$T/short.img.gz" --output "$T/out.img.gz" --size $(( 40 << 20 ))
    [ "$status" -ne 0 ] && [[ "$output" == *truncated* ]] && [ ! -e "$T/out.img.gz" ]
    echo keep > "$T/out.img.gz"
    run "$FINALIZE" --image "$T/capture.img.gz" --output "$T/out.img.gz" --size $(( 40 << 20 ))
    [ "$status" -ne 0 ] && [ "$(cat "$T/out.img.gz")" = keep ]
}

@test "content that does not fit is an error, not a broken image" {
    run "$FINALIZE" --image "$T/capture.img.gz" --output "$T/out.img.gz" --size $(( 6 << 20 ))
    [ "$status" -ne 0 ] && [ ! -e "$T/out.img.gz" ]
}
