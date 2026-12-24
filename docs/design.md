# The design of minifs

## On the disk

An image is a row of blocks of 4096 bytes. All numbers are little-endian. This is format version 6.

| Region | Size | Contents |
|---|---|---|
| superblock | 1 block | sizes, where the regions are, free counts, mounted or clean |
| inode bitmap | 1 block | one bit per inode: at most 32,768 |
| block bitmap | 1 block per 128 MiB | one bit per block, for the whole image |
| inode table | 1 block per 32 inodes | 128 bytes per inode; one inode per 16 KiB of image |
| journal | 1/64 of the image, 64 to 1002 blocks | the last transaction |
| data | the rest | contents, directories, pointer blocks |

`mkfs.minifs` prints this for an image. The regions depend on nothing but the size, so `fsck` can check
that they're where they should be.

**Inodes** hold the mode, the owner, the size, three times with nanoseconds, a link count, and 14 block numbers:
12 direct ones, one of a block of 1024 numbers, and one of a block of 1024 such blocks. A block number of 0
is a hole, which reads as zeros. Inode 0 is never used, and inode 1 is the root directory.

**Directories** are files of 64-byte entries: an inode number and a name of up to 59 bytes. Inode number 0
marks an unused entry. The first two entries are always `.` and `..`.

## In memory

`disk.c` keeps two sets of blocks:

- **the cache**: 1024 copies of blocks as they are on the disk. Block *n* can only be in entry
  *n* mod 1024.
- **the running transaction**: up to 1000 blocks that have been changed since the last commit, found
  through a hash table. A read looks here first.

An operation such as `rename` changes several blocks. They only ever go into the running transaction, and a
transaction only ends *between* two operations: when there might not be room for the next one, on
`fsync`, or on unmount. So a transaction always contains whole operations.

## The commit

```
1.  journal:  descriptor (which blocks?), then the new contents of each block
              fsync
2.  journal:  commit block, with a checksum of all of step 1
              fsync
3.  in place: each block goes where it belongs
              fsync
```

- **The power goes off during 1 or 2, before the commit block has arrived**: no block in place has been
  touched. At the next mount there's no valid commit block, and the filesystem is as it was before.
- **After that**: the next mount carries out step 3 again, from the journal. Doing it twice does no harm,
  because the journal holds whole blocks.
- **The next transaction overwrites this one in the journal.** That's safe because of the third `fsync`:
  by then, everything is in place.

**Why the checksum?** Between two `fsync`s, the disk may write in any order. When a transaction
overwrites the last one, some of its blocks may arrive while the old descriptor and the old commit
block are still there. That looks like a complete transaction with the wrong contents. The checksum
tells them apart.

### `-o data=ordered`

The contents of regular files aren't written to the journal. They go straight to their place before step 1's
`fsync`, so they're there before the commit block. New files are as safe as before. Overwriting
existing contents isn't atomic any more.

One exception: a block that was freed in the running transaction still belongs to its old file if the
power goes off before the commit. New contents for such a block go through the journal.

## Decisions

- **Why does the journal have room for only one transaction?** It's simple: recovery looks at one
  descriptor and one commit block. The price is that every commit has to wait until everything is in
  place.
- **Why a synchronous, single-threaded server?** Two operations never overlap, so there are no locks, and a
  transaction can end after any of them.
- **Why `attr_timeout=0`?** libfuse's high-level interface treats two hard links as two files. If the kernel
  kept attributes, the size under one name could be out of date after a write through the other.
- **Why isn't the kernel's writeback cache used?** The kernel would accept writes that don't fit on the disk.
  The program would never get the error.
