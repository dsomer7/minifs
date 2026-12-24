#!/usr/bin/env bash
# Format an image, mount it, use it like any other filesystem, check the
# results; then unmount, mount again, and check that everything is still there.
set -u

. tests/lib.sh

mount_fs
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

# --- indirect blocks and holes
free_before=$(stat -f -c %f .)
sizes=
for n in 12 13 1036 1037; do
    head -c $((n * 4096)) /dev/zero > zeros.bin
    sizes+="$n:$(($(stat -c %b zeros.bin) / 8)) "
done
expect "blocks with pointer blocks" "$sizes" "12:12 13:14 1036:1037 1037:1040 "
seq 1000000 > huge.txt
expect "double indirect" "$(md5sum < huge.txt)" "$(seq 1000000 | md5sum)"
truncate -s 1M huge.txt
expect "cut to single indirect" "$(stat -c %b huge.txt)" "$((257 * 8))"
expect "the rest is intact" "$(md5sum < huge.txt)" "$(seq 1000000 | head -c 1M | md5sum)"
truncate -s 4299210752 hole.bin
expect "the biggest file is one hole" "$(stat -c '%s %b' hole.bin)" "4299210752 0"
expect_error "one byte more" "File too large" truncate -s 4299210753 hole.bin
printf end | dd of=hole.bin bs=1 seek=4299210749 conv=notrunc status=none
expect "its last block" "$(stat -c %b hole.bin) $(tail -c 3 hole.bin)" "24 end"
expect "a hole reads as zeros" "$(head -c 1M hole.bin | tr -d '\0' | wc -c)" "0"
expect_error "disk full" "No space left" dd if=/dev/zero of=full.bin bs=64K status=none
expect "every block used" "$(stat -f -c %f .)" "0"
truncate -s -4K full.bin
truncate -s 48K one.bin # the 13th block needs a pointer block too: 2 blocks, and 1 is free
expect_error "one block short" "No space left" bash -c 'echo x >> one.bin'
expect "a failed write takes nothing" "$(stat -c %b one.bin) $(stat -f -c %f .)" "0 1"
rm zeros.bin huge.txt hole.bin full.bin one.bin
expect "pointer blocks freed" "$(stat -f -c %f .)" "$free_before"

# --- links
echo one > orig
ln orig second
expect "two names, one inode" "$(stat -c '%i %h' orig)" "$(stat -c '%i' second) 2"
echo two >> second
expect "one file through both names" "$(cat orig)" "$(printf 'one\ntwo')"
cat orig second > /dev/null # now the kernel has both in memory
echo three >> second
expect "and it stays one file" "$(tail -1 orig)" "three"
# mv notices two names of one file by itself, so call rename(2) directly
python3 -c "import os; os.rename('orig', 'second')"
expect "renaming onto another name of itself does nothing" "$(ls orig second 2>&1 | tr '\n' ' ')" "orig second "
rm orig
expect "one name left" "$(stat -c %h second) $(head -1 second)" "1 one"
mkdir ld
expect_error "hard link to a directory" "Operation not permitted" link ld ld2
expect_error "link to a name that exists" "File exists" link second ld
ln -s ../second ld/soft
expect "readlink" "$(readlink ld/soft)" "../second"
expect "through a symbolic link" "$(cat ld/soft)" "$(cat second)"
expect "size of a symbolic link" "$(stat -c '%F %s' ld/soft)" "symbolic link 9"
rm second
expect_error "a dangling link" "No such file" cat ld/soft
rm -r ld

# --- rename
echo one > old
ino=$(stat -c %i old)
mv old new
expect "same inode, new name" "$(ls -i old new 2> /dev/null)" "$ino new"
free_before=$(stat -f -c '%f %d' .)
echo two > other
mv other new
expect "the target is replaced" "$(cat new)" "two"
expect "and its inode freed" "$(stat -f -c '%f %d' .)" "$free_before"
mkdir -p from/box to
echo three > from/box/x
mv from/box to
expect "a directory moves with its contents" "$(cat to/box/x)" "three"
expect "links of both parents" "$(stat -c %h from to | tr '\n' ' ')" "2 3 "
expect_error "into itself" "to a subdirectory of itself" mv to to/box
expect_error "over a full directory" "Directory not empty" mv -T from to
mv -T to from
expect "over an empty directory" "$(cat from/box/x) $(stat -c %h from)" "three 3"
if mv --help | grep -q -- --exchange; then # since coreutils 9.5. random.sh tests it too
    mv --exchange -T new from/box
    expect "exchange" "$(cat from/box new/x)" "$(printf 'two\nthree')"
    expect "links after an exchange" "$(stat -c %h from) $(stat -c %h new)" "2 2"
