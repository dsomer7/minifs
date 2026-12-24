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
    d->changes = calloc(DISK_MAX_CHANGES, sizeof(struct change));
    d->nchanges = 0;
    d->max_changes = DISK_MAX_CHANGES;
    d->journal_start = d->journal_blocks = d->sequence = 0;
    d->reads = d->writes = d->hits = 0;
    d->on_write = NULL;
    return d->cache == NULL || d->changes == NULL ? -ENOMEM : 0;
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
    free(d->changes);
    d->cache = NULL;
    d->changes = NULL;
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


// A block can only live in one entry of the cache: this one
static struct cache_entry *slot(struct disk *d, uint32_t blockno) {
    return &d->cache[blockno % DISK_CACHE_BLOCKS];
}


// The changed version of a block, or NULL if it hasn't changed since the last disk_flush
static struct change *find_change(struct disk *d, uint32_t blockno) {
    for (uint32_t i = d->nchanges; i > 0; i--) {    // the newest first: they're used the most
        if (d->changes[i - 1].blockno == blockno)
            return &d->changes[i - 1];
    }
    return NULL;
}


int disk_read(
    struct disk *d,
    uint32_t blockno,
    void *buf
) {
    if (blockno >= d->nblocks)
        return -EIO;
    struct change *c = find_change(d, blockno);
    if (c != NULL) {
        d->hits++;
        memcpy(buf, c->data, FS_BLOCK_SIZE);
        return 0;
    }
    struct cache_entry *e = slot(d, blockno);
    if (e->valid && e->blockno == blockno) {
        d->hits++;
    } else {
        e->valid = 0;
        int ret = raw_read(d, blockno, e->data);
        if (ret < 0)
            return ret;
        e->blockno = blockno;
        e->valid = 1;
    }
    memcpy(buf, e->data, FS_BLOCK_SIZE);
    return 0;
}


// Add a block to the running transaction. Nothing reaches the image before disk_flush
int disk_write(
    struct disk *d,
    uint32_t blockno,
    const void *buf
) {
    if (blockno >= d->nblocks)
        return -EIO;
    struct change *c = find_change(d, blockno);
    if (c != NULL) {
        d->hits++;
    } else {
        if (d->nchanges == d->max_changes) {
            if (d->journal_blocks > 0)
                return -ENOSPC;     // we're in the middle of an operation: this can't be split
            int ret = disk_flush(d);
            if (ret < 0)
                return ret;
        }
        c = &d->changes[d->nchanges++];
        c->blockno = blockno;
    }
    memcpy(c->data, buf, FS_BLOCK_SIZE);
    return 0;
}


// From now on, use the 'nblocks' blocks from 'start' as a journal
int disk_use_journal(struct disk *d, uint32_t start, uint32_t nblocks) {
    struct journal_block first;
    int ret = disk_read(d, start, &first);
    if (ret < 0)
        return ret;
    // Go on counting where the last mount stopped, so that a number is never used twice
    d->sequence = first.magic == JOURNAL_DESCRIPTOR ? first.sequence + 1 : 1;
    d->journal_start = start;
    d->journal_blocks = nblocks;
    if (d->max_changes > nblocks - 2)
        d->max_changes = nblocks - 2;   // the descriptor and the commit block need room too
    return 0;
}


// Write the running transaction to the journal. When this returns, it's safe
static int write_journal(struct disk *d) {
    struct journal_block jb = {
        .magic = JOURNAL_DESCRIPTOR, .sequence = d->sequence, .count = d->nchanges
    };
    for (uint32_t i = 0; i < d->nchanges; i++)
        jb.blocknos[i] = d->changes[i].blockno;

    // 1. What we're going to do
    int ret = raw_write(d, d->journal_start, &jb);
    for (uint32_t i = 0; i < d->nchanges && ret == 0; i++)
        ret = raw_write(d, d->journal_start + 1 + i, d->changes[i].data);
    if (ret == 0)
        ret = raw_sync(d);
    if (ret < 0)
        return ret;

    // 2. One block that says that all of the above is there
    jb = (struct journal_block){
        .magic = JOURNAL_COMMIT, .sequence = d->sequence, .count = d->nchanges
    };
    ret = raw_write(d, d->journal_start + 1 + d->nchanges, &jb);
    return ret < 0 ? ret : raw_sync(d);
}


// End the running transaction: put all its changes on the disk. With a journal, either all
// of them survive a crash, or none
int disk_flush(struct disk *d) {
    if (d->nchanges == 0)
        return 0;
    int ret = 0;
    if (d->journal_blocks > 0)
        ret = write_journal(d);

    // 3. Now do it: every block goes where it belongs
    for (uint32_t i = 0; i < d->nchanges && ret == 0; i++) {
        struct change *c = &d->changes[i];
        ret = raw_write(d, c->blockno, c->data);
        struct cache_entry *e = slot(d, c->blockno);
        e->blockno = c->blockno;
        e->valid = 1;
        memcpy(e->data, c->data, FS_BLOCK_SIZE);
    }
    if (ret == 0)
        ret = raw_sync(d);
    if (ret < 0)
        return ret;
    d->nchanges = 0;
    d->sequence++;
    return 0;
}
