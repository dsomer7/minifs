#!/usr/bin/env bash
# Break an image in every way fsck knows about, one at a time. Check that it notices, that -y
# repairs it, and that everything the damage didn't touch is still there.
set -u

. tests/lib.sh

# A small tree to break. Inodes: 2 docs, 3 docs/sub, 4 docs/a.txt, 5 big.bin (13 blocks, so
# with a pointer block), 6 docs/sub/b.txt
mount_fs
mkdir -p "$MNT/docs/sub"
echo hello > "$MNT/docs/a.txt"
head -c $((13 * 4096)) /dev/zero > "$MNT/big.bin"
echo bye > "$MNT/docs/sub/b.txt"
unmount_fs
healthy
cp "$IMG" "$IMG.good"
trap 'rm -f "$IMG.good"; cleanup' EXIT

# poke OFFSET NUMBER: overwrite the 4-byte number at byte OFFSET of the image.
poke() {
    local n=$2 bytes=
    for _ in 1 2 3 4; do
        bytes+=$(printf '\\x%02x' $((n & 255)))
        n=$((n >> 8))
    done
    printf "$bytes" | dd of="$IMG" bs=1 seek="$1" conv=notrunc status=none
}

# damaged MESSAGE [OFFSET NUMBER]...: poke a good image, and see if fsck says MESSAGE. Then
# repair it, and check it again.
damaged() {
    local message=$1 out
    shift
    cp "$IMG.good" "$IMG"
    while [ $# -gt 0 ]; do
        poke "$1" "$2"
        shift 2
    done
    out=$("$FSCK" "$IMG")
    expect "exit code for '$message'" "$?" "4"
    expect "fsck's words" "$(grep -oF "$message" <<< "$out")" "$message"
    "$FSCK" -y "$IMG" > /dev/null
    expect "repairing '$message'" "$?" "1"
    healthy
}

# entry INO N: where entry N of directory INO is in the image.
entry() { echo $(($(number $(inode "$1" 72)) * 4096 + $2 * 64)); }
a_block=$(number $(inode 4 72))
b_block=$(number $(inode 6 72))
docs_block=$(number $(inode 2 72))

# --- inodes
damaged "inode 1: the root is not a directory" $(inode 1 0) 0
damaged "inode 4: unknown type, mode 10644" $(inode 4 0) $((1 << 16 | 0010644))
damaged "inode 4: impossible size 21474836486" $(inode 4 20) 5
damaged "inode 2: a directory of 100 bytes" $(inode 2 16) 100

# --- blocks
damaged "inode 4: impossible block number 99999" $(inode 4 72) 99999
damaged "inode 4: impossible block number 2" $(inode 4 72) 2
damaged "inode 6: block $a_block already belongs to inode 4" $(inode 6 72) "$a_block"
damaged "inode 4: block $((b_block + 1)) is past the end" $(inode 4 76) $((b_block + 1))
damaged "inode 5: says it has 15 blocks, but has 14" $(inode 5 4) 15
damaged "directory 3: has no first block" $(inode 3 72) 0

# --- directories
damaged "directory 2: its first entry isn't '.'" $(entry 2 0) 7
damaged "directory 2: its second entry isn't '..'" $(entry 2 1) 0
damaged "directory 2: 'a.txt' points to inode 9, which is free" $(entry 2 3) 9
damaged "directory 2: 'a.txt' points to inode 5000000, which is free" $(entry 2 3) 5000000
damaged "directory 2: an entry with an impossible name" $(($(entry 2 3) + 4)) 0
damaged "directory 2: 'a.txt' is a second name for directory 3" $(entry 2 3) 3
damaged "directory 3: '..' points to 1, but should point to 2" $(entry 3 1) 1
damaged "inode 4: in use, but has no name (an orphan)" $(entry 2 3) 0
damaged "directory 2: in a circle of directories" $(entry 1 2) 0 $(entry 3 2) 2
damaged "inode 4: link count is 3, but should be 1" $(inode 4 0) $((3 << 16 | 0100644))

# --- bitmaps and counts
damaged "inodes 4-5: in use, but marked as free" 4096 $((2#1001111))
damaged "inode 7: free, but marked as in use" 4096 $((2#11111111))
damaged "block $docs_block: in use, but marked as free" \
    $((2 * 4096 + docs_block / 32 * 4)) $(($(number $((2 * 4096 + docs_block / 32 * 4))) ^ 1 << docs_block % 32))
damaged "superblock: says 7 blocks are free" 36 7
damaged "superblock: says 7 inodes are free" 40 7

# --- what a repair keeps
# repaired [OFFSET NUMBER]...: poke a good image, repair it, and mount it.
repaired() {
    cp "$IMG.good" "$IMG"
    while [ $# -gt 0 ]; do
        poke "$1" "$2"
        shift 2
    done
    "$FSCK" -y "$IMG" > /dev/null
    mount_fs
}
tree() { (cd "$MNT" && find . | sort | tr '\n' ' '); }

repaired 4096 0 $((2 * 4096)) 0 36 0 40 0
expect "without bitmaps, nothing is lost" "$(tree)" \
    ". ./big.bin ./docs ./docs/a.txt ./docs/sub ./docs/sub/b.txt "
echo new > "$MNT/new"
expect "and a new file takes nobody's block" "$(cat "$MNT"/docs/a.txt "$MNT/docs/sub/b.txt")" \
    "$(printf 'hello\nbye')"
unmount_fs
healthy

repaired $(entry 1 2) 0
expect "a lost directory, with its contents" "$(tree)" \
    ". ./big.bin ./lost+found ./lost+found/#2 ./lost+found/#2/a.txt ./lost+found/#2/sub ./lost+found/#2/sub/b.txt "
expect "links in lost+found" "$(stat -c %h "$MNT/lost+found" "$MNT/lost+found/#2" | tr '\n' ' ')" "3 3 "
unmount_fs
healthy

repaired $(inode 1 0) 0
expect "a lost root" "$(ls "$MNT/lost+found" | tr '\n' ' ')" "#2 #5 "
expect "and what was in it" "$(cat "$MNT/lost+found/#2/a.txt")" "hello"
unmount_fs
healthy

# Inode 4 loses its name and has no links left: somebody deleted it while it was open
repaired $(entry 2 3) 0 $(inode 4 0) 0100644
expect "a deleted file is not brought back" "$(tree)" ". ./big.bin ./docs ./docs/sub ./docs/sub/b.txt "
unmount_fs
healthy

# Inode 4 is lost and found, deleted, used for another file, and lost again
repaired $(entry 2 3) 0
rm "$MNT/lost+found/#4"
echo again > "$MNT/again"
expect "the inode is used again" "$(stat -c %i "$MNT/again")" "4"
: > "$MNT/lost+found/#4"
unmount_fs
poke $(entry 1 5) 0
"$FSCK" -y "$IMG" > /dev/null
mount_fs
expect "a name that's taken" "$(cat "$MNT/lost+found/#4.1")" "again"
unmount_fs
healthy

# --- images it can't check
cp "$IMG.good" "$IMG"
poke 0 0
expect_error "no magic number" "not a minifs image" "$FSCK" "$IMG"
cp "$IMG.good" "$IMG"
poke 28 4
expect_error "a region in the wrong place" "damaged superblock" "$FSCK" "$IMG"
"$FSCK" "$IMG" 2> /dev/null
expect "exit code when it can't check" "$?" "8"

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
