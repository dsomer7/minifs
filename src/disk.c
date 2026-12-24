#include "disk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>


static int cache_init(struct disk *d) {
    d->cache = calloc(DISK_CACHE_BLOCKS, sizeof(struct cache_entry));
    d->reads = d->writes = d->hits = 0;
    d->on_write = NULL;
    return d->cache == NULL ? -ENOMEM : 0;
}


// Only one program at a time may use an image. The lock goes away when the file is closed,
// or when the program dies, however it dies
static int lock(int fd) {
    if (flock(fd, LOCK_EX | LOCK_NB) == 0)
        return 0;
    return errno == EWOULDBLOCK ? -EBUSY : -errno;
}


// 'flags' is O_RDWR, or O_RDONLY for a program that only looks
int disk_open(struct disk *d, const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0)
        return -errno;
    int ret = lock(fd);
    if (ret < 0) {
        close(fd);
        return ret;
    }

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    d->fd = fd;
    d->nblocks = st.st_size / FS_BLOCK_SIZE;
    return cache_init(d);
}


// Create (or empty) the file at 'path' and make it 'nblocks' blocks long
int disk_create(
    struct disk *d,
    const char *path,
    uint32_t nblocks
) {
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0)
        return -errno;
    int ret = lock(fd);
    if (ret < 0) {
        close(fd);
        return ret;
    }
    // Now that it's ours: empty it, then make it as long as it should be
    if (ftruncate(fd, 0) < 0 || ftruncate(fd, (off_t)nblocks * FS_BLOCK_SIZE) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    d->fd = fd;
    d->nblocks = nblocks;
    return cache_init(d);
}


void disk_close(struct disk *d) {
    disk_flush(d);
    free(d->cache);
    d->cache = NULL;
    close(d->fd);
    d->fd = -1;
}


// The real reading and writing, block 'blockno' of the image file
static int raw_read(
    struct disk *d,
    uint32_t blockno,
    void *buf
) {
    d->reads++;
    ssize_t n = pread(d->fd, buf, FS_BLOCK_SIZE, (off_t)blockno * FS_BLOCK_SIZE);
    if (n < 0)
        return -errno;
    if (n != FS_BLOCK_SIZE)
        return -EIO;
    return 0;
}


static int raw_write(
    struct disk *d,
    uint32_t blockno,
    const void *buf
) {
    d->writes++;
    if (d->on_write != NULL)
        d->on_write(blockno, buf);
    ssize_t n = pwrite(d->fd, buf, FS_BLOCK_SIZE, (off_t)blockno * FS_BLOCK_SIZE);
    if (n < 0)
        return -errno;
    if (n != FS_BLOCK_SIZE)
        return -EIO;
    return 0;
}


// Wait until everything written so far is on the real disk
static int raw_sync(struct disk *d) {
    if (d->on_write != NULL)
        d->on_write(0, NULL);
    return fsync(d->fd) < 0 ? -errno : 0;
}


// If entry 'e' holds a changed block, write it to the image
static int write_back(struct disk *d, struct cache_entry *e) {
    if (e->valid && e->dirty) {
        int ret = raw_write(d, e->blockno, e->data);
        if (ret < 0)
            return ret;
        e->dirty = 0;
    }
    return 0;
}


// A block can only live in one entry of the cache: this one
static struct cache_entry *slot(struct disk *d, uint32_t blockno) {
    return &d->cache[blockno % DISK_CACHE_BLOCKS];
}


int disk_read(
    struct disk *d,
    uint32_t blockno,
    void *buf
) {
    if (blockno >= d->nblocks)
        return -EIO;
    struct cache_entry *e = slot(d, blockno);
    if (e->valid && e->blockno == blockno) {
        d->hits++;
    } else {
        int ret = write_back(d, e); // save the block that was there
        if (ret < 0)
            return ret;
        e->valid = 0;
        ret = raw_read(d, blockno, e->data);
        if (ret < 0)
            return ret;
        e->blockno = blockno;
        e->valid = 1;
        e->dirty = 0;
    }
    memcpy(buf, e->data, FS_BLOCK_SIZE);
    return 0;
}


int disk_write(
    struct disk *d,
    uint32_t blockno,
    const void *buf
) {
    if (blockno >= d->nblocks)
        return -EIO;
    struct cache_entry *e = slot(d, blockno);
    if (e->valid && e->blockno == blockno) {
        d->hits++;
    } else {
        int ret = write_back(d, e); // save the block that was there
        if (ret < 0)
            return ret;
    }
    memcpy(e->data, buf, FS_BLOCK_SIZE);
    e->blockno = blockno;
    e->valid = 1;
    e->dirty = 1;   // reaches the image later, in write_back
    return 0;
}


// Write every changed block to the image, and ask the kernel to put the image itself on the real disk
int disk_flush(struct disk *d) {
    for (int i = 0; i < DISK_CACHE_BLOCKS; i++) {
        int ret = write_back(d, &d->cache[i]);
        if (ret < 0)
            return ret;
    }
    return raw_sync(d);
}
