#include "disk.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>


int disk_open(struct disk *d, const char *path) {
    int fd = open(path, O_RDWR);
    if (fd < 0)
        return -errno;

    struct stat st;
    if (fstat(fd, &st) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    d->fd = fd;
    d->nblocks = st.st_size / FS_BLOCK_SIZE;
    return 0;
}


// Create (or empty) the file at 'path' and make it 'nblocks' blocks long
int disk_create(struct disk *d, const char *path, uint32_t nblocks) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -errno;
    if (ftruncate(fd, (off_t)nblocks * FS_BLOCK_SIZE) < 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    d->fd = fd;
    d->nblocks = nblocks;
    return 0;
}


void disk_close(struct disk *d) {
    close(d->fd);
    d->fd = -1;
}


int disk_read(struct disk *d, uint32_t blockno, void *buf) {
    if (blockno >= d->nblocks)
        return -EIO;
    ssize_t n = pread(d->fd, buf, FS_BLOCK_SIZE, (off_t)blockno * FS_BLOCK_SIZE);
    if (n < 0)
        return -errno;
    if (n != FS_BLOCK_SIZE)
        return -EIO;
    return 0;
}


int disk_write(struct disk *d, uint32_t blockno, const void *buf) {
    if (blockno >= d->nblocks)
        return -EIO;
    ssize_t n = pwrite(d->fd, buf, FS_BLOCK_SIZE, (off_t)blockno * FS_BLOCK_SIZE);
    if (n < 0)
        return -errno;
    if (n != FS_BLOCK_SIZE)
        return -EIO;
    return 0;
}