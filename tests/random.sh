#!/usr/bin/env bash
# random.sh [SEED...]: random operations on minifs and on an ordinary directory must give the same.
# Without a seed, it picks three, different ones every time.
set -u

. tests/lib.sh

RANDOM_TEST=$PWD/build/random
OTHER=$(mktemp -d)
trap 'rm -rf "$OTHER"; cleanup' EXIT
[ $# -gt 0 ] || set -- $RANDOM $RANDOM $RANDOM

# same_tree WHEN: both directories hold the same files, with the same contents
same_tree() {
    expect "seed $seed, $1" "$(diff -r --no-dereference "$MNT" "$OTHER" 2>&1 | head -5)" ""
}

for seed in "$@"; do
    for options in noatime data=ordered; do
        mount_fs -o "$options"
        rm -rf "${MNT:?}"/* "${OTHER:?}"/*
        "$RANDOM_TEST" "$MNT" "$OTHER" "$seed" 20000
        expect "seed $seed, $options" "$?" "0"
        same_tree "$options"
        unmount_fs
        healthy
        mount_fs
        same_tree "$options, after a remount"
        unmount_fs
    done
done

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
