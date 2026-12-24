# What the test scripts share: making an image, mounting it, and comparing results.

umask 022 # what new files allow must not depend on who runs the tests
MINIFS=$PWD/build/minifs # a full path: the script won't stay in this directory
FSCK=$PWD/build/fsck.minifs
MNT=$(mktemp -d)
IMG=$(mktemp)
LOG=$(mktemp)
PID=
./build/mkfs.minifs "$IMG" 64M > /dev/null

# Mount in the background, and wait until the mount appears. Arguments are passed on to minifs.
mount_fs() {
    "$MINIFS" "$IMG" -f "$MNT" "$@" 2>> "$LOG" &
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
    if grep -qE 'Sanitizer|runtime error' "$LOG"; then # only if minifs was built with sanitizers
        cat "$LOG"
        rm -f "$IMG" "$LOG"
        exit 1
    fi
    rm -f "$IMG" "$LOG"
}
trap cleanup EXIT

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

# number OFFSET: the 4-byte number at byte OFFSET of the image.
number() { od -An -t u4 -j "$1" -N 4 "$IMG" | tr -d ' '; }

# inode INO OFFSET: where byte OFFSET of inode INO is in the image.
inode() { echo $((3 * 4096 + $1 * 128 + $2)); }

# The image, unmounted, must pass fsck.
healthy() {
    local out
    out=$("$FSCK" "$IMG")
    expect "fsck" "$? $(grep -v 'no problems' <<< "$out")" "0 "
}
