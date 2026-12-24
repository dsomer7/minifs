#define _DEFAULT_SOURCE     // for pwritev, which isn't in POSIX
#include "disk.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#define FNV_START 14695981039346656037u     // where every checksum starts
#define MAX_IOV   1024      // pwritev takes no more pieces than this


static int cache_init(struct disk *d) {
    d->cache = calloc(DISK_CACHE_BLOCKS, sizeof(struct cache_entry));
    d->changes = calloc(DISK_MAX_CHANGES, sizeof(struct change));
    d->nchanges = 0;
    memset(d->first_change, 0, sizeof(d->first_change));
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


// Write 'n' blocks to consecutive places, 'blockno' and after, with one system call
static int raw_write(
    struct disk *d,
    uint32_t blockno,
    struct iovec *iov,
    uint32_t n
) {
    d->writes += n;
    for (uint32_t i = 0; i < n; i++) {
        iov[i].iov_len = FS_BLOCK_SIZE;
        if (d->on_write != NULL)
            d->on_write(blockno + i, iov[i].iov_base);
    }
    ssize_t done = pwritev(d->fd, iov, n, (off_t)blockno * FS_BLOCK_SIZE);
    if (done < 0)
        return -errno;
    return done == (ssize_t)n * FS_BLOCK_SIZE ? 0 : -EIO;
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
    for (int i = d->first_change[blockno % DISK_BUCKETS]; i != 0; i = d->next_change[i - 1]) {
        if (d->changes[i - 1].blockno == blockno)
            return &d->changes[i - 1];
    }
    return NULL;
}


// Add an empty change to the running transaction, at the front of its chain
static struct change *new_change(struct disk *d, uint32_t blockno) {
    uint32_t bucket = blockno % DISK_BUCKETS;
    d->next_change[d->nchanges] = d->first_change[bucket];
    d->first_change[bucket] = d->nchanges + 1;
    struct change *c = &d->changes[d->nchanges++];
    c->blockno = blockno;
    return c;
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
static int add_change(
    struct disk *d,
    uint32_t blockno,
    const void *buf,
    int in_place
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
        c = new_change(d, blockno);
    }
    memcpy(c->data, buf, FS_BLOCK_SIZE);
    c->in_place = in_place;
    return 0;
}


int disk_write(struct disk *d, uint32_t blockno, const void *buf) {
    return add_change(d, blockno, buf, 0);
}


// For the contents of files: not protected by the journal, but only written once
int disk_write_in_place(struct disk *d, uint32_t blockno, const void *buf) {
    return add_change(d, blockno, buf, 1);
}


// Add a block to a checksum. Like FNV-1a, but 8 bytes at a time. The last step lets the upper
// half have a say in the lower one: a multiplication only carries upwards
static uint64_t add_checksum(uint64_t sum, const void *block) {
    const char *p = block;
    for (int i = 0; i < FS_BLOCK_SIZE; i += 8) {
        uint64_t word;
        memcpy(&word, p + i, 8);
        sum = (sum ^ word) * 1099511628211u;
        sum ^= sum >> 32;
    }
    return sum;
}


// Look for a complete transaction in the journal, the 'nblocks' blocks from 'start'. If there's
// one, take its blocks as changes: the caller decides whether to write them, with disk_flush.
// Returns how many there are. Anything that doesn't fit together isn't an error, but a
// transaction that never got as far as its commit block
int disk_recover(struct disk *d, uint32_t start, uint32_t nblocks) {
    struct journal_block first, last;
    int ret = disk_read(d, start, &first);
    if (ret < 0)
        return ret;
    if (first.magic != JOURNAL_DESCRIPTOR || first.count > DISK_MAX_CHANGES
        || first.count > nblocks - 2)
        return 0;
    ret = disk_read(d, start + 1 + first.count, &last);
    if (ret < 0)
        return ret;
    if (last.magic != JOURNAL_COMMIT || last.sequence != first.sequence
        || last.count != first.count)
        return 0;

    // Are these the blocks that the commit block is about?
    char block[FS_BLOCK_SIZE];
    uint64_t sum = add_checksum(FNV_START, &first);
    for (uint32_t i = 0; i < first.count; i++) {
        ret = disk_read(d, start + 1 + i, block);
        if (ret < 0)
            return ret;
        sum = add_checksum(sum, block);
    }
    if ((uint32_t)sum != last.checksum)
        return 0;

    for (uint32_t i = 0; i < first.count; i++) {
        ret = disk_read(d, start + 1 + i, block);
        if (ret == 0)
            ret = disk_write(d, first.blocknos[i], block);
        if (ret < 0)
            return ret;
    }
    return first.count;
}


// Forget the transaction in the journal, but not its number
int disk_clear_journal(struct disk *d, uint32_t start) {
    struct journal_block first;
    int ret = disk_read(d, start, &first);
    if (ret < 0 || first.magic != JOURNAL_DESCRIPTOR)
        return ret;
    first.count = 0;
    return disk_write(d, start, &first);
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


// Write one group of the running transaction's blocks to where they belong. Blocks that
// follow each other, there and in the transaction, are written together
static int write_changes(struct disk *d, int in_place) {
    struct iovec iov[MAX_IOV];
    uint32_t start = 0;     // where the collected blocks go
    uint32_t n = 0;         // and how many there are
    int ret = 0;
    for (uint32_t i = 0; i < d->nchanges && ret == 0; i++) {
        struct change *c = &d->changes[i];
        if (c->in_place != in_place)
            continue;
        if (n == MAX_IOV || (n > 0 && c->blockno != start + n)) {
            ret = raw_write(d, start, iov, n);
            n = 0;
        }
        if (n == 0)
            start = c->blockno;
        iov[n++].iov_base = c->data;
        struct cache_entry *e = slot(d, c->blockno);
        e->blockno = c->blockno;
        e->valid = 1;
        memcpy(e->data, c->data, FS_BLOCK_SIZE);
    }
    if (ret == 0 && n > 0)
        ret = raw_write(d, start, iov, n);
    return ret;
}


// Write the running transaction to the journal. When this returns, it's safe
static int write_journal(struct disk *d) {
    struct journal_block jb = {.magic = JOURNAL_DESCRIPTOR, .sequence = d->sequence};
    struct iovec iov[MAX_IOV];
    iov[0].iov_base = &jb;
    for (uint32_t i = 0; i < d->nchanges; i++) {
        if (d->changes[i].in_place)
            continue;
        jb.blocknos[jb.count++] = d->changes[i].blockno;
        iov[jb.count].iov_base = d->changes[i].data;
    }

    // 1. What we're going to do
    uint64_t sum = FNV_START;
    for (uint32_t i = 0; i <= jb.count; i++)
        sum = add_checksum(sum, iov[i].iov_base);
    int ret = raw_write(d, d->journal_start, iov, jb.count + 1);
    if (ret == 0)
        ret = raw_sync(d);
    if (ret < 0)
        return ret;

    // 2. One block that says that all of the above is there
    struct journal_block last = {
        .magic = JOURNAL_COMMIT, .sequence = d->sequence, .count = jb.count, .checksum = sum
    };
    iov[0].iov_base = &last;
    ret = raw_write(d, d->journal_start + 1 + jb.count, iov, 1);
    return ret < 0 ? ret : raw_sync(d);
}


// End the running transaction: put all its changes on the disk. With a journal, either all
// of them survive a crash, or none. Except for the blocks written in place: those come first,
// so the first fsync in write_journal is for them too
int disk_flush(struct disk *d) {
    if (d->nchanges == 0)
        return 0;
    int ret = write_changes(d, 1);
    if (ret == 0 && d->journal_blocks > 0)
        ret = write_journal(d);

    // 3. Now do it: every block goes where it belongs
    if (ret == 0)
        ret = write_changes(d, 0);
    if (ret == 0)
        ret = raw_sync(d);
    if (ret < 0)
        return ret;
    d->nchanges = 0;
    memset(d->first_change, 0, sizeof(d->first_change));
    d->sequence++;
    return 0;
}
