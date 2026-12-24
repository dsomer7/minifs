# minifs

A crash-safe filesystem for Linux, written from scratch in 3000 lines of C. It lives in a disk image, and
you mount it through FUSE and use it like any other disk. It has a journal, tested against thousands of
simulated power cuts, and a checker that finds and repairs damage from other causes.

```
$ ./build/mkfs.minifs disk.img 64M      # format
$ mkdir -p mnt
$ ./build/minifs disk.img mnt           # mount
$ cp -r src tests mnt/                  # use
$ fusermount3 -u mnt                    # unmount
$ ./build/fsck.minifs disk.img          # check
disk.img: no problems, 20 of 4096 inodes and 432 of 16384 blocks in use
```

It is a project for learning how filesystems work. **Don't keep your only copy of anything in it.**

## Pulling the plug

The most unusual part is a test. `crashtest` runs 15 operations (create, append, rename, truncate,
delete...), and logs every block that's written. Then it builds the disk as a power cut could have left
it, at every moment, **with the writes since the last `fsync` arriving in any order**. (Where more than
12 writes are waiting, trying every combination is too much: it then leaves out one write at a time.) It
runs `fsck` on each of these images, mounts it so that the journal recovers, and checks that every file is
either as it was before the operation or as it was after it.

| | crashes tried | did harm |
|---|---:|---:|
| without the journal | 1071 | 993 |
| with a journal, but without checksums | 3042 | 438 |
| minifs as it is | 3042 | **0** |

The middle row is why the journal has checksums. Without them it looks right, and as long as the writes
arrive in order, it passes. If they don't, the commit block of an old transaction can stand behind the blocks of a new
one, and the recovery then destroys the filesystem. A checksum in the commit block prevents that.

## Features

- Files up to 4 GiB (direct, indirect and double indirect blocks), with holes
- Directories, hard links, symbolic links, atomic `rename`, `RENAME_EXCHANGE`
- Files that are deleted while they're open live until they're closed
- Owners, permissions, setgid directories; `atime` with `relatime`, `strictatime` or `noatime`
- A write-ahead journal: everything through the journal (the default), or only metadata
  (`-o data=ordered`, faster; overwriting a file can then end half-done)
- `fsck.minifs`: checks inodes, blocks, directories, link counts and bitmaps; `-y` repairs them, and puts
  files without a name into `lost+found`

## Building

Linux, a C17 compiler, `make`, `pkg-config` and libfuse 3:

```bash
sudo pacman -S fuse3                            # Arch
sudo apt install pkg-config fuse3 libfuse3-dev  # Ubuntu, Debian
make
```

## Testing

```bash
make test       # needs no root
make crash      # every power cut, with writes in any order
make bench
```

`make test` runs about 270 checks through the mounted filesystem, among them damaged images for `fsck`, and
`kill -9` in the middle of work. `random.c` does 20,000 random operations on minifs and on an ordinary
directory, and stops at the first difference. The GitHub Actions workflow runs it all with gcc and clang,
and with AddressSanitizer and UndefinedBehaviorSanitizer.

## Performance

| | minifs | minifs, `data=ordered` | btrfs, directly |
|---|---:|---:|---:|
| write 64 MiB, then `fsync` | 180 MiB/s | 285 MiB/s | 566 MiB/s |
| read it again (from the page cache) | 5,600 MiB/s | 5,600 MiB/s | 13,700 MiB/s |
| create 1000 files of 1 KiB | 12,000 /s | 11,800 /s | 83,000 /s |
| `stat` them | 56,000 /s | 57,000 /s | 2,100,000 /s |
| delete them | 47,000 /s | 47,000 /s | 87,000 /s |
| write 100 bytes, then `fsync` | 363 /s | 362 /s | 1,350 /s |

*Medians of 5 runs with 7 rounds each, on a Core Ultra 9 185H with an NVMe SSD, Linux 7.3,
the image on btrfs with compression, while the computer was nearly idle. `make bench` measures yours.*

Where the time goes:

- **FUSE costs about 15 µs per request**: the kernel has to wake minifs up and wait for its answer. Large
  reads and writes hardly notice. `stat` does.
- **The journal writes everything twice**, and each commit waits for the disk three times. That's the
  price of the 0 in the table above.

## How it works

```
  program ── system call ──▶ kernel ── FUSE ──▶ main.c     translates requests
                                                  │
                                                 fs.c      inodes, directories, bitmaps, blocks
                                                  │
                                                disk.c     cache, transactions, journal
                                                  │
                                               disk.img
```

The [design document](docs/design.md) describes the format on the disk, and the protocol that makes
the journal safe.

## Limits

- One thread: one request at a time.
- Looking up a name reads the directory from the start, so directories with many thousands of files are
  slow.
- At most 32,768 files, names of at most 59 bytes. Images can be about 62 GiB.
- No extended attributes or ACLs, and no devices, sockets or named pipes.
- If minifs is killed while a deleted file is still open, that file's space stays lost until
  `fsck.minifs -y`.

## Sources

Modelled on ext2 and ext3. I learned from *Operating Systems: Three Easy Pieces* (the chapters on
persistence), Dave Poirier's *The Second Extended File System*, and libfuse's examples.

## License

MIT, see [LICENSE](LICENSE).
