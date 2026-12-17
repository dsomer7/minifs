#ifndef MINIFS_DISK_H
#define MINIFS_DISK_H

#include <stdint.h>

#define FS_BLOCK_SIZE 4096

// A disk image: a file that we only ever read and write in whole blocks
struct disk {
    int fd;
    uint32_t nblocks;  // the size of the image, in blocks
};

// All functions that can fail return a negative errno
int disk_open(struct disk *d, const char *path);
int disk_create(struct disk *d, const char *path, uint32_t nblocks);
void disk_close(struct disk *d);
int disk_read(struct disk *d, uint32_t blockno, void *buf);
int disk_write(struct disk *d, uint32_t blockno, const void *buf);

#endif