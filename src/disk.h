#ifndef MINIFS_DISK_H
#define MINIFS_DISK_H

#include <stdint.h>

#define FS_BLOCK_SIZE       4096
#define DISK_CACHE_BLOCKS   1024    // 4 MiB of cache


// A copy of one block of the image, kept in memory
struct cache_entry {
    uint32_t blockno;
    int valid;  // 1 if this entry holds a block at all
    int dirty;  // 1 if changed since it was read
    char data[FS_BLOCK_SIZE];
};


// A disk image: a file that we only ever read and write in whole blocks
struct disk {
    int fd;
    uint32_t nblocks;  // the size of the image, in blocks
    struct cache_entry *cache;  // DISK_CACHE_BLOCKS entries
    uint64_t reads, writes, hits;   // counters, for the curious
    // If set, called for every block that's written to the image, and with NULL for every fsync
    void (*on_write)(uint32_t blockno, const void *data);
};

// All functions that can fail return a negative errno
int disk_open(struct disk *d, const char *path, int flags);
int disk_create(struct disk *d, const char *path, uint32_t nblocks);
void disk_close(struct disk *d);
int disk_read(struct disk *d, uint32_t blockno, void *buf);
int disk_write(struct disk *d, uint32_t blockno, const void *buf);
int disk_flush(struct disk *d);

#endif
