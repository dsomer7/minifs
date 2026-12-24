#!/usr/bin/env bash
# Format an image, mount it, use it like any other filesystem, check the
# results; then unmount, mount again, and check that everything is still there.
set -u

MINIFS=$PWD/build/minifs # a full path: the script won't stay in this directory
MNT=$(mktemp -d)
IMG=$(mktemp)
LOG=$(mktemp)
PID=
./build/mkfs.minifs "$IMG" 64M > /dev/null

# Mount in the background, and wait until the mount appears.
mount_fs() {
    "$MINIFS" "$IMG" -f "$MNT" 2>> "$LOG" &
    PID=$!
    for _ in $(seq 50); do
        mountpoint -q "$MNT" && return
        sleep 0.1
    done
    echo "minifs did not mount:"
    cat "$LOG"
    exit 1
}

# Leave the mount, unmount, and wait until minifs has exited.
unmount_fs() {
    cd /
    fusermount3 -u "$MNT" 2> /dev/null
    wait "$PID"
}

cleanup() {
    unmount_fs
    rmdir "$MNT"
    rm -f "$IMG" "$LOG"
}
trap cleanup EXIT

mount_fs

passed=0
failed=0

# expect WHAT ACTUAL EXPECTED
expect() {
    if [ "$2" = "$3" ]; then
        passed=$((passed + 1))
    else
        echo "FAIL: $1: got '$2', expected '$3'"
        failed=$((failed + 1))
    fi
}

# expect_error WHAT MESSAGE COMMAND...: COMMAND must fail, saying MESSAGE.
expect_error() {
    local what=$1 message=$2
    shift 2
    local out
    if out=$("$@" 2>&1); then
        echo "FAIL: $what: succeeded"
        failed=$((failed + 1))
    elif [[ $out == *"$message"* ]]; then
        passed=$((passed + 1))
    else
        echo "FAIL: $what: $out"
        failed=$((failed + 1))
    fi
}

cd "$MNT"

# --- an empty filesystem
expect "empty root" "$(ls -A)" ""
expect "free inodes" "$(stat -f -c %d .)" "4094"

# --- files
echo "hello" > a.txt
expect "write and read" "$(cat a.txt)" "hello"
expect "size" "$(stat -c %s a.txt)" "6"
echo "bye" > a.txt
expect "overwrite truncates" "$(cat a.txt)" "bye"
echo "more" >> a.txt
expect "append" "$(cat a.txt)" "$(printf 'bye\nmore')"
truncate -s 2 a.txt
expect "truncate" "$(cat a.txt)" "by"
truncate -s 4 a.txt
expect "grow with zeros" "$(od -An -c a.txt | tr -s ' ')" " b y \0 \0"
expect "a small file uses a block" "$(stat -c  %b a.txt)" "8"
seq 10000 > big.txt
expect "big file" "$(md5sum < big.txt)" "$(seq 10000 | md5sum)"
touch -d "2020-01-01 00:00:00 UTC" a.txt
expect "set mtime" "$(stat -c %Y a.txt)" "1577836800"

# --- directories
mkdir -p d1/d2
echo "deep" > d1/d2/x.txt
expect "nested file" "$(cat d1/d2/x.txt)" "deep"
expect "links of a directory" "$(stat -c %h d1)" "3"
expect "a directory is a block" "$(stat -c %s d1)" "4096"
expect "dot and dot-dot" "$(ls -fa d1 | tr '\n' ' ')" ". .. d2 "
for i in $(seq 62); do : > d1/f$i; done
expect "a 65th entry needs a 2nd block" "$(stat -c %s d1)" "8192"
expect_error "rmdir non-empty" "Directory not empty" rmdir d1/d2
expect_error "rm a directory" "Is a directory" rm d1
rm -r d1
expect "rm -r" "$(ls)" "$(printf 'a.txt\nbig.txt')"
expect "links of root" "$(stat -c %h .)" "2"

# --- errors
expect_error "missing file" "No such file" cat nope
expect_error "file as a directory" "Not a directory" cat a.txt/x
expect_error "name too long" "File name too long" touch "$(printf '%060d' 0)"
expect_error "file too large" "File too large" truncate -s 100M a.txt
expect_error "more than 12 blocks" "File too large" \
    dd if=/dev/zero of=c.txt bs=49153 count=1 status=none
expect_error "create twice" "File exists" mkdir a.txt

# --- deleting frees inodes and space
rm a.txt big.txt c.txt
expect "inodes freed" "$(stat -f -c %d .)" "4094"
# 131 blocks of metadata, and the root keeps its block of empty slots.
expect "space freed" "$(stat -f -c %f .)" "16252"

# --- everything survives a remount
mkdir -p keep/sub
seq 10000 > keep/sub/data.txt
touch -d "2021-06-01 00:00:00 UTC" keep/sub/data.txt
free_before=$(stat -f -c '%f %d' .)
keep_ino=$(stat -c %i keep)
sub_ino=$(stat -c %i keep/sub)
unmount_fs
# number OFFSET: the 4-byte number at byte OFFSET of the image.
number() { od -An -t u4 -j "$1" -N 4 "$IMG" | tr -d ' '; }
state() { number 44; }
# dotdot INO: where the ".." of directory INO points, read from the image.
dotdot() {
    local block=$(number $((3 * 4096 + $1 * 128 + 72))) # its direct[0]
    number $((block * 4096 + 64))
}
expect "clean after unmount" "$(state)" "1"
expect "dot-dot on the disk" "$(dotdot "$sub_ino")" "$keep_ino"
mount_fs
cd "$MNT"
expect "mounted state" "$(state)" "2"
expect "no warning" "$(grep -c 'not unmounted cleanly' "$LOG")" "0"
expect "tree survives" "$(find . | sort | tr '\n' ' ')" \
    ". ./keep ./keep/sub ./keep/sub/data.txt "
expect "data survives" "$(md5sum < keep/sub/data.txt)" "$(seq 10000 | md5sum)"
expect "times survive" "$(stat -c %Y keep/sub/data.txt)" "1622505600"
expect "links survive" "$(stat -c %h keep)" "3"
expect "free counts survive" "$(stat -f -c '%f %d' .)" "$free_before"

# --- a failed mount leaves the image as it was
unmount_fs
expect_error "mount on a missing directory" "bad mount point" "$MINIFS" "$IMG" -f "$MNT/nope"
expect "still clean after a failed mount" "$(state)" "1"

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
