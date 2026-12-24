#ifndef MINIFS_FS_H
#define MINIFS_FS_H

#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

#include "disk.h"

#define FS_ROOT_INO      1
#define FS_NAME_MAX      59
#define FS_LINK_MAX      65535   // what a uint16_t can count
#define FS_NDIRECT       12
#define FS_PTRS_PER_BLOCK (FS_BLOCK_SIZE / 4)   // 1024 block numbers in a pointer block
#define FS_MAX_BLOCKS    (FS_NDIRECT + FS_PTRS_PER_BLOCK + FS_PTRS_PER_BLOCK * FS_PTRS_PER_BLOCK)
#define FS_MAX_FILE_SIZE ((uint64_t)FS_MAX_BLOCKS * FS_BLOCK_SIZE)


// ---------- The on-disk format ----------
#define FS_MAGIC                0x53464E4D  // the bytes 4D 4E 46 53: "MNFS"
#define FS_VERSION              5
#define FS_INODE_SIZE           128
#define FS_INODES_PER_BLOCK     (FS_BLOCK_SIZE / FS_INODE_SIZE)
#define FS_BITS_PER_BLOCK       (FS_BLOCK_SIZE * 8)
#define FS_DIRENT_SIZE          64
#define FS_DIRENTS_PER_BLOCK    (FS_BLOCK_SIZE / FS_DIRENT_SIZE)
#define FS_MIN_JOURNAL          64      // blocks
#define FS_MAX_JOURNAL          (DISK_MAX_CHANGES + 2)
#define FS_MAX_OP               48      // no operation changes more blocks than this, plus the block bitmap
#define FS_CLEAN                1   // superblock states
#define FS_MOUNTED              2


// Block 0 of the image. Every number is stored little-endian.
struct fs_super {
    uint32_t magic;          // FS_MAGIC: "this is a minifs image"
    uint32_t version;        // FS_VERSION: which version of the format
    uint32_t block_size;     // FS_BLOCK_SIZE
    uint32_t nblocks;        // the size of the image, in blocks
    uint32_t ninodes;        // the size of the inode table, in inodes
    uint32_t inode_bitmap;   // the first block of each region
    uint32_t block_bitmap;
    uint32_t inode_table;
    uint32_t data_start;
    uint32_t free_blocks;    // kept up to date while mounted
    uint32_t free_inodes;
    uint32_t state;          // FS_CLEAN or FS_MOUNTED
    uint32_t journal;        // the first block of the journal. It ends at data_start
};

// A time, as stored on disk: struct timespec with fixed-width fields
struct fs_time {
    int64_t sec;    // seconds since the epoch
    uint32_t nsec;  // and nanoseconds
    uint32_t unused;
};

// One file or directory: entry 'ino' of the inode table
struct inode {
    uint16_t mode;                  // file type and permissions, as in st_mode; 0 = free
    uint16_t nlink;                 // how many directory entries point here
    uint32_t blocks;                // blocks in use, data and pointer blocks together
    uint32_t uid, gid;              // owner
    uint64_t size;                  // length of the data in bytes
    struct fs_time atime, mtime, ctime;
    uint32_t direct[FS_NDIRECT];    // the first blocks of the data; 0 = a hole
    uint32_t indirect;              // a block of numbers of data blocks
    uint32_t double_indirect;       // a block of numbers of blocks like that
};
_Static_assert(sizeof(struct inode) == FS_INODE_SIZE, "an inode must fill exactly one slot of the inode table");

// One name in a directory. Each block of a directory holds FS_DIRENTS_PER_BLOCK of these.
struct fs_dirent {
    uint32_t ino;               // 0 = unused slot
    char name[FS_NAME_MAX + 1]; // NUL-terminated
};
_Static_assert(sizeof(struct fs_dirent) == FS_DIRENT_SIZE, "a directory entry must be exactly 64 bytes");

// ---------- In memory ----------
// When reading a file updates its access time
enum atime_mode {
    ATIME_RELATIVE,     // only if it's older than the last change, or than a day
    ATIME_STRICT,       // always
    ATIME_NEVER,
};
struct fs {
    struct disk *disk;
    struct fs_super sb;     // the superblock, kept in memory while mounted
    int unclean;            // 1 if the last mount didn't end with fs_destroy
    int recovered;          // how many blocks came from the journal when mounting
    uint32_t *open_count;   // for every inode, how many times it's open right now
    enum atime_mode atime;
    int ordered;            // 1: the contents of files don't go through the journal
    uint8_t *freed;         // a bitmap: the blocks freed since the last commit
};

// Who is asking: the owner of anything they create
struct owner {
    uint32_t uid, gid;
};

// All functions that can fail return a negative errno, like FUSE wants
int fs_format(struct disk *disk, struct fs_super *sb);
int fs_read_super(struct disk *disk, struct fs_super *sb);
int fs_recover(struct disk *disk, struct fs_super *sb);
int fs_mount(struct fs *fs, struct disk *disk);
int fs_mark_mounted(struct fs *fs);
int fs_sync(struct fs *fs);
int fs_end_op(struct fs *fs);
void fs_destroy(struct fs *fs);
int fs_statfs(struct fs *fs, struct statvfs *sv);
int fs_lookup(struct fs *fs, const char *path);
int fs_open(struct fs *fs, uint32_t ino);
void fs_release(struct fs *fs, uint32_t ino);
int fs_stat(struct fs * fs, uint32_t ino, struct stat *st);
int fs_read(struct fs * fs, uint32_t ino, void *buf, size_t size, off_t offset);
int fs_accessed(struct fs *fs, uint32_t ino);
int fs_write(struct fs *fs, uint32_t ino, const void *buf, size_t size, off_t offset);
int fs_truncate(struct fs *fs, uint32_t ino, uint64_t size);
int fs_chmod(struct fs *fs, uint32_t ino, uint32_t mode);
int fs_chown(struct fs *fs, uint32_t ino, uint32_t uid, uint32_t gid);
int fs_set_times(struct fs *fs, uint32_t ino, const struct timespec tv[2]);
int fs_create(struct fs *fs, const char *path, uint32_t mode, struct owner who);
int fs_link(struct fs *fs, const char *from, const char *to);
int fs_adopt(struct fs *fs, uint32_t ino);
int fs_symlink(struct fs *fs, const char *target, const char *path, struct owner who);
int fs_readlink(struct fs *fs, uint32_t ino, char *buf, size_t size);
int fs_unlink(struct fs *fs, const char *path);
int fs_rmdir(struct fs *fs, const char *path);
int fs_rename(struct fs *fs, const char *from, const char *to, unsigned int flags);

#endif
