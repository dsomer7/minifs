#ifndef MINIFS_FS_H
#define MINIFS_FS_H

#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

#define FS_MAX_INODES    1024
#define FS_ROOT_INO      1
#define FS_NAME_MAX      59
#define FS_MAX_FILE_SIZE (64 * 1024 * 1024)
#define FS_CAPACITY      (256 * 1024 * 1024)
#define FS_BLOCK_SIZE    4096

// One file per directory. Its inode number is its index in fs.inodes
struct inode {
    uint32_t mode;      // file type and permissions, as in st_mode; 0 = free
    uint32_t nlink;     // how many directories entries point here
    uint32_t uid, gid;  // owner
    uint64_t size;      // length of the data in bytes
    struct timespec atime, mtime, ctime;
    char *data;         // the contents; NULL while size is 0
};

// One name in a directory. A directory's data is an array of these
struct fs_dirent {
    uint32_t ino;               // 0 = unused slot
    char name[FS_NAME_MAX + 1]; // NUL-terminated
};

struct fs {
    struct inode inodes[FS_MAX_INODES];
    uint64_t bytes_used;    // the data of all inodes together
};

// All functions that can fail return a negative errno, like FUSE wants
void fs_init(struct fs *fs);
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