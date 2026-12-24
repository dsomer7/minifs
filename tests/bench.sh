#!/usr/bin/env bash
# bench.sh [-n] [MINIFS OPTION...]: format an image, mount it, and run the benchmark in it.
# The image is build/bench.img, on the same disk as this project. With -n (no FUSE), the
# benchmark calls the code of minifs directly.
set -eu

IMG=$PWD/build/bench.img
MNT=$(mktemp -d)
cleanup() {
    ! mountpoint -q "$MNT" || fusermount3 -u "$MNT"
    rmdir "$MNT"
    rm -f "$IMG"
}
trap cleanup EXIT

./build/mkfs.minifs "$IMG" 512M > /dev/null
if [ "${1:-}" = -n ]; then
    ./build/bench -d "$IMG"
else
    ./build/minifs "$IMG" "$MNT" "$@"
    ./build/bench "$MNT"
fi
