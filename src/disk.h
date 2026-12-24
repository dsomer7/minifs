#ifndef MINIFS_DISK_H
#define MINIFS_DISK_H

#include <stdint.h>

#define FS_BLOCK_SIZE       4096
#define DISK_CACHE_BLOCKS   1024    // 4 MiB of cache
#define DISK_MAX_CHANGES    1000    // blocks in one transaction
#define DISK_BUCKETS        1024    // of the hash table that finds them
#define JOURNAL_DESCRIPTOR  0x4C4E524A  // "JRNL"
#define JOURNAL_COMMIT      0x454E4F44  // "DONE"


// A copy of one block of the image, kept in memory. It's the same as on the disk
struct cache_entry {
    uint32_t blockno;
    int valid;  // 1 if this entry holds a block at all
    char data[FS_BLOCK_SIZE];
};


// A changed block that isn't on the disk yet
struct change {
    uint32_t blockno;
    int in_place;   // 1: don't put it in the journal, only make sure it's written before the commit
    char data[FS_BLOCK_SIZE];
};


struct journal_block {
    uint32_t magic;         // JOURNAL_DESCRIPTOR for the first, JOURNAL_COMMIT for the last
    uint32_t sequence;      // the number of the transaction: the same in both
    uint32_t count;
    uint32_t checksum;      // of the descriptor and the data: only in the commit block
    uint32_t blocknos[FS_BLOCK_SIZE / 4 - 4];   // only in the descriptor
};
_Static_assert(sizeof(struct journal_block) == FS_BLOCK_SIZE, "a journal block must fill a block");
_Static_assert(DISK_MAX_CHANGES <= FS_BLOCK_SIZE / 4 - 4, "a descriptor must have room for all changes");


// A disk image: a file that we only ever read and write in whole blocks
struct disk {
    int fd;
    uint32_t nblocks;  // the size of the image, in blocks
    struct cache_entry *cache;  // DISK_CACHE_BLOCKS entries
    // The running transaction: everything that was changed since the last disk_flush
    struct change *changes;
    uint32_t nchanges, max_changes;
    // To find a change by its block number: chains of changes, one chain for every bucket
    uint16_t first_change[DISK_BUCKETS];    // the index of the first in the chain, plus 1. 0: none
    uint16_t next_change[DISK_MAX_CHANGES]; // the same, for the one after change i
    // Where the journal is. 0 blocks: there's none, and disk_flush writes in place right away
    uint32_t journal_start, journal_blocks;
    uint32_t sequence;          // the number of the running transaction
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
int disk_write_in_place(struct disk *d, uint32_t blockno, const void *buf);
int disk_flush(struct disk *d);
int disk_recover(struct disk *d, uint32_t start, uint32_t nblocks);
int disk_clear_journal(struct disk *d, uint32_t start);
int disk_use_journal(struct disk *d, uint32_t start, uint32_t nblocks);

#endif