fi
rm -r from new

# --- deleting an open file
# delete_open: an open file survives its deletion; its space comes back when it's closed.
delete_open() {
    echo one > file
    free_before=$(stat -f -c '%f %d' .)
    exec 7< file
    rm file
    expect "the name is gone" "$(ls)" "$1"
    expect "still using space" "$(stat -f -c '%f %d' .)" "$free_before"
    read -r line <&7 || line="read failed"
    expect "still readable" "$line" "one"
    exec 7<&- # close it
    expect "freed when closed" "$(stat -f -c '%f %d' .)" \
        "$((${free_before% *} + 1)) $((${free_before#* } + 1))"
}
delete_open "$(ls)"

# --- permissions
(umask 027; : > masked; mkdir maskedd)
expect "umask" "$(stat -c %a masked maskedd | tr '\n' ' ')" "640 750 "
echo text > p.txt
chmod 4751 p.txt
expect "chmod" "$(stat -c '%a %F' p.txt)" "4751 regular file"
echo more >> p.txt
expect "a write clears the setuid bit" "$(stat -c %a p.txt)" "751"
chmod 000 p.txt
expect_error "no read permission" "Permission denied" cat p.txt
chmod 400 p.txt
expect "read permission" "$(head -1 p.txt)" "text"
expect_error "no write permission" "Permission denied" bash -c 'echo x >> p.txt'
expect_error "giving a file away" "Operation not permitted" chown 0 p.txt
mkdir pd
echo x > pd/f
chmod 500 pd
expect_error "adding to a read-only directory" "Permission denied" touch pd/g
expect_error "removing from a read-only directory" "Permission denied" unlink pd/f
chmod 600 pd
expect_error "going through a directory without x" "Permission denied" cat pd/f
expect "but its names can be read" "$(ls pd 2> /dev/null)" "f"
chmod 2755 pd
mkdir pd/sub
expect "setgid is inherited" "$(stat -c %a pd/sub)" "2755"
rm -rf p.txt pd masked maskedd

# --- times
# changed FILE COMMAND...: run COMMAND, and say which times of FILE it changed: a, m or c.
changed() {
    local file=$1 before after
    shift
    before=($(stat -c '%.9X %.9Y %.9Z' "$file"))
    sleep 0.01
    "$@" > /dev/null
    after=($(stat -c '%.9X %.9Y %.9Z' "$file"))
    [ "${before[0]}" = "${after[0]}" ] || printf a
    [ "${before[1]}" = "${after[1]}" ] || printf m
    [ "${before[2]}" = "${after[2]}" ] || printf c
}
mkdir t t2
echo x > t/f
ln t/f watch # a second name, to find the inode again after a rename
expect "reading" "$(changed watch cat t/f)" "a"
expect "reading again" "$(changed watch cat t/f)" ""
expect "writing" "$(changed watch bash -c 'echo y >> t/f')" "mc"
expect "reading after a write" "$(changed watch cat t/f)" "a"
expect "chmod changes ctime" "$(changed watch chmod 600 t/f)" "c"
expect "linking" "$(changed watch ln t/f t/g)" "c"
expect "renaming" "$(changed watch mv t/f t/h)" "c"
expect "unlinking" "$(changed watch rm t/g)" "c"
expect "a directory, when a file is created" "$(changed t touch t/new)" "mc"
expect "but not when one is written" "$(changed t bash -c 'echo z >> t/new')" ""
expect "listing" "$(changed t ls t)" "a"
mkdir t/sub
before=$(stat -c %.9Y t/sub)
mv t/sub t2
expect "moving a directory keeps its mtime" "$(stat -c %.9Y t2/sub)" "$before"
rm -r t t2 watch

