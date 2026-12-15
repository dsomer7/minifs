#ifndef MINIFS_FS_H
#define MINIFS_FS_H

#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

#include "disk.h"

#define FS_MAX_INODES    1024
#define FS_ROOT_INO      1
#define FS_NAME_MAX      59
#define FS_NDIRECT       12
#define FS_MAX_FILE_SIZE (FS_NDIRECT * FS_BLOCK_SIZE)

// One file per directory. Its inode number is its index in fs.inodes
struct inode {
    uint32_t mode;                  // file type and permissions, as in st_mode; 0 = free
    uint32_t nlink;                 // how many directories entries point here
    uint32_t uid, gid;              // owner
    uint64_t size;                  // length of the data in bytes
    struct timespec atime, mtime, ctime;
    uint32_t direct[FS_NDIRECT];    // the data's block numbers; 0 = none
};

// One name in a directory. A directory's data is an array of these
struct fs_dirent {
    uint32_t ino;               // 0 = unused slot
    char name[FS_NAME_MAX + 1]; // NUL-terminated
};

struct fs {
    struct disk *disk;
    struct inode inodes[FS_MAX_INODES];
    uint8_t *block_used;        // one byte per block of the disk: 1 = in use
    uint32_t free_blocks;
};

// All functions that can fail return a negative errno, like FUSE wants
int fs_init(struct fs *fs, struct disk *disk);
void fs_destroy(struct fs *fs);
void fs_statfs(struct fs *fs, struct statvfs *sv);
int fs_lookup(struct fs *fs, const char *path);
void fs_stat(struct fs * fs, uint32_t ino, struct stat *st);
int fs_read(struct fs * fs, uint32_t ino, void *buf, size_t size, off_t offset);
int fs_write(struct fs *fs, uint32_t ino, const void *buf, size_t size, off_t offset);
int fs_truncate(struct fs *fs, uint32_t ino, uint64_t size);
void fs_set_times(struct fs *fs, uint32_t ino, const struct timespec tv[2]);
int fs_create(struct fs *fs, const char *path, uint32_t mode);
int fs_unlink(struct fs *fs, const char *path);
int fs_rmdir(struct fs *fs, const char *path);

#endif