# --- fsync
# on_disk TEXT: is TEXT anywhere in the image?
on_disk() { grep -qaF "$1" "$IMG" && echo yes || echo no; }
: > f
sync f
mkdir new-directory
expect "changes stay in memory" "$(on_disk new-directory)" "no"
sync new-directory
expect "until an fsync, of a directory too" "$(on_disk new-directory)" "yes"
rm -r f new-directory

# --- errors
expect_error "missing file" "No such file" cat nope
expect_error "file as a directory" "Not a directory" cat a.txt/x
expect_error "name too long" "File name too long" touch "$(printf '%060d' 0)"
expect_error "file too large" "File too large" truncate -s 5G a.txt
expect_error "create twice" "File exists" mkdir a.txt

# --- deleting frees inodes and space
rm a.txt big.txt
expect "inodes freed" "$(stat -f -c %d .)" "4094"
# 387 blocks of metadata, and the root keeps its block of empty slots.
expect "space freed" "$(stat -f -c %f .)" "15996"

# --- everything survives a remount
mkdir -p keep old/sub
mv old/sub keep # so sub's ".." had to change
rmdir old
seq 10000 > keep/sub/data.txt
touch -d "2021-06-01 00:00:00 UTC" keep/sub/data.txt
free_before=$(stat -f -c '%f %d' .)
keep_ino=$(stat -c %i keep)
sub_ino=$(stat -c %i keep/sub)
unmount_fs
state() { number 44; }
# dotdot INO: where the ".." of directory INO points, read from the image.
dotdot() {
    local block=$(number $(inode "$1" 72)) # its direct[0]
    number $((block * 4096 + 64))
}
expect "clean after unmount" "$(state)" "1"
expect "dot-dot on the disk" "$(dotdot "$sub_ino")" "$keep_ino"
healthy
mount_fs -o strictatime
cd "$MNT"
expect "mounted state" "$(state)" "2"
expect_error "a mounted image is locked" "Device or resource busy" "$FSCK" "$IMG"
expect "no warning" "$(grep -c 'not unmounted cleanly' "$LOG")" "0"
expect "tree survives" "$(find . | sort | tr '\n' ' ')" \
    ". ./keep ./keep/sub ./keep/sub/data.txt "
expect "data survives" "$(md5sum < keep/sub/data.txt)" "$(seq 10000 | md5sum)"
expect "times survive" "$(stat -c %Y keep/sub/data.txt)" "1622505600"
expect "links survive" "$(stat -c %h keep)" "3"
expect "free counts survive" "$(stat -f -c '%f %d' .)" "$free_before"
expect "strictatime" "$(changed keep/sub/data.txt cat keep/sub/data.txt)" "a"
expect "every time" "$(changed keep/sub/data.txt cat keep/sub/data.txt)" "a"

# --- without libfuse's hidden files
unmount_fs
mount_fs -o hard_remove,noatime
cd "$MNT"
delete_open "$(ls)"
echo x > f
expect "noatime" "$(changed f cat f)" ""

# --- a failed mount leaves the image as it was
unmount_fs
expect_error "mount on a missing directory" "bad mount point" "$MINIFS" "$IMG" -f "$MNT/nope"
expect "still clean after a failed mount" "$(state)" "1"
healthy

# --- killed in the middle of work
for options in noatime data=ordered; do
    mount_fs -o "$options"
    mkdir "$MNT/$options"
    seq 10000 > "$MNT/$options/saved"
    sync "$MNT/$options/saved"
    # Create, overwrite, rename and delete files until minifs is gone
    (
        cd "$MNT/$options"
        for i in $(seq 1000000); do
            echo "$i" > "f$((i % 200))" && mv "f$((i % 200))" "g$((i % 70))" || break
            [ $((i % 50)) -ne 0 ] || rm -f g*
        done
    ) 2> /dev/null &
    worker=$!
    sleep 0.5
    kill -9 "$PID"
    wait "$worker"
    unmount_fs 2> /dev/null
    expect "fsck after a kill" "$("$FSCK" "$IMG" | grep -c 'no problems')" "1"
    mount_fs
    expect "what was synced is there" "$(md5sum < "$MNT/$options/saved")" "$(seq 10000 | md5sum)"
    unmount_fs
    healthy
done
expect "both were recovered" "$(grep -c 'blocks recovered from the journal' "$LOG")" "2"

echo "$passed passed, $failed failed"
[ "$failed" -eq 0 ]
