#include "fs.h"

#include <errno.h>
#include <limits.h>
#include <linux/fs.h>   // RENAME_NOREPLACE and RENAME_EXCHANGE
#include <stddef.h>     // offsetof
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static struct fs_time now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (struct fs_time){.sec = ts.tv_sec, .nsec = ts.tv_nsec};
}


// ---------- Bitmaps: bit n of a bitmap says wether thing n is in use ----------

// Set bit 'n' of the bitmap that starts at block 'start' to 'value'
static int bitmap_set(
    struct disk *d, 
    uint32_t start, 
    uint32_t n, 
    int value
) {
    uint8_t block[FS_BLOCK_SIZE];
    uint32_t b = start + n / FS_BITS_PER_BLOCK;
    uint32_t i = n % FS_BITS_PER_BLOCK;
    int ret = disk_read(d, b, block);
    if (ret < 0)
        return ret;
    if (value)
        block[i / 8] |= 1 << (i % 8);
    else
        block[i / 8] &= ~(1 << (i % 8));
    return disk_write(d, b, block);
}


// Find a 0 among the first 'nbits' bits of the bitmap that starts at
// block 'start', set it to 1, and return its number
static int bitmap_alloc(
    struct disk *d, 
    uint32_t start, 
    uint32_t nbits
) {
    uint8_t block[FS_BLOCK_SIZE];
    for (uint32_t b = 0; b * FS_BITS_PER_BLOCK < nbits; b++) {
        int ret = disk_read(d, start + b, block);
        if (ret < 0)
            return ret;
        for (uint32_t i = 0; i < FS_BLOCK_SIZE; i++) {
            if (block[i] == 0xFF)
                continue;   // all eight in use: next byte
            int bit = 0;
            while (block[i] & (1 << bit))
                bit++;
            uint32_t n = b * FS_BITS_PER_BLOCK + i * 8 + bit;
            if (n >= nbits)
                return -ENOSPC;
            block[i] |= 1 << bit;
            ret = disk_write(d, start + b, block);
            return ret < 0 ? ret : (int)n;
        }
    }
    return -ENOSPC;
}


// ---------- Inodes and blocks ----------

// Inode 'ino' is entry 'ino' of the inode table: in block inode_table + ino / 32,
// at byte (ino % 32) * 128 of that block
static int read_inode(
    struct fs *fs, 
    uint32_t ino, 
    struct inode *in
) {
    if (ino >= fs->sb.ninodes)
        return -EIO;
    char block[FS_BLOCK_SIZE];
    uint32_t b = fs->sb.inode_table + ino / FS_INODES_PER_BLOCK;
    int ret = disk_read(fs->disk, b, block);
    if (ret < 0)
        return ret;
    memcpy(in, block + ino % FS_INODES_PER_BLOCK * FS_INODE_SIZE, FS_INODE_SIZE);
    return 0;
}


static int write_inode(
    struct fs *fs, 
    uint32_t ino, 
    const struct inode *in
) {
    if (ino >= fs->sb.ninodes)
        return -EIO;
    char block[FS_BLOCK_SIZE];
    uint32_t b = fs->sb.inode_table + ino / FS_INODES_PER_BLOCK;
    int ret = disk_read(fs->disk, b, block);
    if (ret < 0)
        return ret;
    memcpy(block + ino % FS_INODES_PER_BLOCK * FS_INODE_SIZE, in, FS_INODE_SIZE);
    return disk_write(fs->disk, b, block);
}


static void init_inode(struct inode *in, uint32_t mode, struct owner who) {
    struct fs_time t = now();
    *in = (struct inode){
        .mode = mode,
        .nlink = S_ISDIR(mode) ? 2 : 1,
        .uid = who.uid,
        .gid = who.gid,
        .atime = t,
        .mtime = t,
        .ctime = t,
    };
}


// Take a free inode from the inode bitmap, write a new inode there, and return its number
static int alloc_inode(struct fs *fs, uint32_t mode, struct owner who) {
    int ino = bitmap_alloc(fs->disk, fs->sb.inode_bitmap, fs->sb.ninodes);
    if (ino < 0)
        return ino;
    fs->sb.free_inodes--;
    struct inode in;
    init_inode(&in, mode, who);
    int ret = write_inode(fs, ino, &in);
    if (ret < 0) {
        bitmap_set(fs->disk, fs->sb.inode_bitmap, ino, 0);
        fs->sb.free_inodes++;
        return ret;
    }
    return ino;
}


static int resize(
    struct fs *fs, 
    struct inode *in, 
    uint64_t size
);



// Give back an inode's blocks, zero it on disk, and clear its bit.
// Like free_block, it ignores errors: the worst case is lost space
static void free_inode(struct fs *fs, uint32_t ino) {
    struct inode in;
    if (read_inode(fs, ino, &in) == 0)
        resize(fs, &in, 0);
    memset(&in, 0, sizeof(in));
    write_inode(fs, ino, &in);
    bitmap_set(fs->disk, fs->sb.inode_bitmap, ino, 0);
    fs->sb.free_inodes++;
}


// Take a free block from the block bitmap, zero it, return its number
static int alloc_block(struct fs *fs) {
    static const char zeros[FS_BLOCK_SIZE];
    int b = bitmap_alloc(fs->disk, fs->sb.block_bitmap, fs->sb.nblocks);
    if (b < 0)
        return b;
    fs->sb.free_blocks--;
    int ret = disk_write(fs->disk, b, zeros);
    return ret < 0 ? ret : b;
}


// If the bitmap can't be written, the block stays marked as used:
// lost space, but nothing breaks. So errors are ignored
static void free_block(struct fs *fs, uint32_t b) {
    bitmap_set(fs->disk, fs->sb.block_bitmap, b, 0);
    fs->sb.free_blocks++;
    if (b < fs->sb.nblocks)
        fs->freed[b / 8] |= 1 << (b % 8);
}


static int dir_add(struct fs *fs, uint32_t dir, const char *name, uint32_t ino);


// Write the in-memory copy of the superblock to block 0
static int write_super(struct fs *fs) {
    char block[FS_BLOCK_SIZE];
    memset(block, 0, sizeof(block));
    memcpy(block, &fs->sb, sizeof(fs->sb));
    return disk_write(fs->disk, 0, block);
}


// Where everything goes on an image of 'n' blocks. It depends on nothing else
static struct fs_super plan_layout(uint32_t n) {
    uint32_t ninodes = n / 4;   // one inode per 16 KiB, like ext4
    ninodes = (ninodes + FS_INODES_PER_BLOCK - 1) / FS_INODES_PER_BLOCK * FS_INODES_PER_BLOCK;
    if (ninodes > FS_BITS_PER_BLOCK)
        ninodes = FS_BITS_PER_BLOCK;    // what one bitmap block can track

    struct fs_super sb = {
        .magic = FS_MAGIC,
        .version = FS_VERSION,
        .block_size = FS_BLOCK_SIZE,
        .nblocks = n,
        .ninodes = ninodes,
        .inode_bitmap = 1,
        .block_bitmap = 2,
    };
    sb.inode_table = sb.block_bitmap + (n + FS_BITS_PER_BLOCK - 1) / FS_BITS_PER_BLOCK;
    sb.journal = sb.inode_table + ninodes / FS_INODES_PER_BLOCK;
    uint32_t journal_blocks = n / 64;
    if (journal_blocks < FS_MIN_JOURNAL)
        journal_blocks = FS_MIN_JOURNAL;
    if (journal_blocks > FS_MAX_JOURNAL)
        journal_blocks = FS_MAX_JOURNAL;
    sb.data_start = sb.journal + journal_blocks;
    return sb;
}


// Write an empty filesystem onto 'disk': plan the layout, zero the
// bitmaps and the inode table, and write the superblock.
int fs_format(struct disk *disk, struct fs_super *sb) {
    uint32_t n = disk->nblocks;
    *sb = plan_layout(n);
    if (sb->data_start >= n)
        return -ENOSPC; // not even one data block
    if (sb->inode_table - sb->block_bitmap > FS_MAX_JOURNAL / 2)
        return -EFBIG;  // deleting a file could change more bitmap blocks than fit in the journal
    sb->free_blocks = n - sb->data_start;
    sb->free_inodes = sb->ninodes - 2;  // inodes 0 and 1 are taken
    sb->state = FS_CLEAN;
    
    char block[FS_BLOCK_SIZE];
    memset(block, 0, sizeof(block));
    for (uint32_t b = 1; b < sb->data_start; b++) {
        int ret = disk_write(disk, b, block);
        if (ret < 0)
            return ret;
    }
    // Taken from the start: inodes 0 (never used) and 1 (the root), and
    // the blocks of superblock, the bitmaps and the inode table.
    int ret = 0;
    for (uint32_t ino = 0; ino <= FS_ROOT_INO && ret == 0; ino++)
        ret = bitmap_set(disk, sb->inode_bitmap, ino, 1);
    for (uint32_t b = 0; b < sb->data_start && ret == 0; b++)
        ret = bitmap_set(disk, sb->block_bitmap, b, 1);
    if (ret < 0)
        return ret;

    // The root directory, with its "." and ".." the root is its own parent.
    // The functions that do this need a struct fs.
    struct fs fs = {.disk = disk, .sb = *sb};
    struct inode root;
    init_inode(&root, S_IFDIR | 0755, (struct owner){getuid(), getgid()});
    ret = write_inode(&fs, FS_ROOT_INO, &root);
    if (ret == 0)
        ret = dir_add(&fs, FS_ROOT_INO, ".", FS_ROOT_INO);
    if (ret == 0)
        ret = dir_add(&fs, FS_ROOT_INO, "..", FS_ROOT_INO);
    // Last, the superblock, now that the root's block has been counted
    *sb = fs.sb;
    if (ret == 0)
        ret = write_super(&fs);
    if (ret == 0)
        ret = disk_flush(disk);
    return ret;
}


// Read the superblock, and check that it's one we can work with
int fs_read_super(struct disk *disk, struct fs_super *sb) {
    char block[FS_BLOCK_SIZE];
    int ret = disk_read(disk, 0, block);
    if (ret < 0)
        return ret;
    memcpy(sb, block, sizeof(*sb));
    if (sb->magic != FS_MAGIC)
        return -EMEDIUMTYPE;
    if (sb->version != FS_VERSION || sb->block_size != FS_BLOCK_SIZE
        || sb->nblocks > disk->nblocks)
        return -EINVAL;
    // Everything up to data_start must be where mkfs would put it
    struct fs_super plan = plan_layout(sb->nblocks);
    if (memcmp(sb, &plan, offsetof(struct fs_super, free_blocks)) != 0
        || sb->journal != plan.journal || sb->data_start >= sb->nblocks)
        return -EINVAL;
    return 0;
}


// If the last mount was interrupted, take what it had committed from the journal, as changes
// that aren't on the disk yet. Returns how many blocks that is
int fs_recover(struct disk *disk, struct fs_super *sb) {
    if (sb->state == FS_CLEAN)
        return 0;
    int n = disk_recover(disk, sb->journal, sb->data_start - sb->journal);
    if (n <= 0)
        return n;
    int ret = fs_read_super(disk, sb);  // the superblock is one of them
    return ret < 0 ? ret : n;
}


int fs_mount(struct fs *fs, struct disk *disk) {
    memset(fs, 0, sizeof(*fs));
    int ret = fs_read_super(disk, &fs->sb);
    if (ret < 0)
        return ret;
    // Remember whether the last mount ended cleanly
    fs->unclean = fs->sb.state != FS_CLEAN;
    fs->recovered = fs_recover(disk, &fs->sb);
    if (fs->recovered < 0)
        return fs->recovered;
    ret = disk_flush(disk);
    if (ret < 0)
        return ret;
    fs->open_count = calloc(fs->sb.ninodes, sizeof(*fs->open_count));
    fs->freed = calloc(fs->sb.nblocks / 8 + 1, 1);
    if (fs->open_count == NULL || fs->freed == NULL)
        return -ENOMEM;
    fs->disk = disk;
    return disk_use_journal(disk, fs->sb.journal, fs->sb.data_start - fs->sb.journal);
}


// Commit the running transaction, with free counts that match
int fs_sync(struct fs *fs) {
    if (fs->disk->nchanges == 0)
        return 0;
    int ret = write_super(fs);
    if (ret == 0)
        ret = disk_flush(fs->disk);
    if (ret == 0)
        memset(fs->freed, 0, fs->sb.nblocks / 8 + 1);
    return ret;
}


// An operation is complete. Only now, between two operations, may a transaction end.
// If there might not be enough room for the next one, end it
int fs_end_op(struct fs *fs) {
    uint32_t largest = FS_MAX_OP + fs->sb.inode_table - fs->sb.block_bitmap;
    if (fs->disk->nchanges + largest <= fs->disk->max_changes)
        return 0;
    return fs_sync(fs);
}


// Mark the image as mounted, on the disk itself, not just in the cache.
// Only call this once the mount has succeeded
int fs_mark_mounted(struct fs *fs) {
    fs->sb.state = FS_MOUNTED;
    int ret = write_super(fs);
    return ret < 0 ? ret : fs_sync(fs);
}


// The opposite of fs_mount: everything onto the disk, together with the clean flag
void fs_destroy(struct fs *fs) {
    // Files still open: nobody will release them now. Free the ones without a name
    for (uint32_t ino = 0; ino < fs->sb.ninodes; ino++) {
        if (fs->open_count[ino] > 0) {
            fs->open_count[ino] = 1;
            fs_release(fs, ino);
            fs_end_op(fs);
        }
    }
    free(fs->open_count);
    fs->open_count = NULL;

    fs->sb.state = FS_CLEAN;
    if (write_super(fs) == 0)
        fs_sync(fs);
    free(fs->freed);
    fs->freed = NULL;
}


// Numbers for df, straight from the superblock
int fs_statfs(struct fs *fs, struct statvfs *sv) {
    memset(sv, 0, sizeof(*sv));
    sv->f_bsize = FS_BLOCK_SIZE;
    sv->f_frsize = FS_BLOCK_SIZE;
    sv->f_blocks = fs->sb.nblocks;
    sv->f_bfree = fs->sb.free_blocks;
    sv->f_bavail = fs->sb.free_blocks;
    sv->f_files = fs->sb.ninodes - FS_ROOT_INO;
    sv->f_ffree = fs->sb.free_inodes;
    sv->f_favail = fs->sb.free_inodes;
    sv->f_namemax = FS_NAME_MAX;
    return 0;
}


// ---------- Which block holds what: direct, indirect, double indirect ----------

// The block number in *ptr. If it's 0, a hole, and 'alloc' is set, put a new block there first.
// Returns 0 for a hole
static int follow(
    struct fs *fs,
    struct inode *in,
    uint32_t *ptr,
    int alloc
) {
    if (*ptr == 0 && alloc) {
        int b = alloc_block(fs);
        if (b < 0)
            return b;
        *ptr = b;
        in->blocks++;
    }
    return *ptr;
}


// The same for entry 'i' of pointer block 'b'
static int follow_entry(
    struct fs *fs,
    struct inode *in,
    uint32_t b,
    uint32_t i,
    int alloc
) {
    uint32_t ptrs[FS_PTRS_PER_BLOCK];
    int ret = disk_read(fs->disk, b, ptrs);
    if (ret < 0)
        return ret;
    uint32_t old = ptrs[i];
    int next = follow(fs, in, &ptrs[i], alloc);
    if (next > 0 && ptrs[i] != old) {
        ret = disk_write(fs->disk, b, ptrs);
        if (ret < 0)
            return ret;
    }
    return next;
}


// The number of the block that holds block 'n' of a file's data, or 0 if that's a hole.
// With 'alloc', fill the hole: the caller must write the inode back afterwards
static int get_block(
    struct fs *fs,
    struct inode *in,
    uint32_t n,
    int alloc
) {
    if (n < FS_NDIRECT)
        return follow(fs, in, &in->direct[n], alloc);

    n -= FS_NDIRECT;
    if (n < FS_PTRS_PER_BLOCK) {
        int b = follow(fs, in, &in->indirect, alloc);
        if (b > 0)
            b = follow_entry(fs, in, b, n, alloc);
        return b;
    }

    n -= FS_PTRS_PER_BLOCK;
    int b = follow(fs, in, &in->double_indirect, alloc);
    if (b > 0)
        b = follow_entry(fs, in, b, n / FS_PTRS_PER_BLOCK, alloc);
    if (b > 0)
        b = follow_entry(fs, in, b, n % FS_PTRS_PER_BLOCK, alloc);
    return b;
}


// Free what hangs off *ptr, except its first 'keep' data blocks. 'depth' says what *ptr is:
// 0 for a data block, 1 for a block of pointers to data, 2 for a block of pointers to those.
// A pointer block goes too when nothing below it is kept
static int free_tree(
    struct fs *fs,
    struct inode *in,
    uint32_t *ptr,
    int depth,
    uint32_t keep
) {
    if (*ptr == 0)
        return 0;   // a hole: nothing to free
    if (depth > 0) {
        uint32_t ptrs[FS_PTRS_PER_BLOCK];
        int ret = disk_read(fs->disk, *ptr, ptrs);
        if (ret < 0)
            return ret;
        uint32_t span = depth == 1 ? 1 : FS_PTRS_PER_BLOCK;     // data blocks per entry
        for (uint32_t i = keep / span; i < FS_PTRS_PER_BLOCK; i++) {
            ret = free_tree(fs, in, &ptrs[i], depth - 1, i == keep / span ? keep % span : 0);
            if (ret < 0)
                return ret;
        }
        if (keep > 0)
            return disk_write(fs->disk, *ptr, ptrs);
    }
    if (keep == 0) {
        free_block(fs, *ptr);
        *ptr = 0;
        in->blocks--;
    }
    return 0;
}


// Free all of a file's blocks except those that hold its first 'keep' data blocks
static int free_blocks_after(struct fs *fs, struct inode *in, uint32_t keep) {
    for (uint32_t i = keep; i < FS_NDIRECT; i++)
        free_tree(fs, in, &in->direct[i], 0, 0);

    keep = keep > FS_NDIRECT ? keep - FS_NDIRECT : 0;
    int ret = free_tree(fs, in, &in->indirect, 1, keep);
    if (ret < 0)
        return ret;

    keep = keep > FS_PTRS_PER_BLOCK ? keep - FS_PTRS_PER_BLOCK : 0;
    return free_tree(fs, in, &in->double_indirect, 2, keep);
}


// How many blocks it takes to hold 'size' bytes
static uint32_t blocks_for(uint64_t size) {
    return (size + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE;
}


// Grow or shrink an inode's data to exactly 'size' bytes. Growing leaves a hole
static int resize(
    struct fs *fs,
    struct inode *in,
    uint64_t size
) {
    if (size > FS_MAX_FILE_SIZE)
        return -EFBIG;

    // Shrinking into the middle of a block: zero the rest of that block,
    // so that growing the file again later shows zeros, not old data
    if (size < in->size && size % FS_BLOCK_SIZE != 0) {
        int b = get_block(fs, in, size / FS_BLOCK_SIZE, 0);
        if (b < 0)
            return b;
        if (b > 0) {
            char block[FS_BLOCK_SIZE];
            int ret = disk_read(fs->disk, b, block);
            if (ret < 0)
                return ret;
            memset(block + size % FS_BLOCK_SIZE, 0, FS_BLOCK_SIZE - size % FS_BLOCK_SIZE);
            ret = disk_write(fs->disk, b, block);
            if (ret < 0)
                return ret;
        }
    }

    if (size < in->size) {
        int ret = free_blocks_after(fs, in, blocks_for(size));
        if (ret < 0)
            return ret;
    }
    in->size = size;
    return 0;
}


int fs_read(
    struct fs *fs, 
    uint32_t ino, 
    void *buf, 
    size_t size, 
    off_t offset
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if ((uint64_t)offset >= in.size)
        return 0;
    if (offset + size > in.size)
        size = in.size - offset;

    char block[FS_BLOCK_SIZE];
    size_t done = 0;
    while (done < size) {
        uint64_t pos = offset + done;
        size_t start = pos % FS_BLOCK_SIZE;
        size_t n = FS_BLOCK_SIZE - start;
        if (n > size - done)
            n = size - done;
        int b = get_block(fs, &in, pos / FS_BLOCK_SIZE, 0);
        if (b < 0)
            return b;
        if (b == 0) {   // a hole reads as zeros
            memset((char *)buf + done, 0, n);
        } else {
            ret = disk_read(fs->disk, b, block);
            if (ret < 0)
                return ret;
            memcpy((char *)buf + done, block + start, n);
        }
        done += n;
    }
    return size;
}


// 1 if time 'a' is later than time 'b'
static int is_later(struct fs_time a, struct fs_time b) {
    return a.sec > b.sec || (a.sec == b.sec && a.nsec > b.nsec);
}


// Somebody read the contents of inode 'ino': update its access time, if fs->atime says so
int fs_accessed(struct fs *fs, uint32_t ino) {
    if (fs->atime == ATIME_NEVER)
        return 0;
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    struct fs_time t = now();
    if (fs->atime == ATIME_RELATIVE
        && is_later(in.atime, in.mtime) && is_later(in.atime, in.ctime)
        && t.sec - in.atime.sec < 24 * 60 * 60)
        return 0;   // it already says "read since the last change", and that's recent enough
    in.atime = t;
    return write_inode(fs, ino, &in);
}


// Write block 'b' of the contents of inode 'in'
static int write_contents(struct fs *fs, const struct inode *in, uint32_t b, const void *block) {
    if (!fs->ordered || !S_ISREG(in->mode) || b >= fs->sb.nblocks)
        return disk_write(fs->disk, b, block);
    // A block that was freed in this transaction still belongs to its old file, if we crash
    // before the commit: it must not be touched until then
    if (fs->freed[b / 8] >> (b % 8) & 1)
        return disk_write(fs->disk, b, block);
    return disk_write_in_place(fs->disk, b, block);
}


int fs_write(
    struct fs *fs,
    uint32_t ino,
    const void *buf,
    size_t size,
    off_t offset
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (offset + size > FS_MAX_FILE_SIZE)
        return -EFBIG;

    char block[FS_BLOCK_SIZE];
    size_t done = 0;
    while (done < size) {
        uint64_t pos = offset + done;
        size_t start = pos % FS_BLOCK_SIZE;
        size_t n = FS_BLOCK_SIZE - start;
        if (n > size - done)
            n = size - done;
        int b = get_block(fs, &in, pos / FS_BLOCK_SIZE, 1);
        ret = b < 0 ? b : 0;
        if (ret == 0 && n < FS_BLOCK_SIZE)  // part of the block: read it first
            ret = disk_read(fs->disk, b, block);
        if (ret == 0) {
            memcpy(block + start, (const char *)buf + done, n);
            ret = write_contents(fs, &in, b, block);
        }
        if (ret < 0)
            break;
        done += n;
    }

    if (done > 0) {
        if (offset + done > in.size)
            in.size = offset + done;
        in.mtime = in.ctime = now();
    }
    if (ret < 0)    // stopped early: give back any block past the end that holds no data
        free_blocks_after(fs, &in, blocks_for(in.size));
    int err = write_inode(fs, ino, &in);
    if (err < 0)
        return err;
    return done > 0 ? (int)done : ret;
}


int fs_truncate(
    struct fs *fs, 
    uint32_t ino, 
    uint64_t size
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    ret = resize(fs, &in, size);
    if (ret < 0)
        return ret;
    in.mtime = in.ctime = now();
    return write_inode(fs, ino, &in);
}


// Change the permission bits, and leave the file type alone
int fs_chmod(struct fs *fs, uint32_t ino, uint32_t mode) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    in.mode = (in.mode & S_IFMT) | (mode & 07777);
    in.ctime = now();
    return write_inode(fs, ino, &in);
}


// Change the owner and the group. Like chown(2): -1 means "leave it as it is"
int fs_chown(
    struct fs *fs,
    uint32_t ino,
    uint32_t uid,
    uint32_t gid
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (uid != (uint32_t)-1)
        in.uid = uid;
    if (gid != (uint32_t)-1)
        in.gid = gid;
    in.ctime = now();
    return write_inode(fs, ino, &in);
}

// Set the access and modification times. Like utimensat(2): tv == NULL
// means "now" for both, and each one can be UTIME_NOW or UTIME_OMIT
int fs_set_times(
    struct fs *fs, 
    uint32_t ino, 
    const struct timespec tv[2]
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    struct fs_time t = now();
    struct fs_time *times[2] = {&in.atime, &in.mtime};

    for (int i = 0; i < 2; i++) {
        if (tv == NULL || tv[i].tv_nsec == UTIME_NOW)
            *times[i] = t;
        else if (tv[i].tv_nsec != UTIME_OMIT)
            *times[i] = (struct fs_time){.sec = tv[i].tv_sec, .nsec = tv[i].tv_nsec};
    }
    in.ctime = t;
    return write_inode(fs, ino, &in);
}


// ---------- Directories: blocks of FS_DIRENTS_PER_BLOCK entries ----------

// The inode number that 'name' has in directory 'dir', or -ENOENT
static int dir_find(
    struct fs *fs, 
    uint32_t dir, 
    const char *name
) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    int n;
    for (off_t off = 0; (n = fs_read(fs, dir, des, FS_BLOCK_SIZE, off)) > 0; off += FS_BLOCK_SIZE) {
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino != 0 && strcmp(des[i].name, name) == 0)
                return des[i].ino;
        }
    }
    return n < 0 ? n : -ENOENT;
}


// Add the entry 'name' -> 'ino' to directory 'dir': in the first unused slot, or in a new block at the end if every block is full
static int dir_add(
    struct fs *fs, 
    uint32_t dir, 
    const char *name, 
    uint32_t ino
) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    for (off_t off = 0;; off += FS_BLOCK_SIZE) {
        int n = fs_read(fs, dir, des, FS_BLOCK_SIZE, off);
        if (n < 0)
            return n;
        if (n == 0)     // past the end: a new, empty block
            memset(des, 0, sizeof(des));
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino == 0) {
                memset(&des[i], 0, sizeof(des[i]));
                des[i].ino = ino;
                strcpy(des[i].name, name);
                int ret = fs_write(fs, dir, des, FS_BLOCK_SIZE, off);
                return ret < 0 ? ret : 0;
            }
        }
    }
}


// Make the entry 'name' of directory 'dir' point to 'ino' instead. With 'ino' 0, remove it:
// that leaves an unused slot
static int dir_set(
    struct fs *fs,
    uint32_t dir,
    const char *name,
    uint32_t ino
) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    int n;
    for (off_t off = 0; (n = fs_read(fs, dir, des, FS_BLOCK_SIZE, off)) > 0; off += FS_BLOCK_SIZE) {
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino != 0 && strcmp(des[i].name, name) == 0) {
                if (ino == 0)
                    memset(&des[i], 0, sizeof(des[i]));
                des[i].ino = ino;
                int ret = fs_write(fs, dir, des, FS_BLOCK_SIZE, off);
                return ret < 0 ? ret : 0;
            }
        }
    }
    return n < 0 ? n : -ENOENT;
}


static int dir_remove(struct fs *fs, uint32_t dir, const char *name) {
    return dir_set(fs, dir, name, 0);
}


// Make the ".." of directory 'dir' point to 'parent'. It's always the second entry of the
// first block. This doesn't change the directory's times: its contents are still the same
static int set_dotdot(struct fs *fs, uint32_t dir, uint32_t parent) {
    struct inode in;
    int ret = read_inode(fs, dir, &in);
    if (ret < 0)
        return ret;
    int b = get_block(fs, &in, 0, 0);
    if (b <= 0)
        return b < 0 ? b : -EIO;
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    ret = disk_read(fs->disk, b, des);
    if (ret < 0)
        return ret;
    if (strcmp(des[1].name, "..") != 0)
        return -EIO;
    des[1].ino = parent;
    return disk_write(fs->disk, b, des);
}


// 1 if directory 'dir' holds nothing but "." and "..", 0 if holds more
static int dir_is_empty(struct fs *fs, uint32_t dir) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    int n;
    for (off_t off = 0; (n = fs_read(fs, dir, des, FS_BLOCK_SIZE, off)) > 0; off += FS_BLOCK_SIZE) {
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino != 0 && strcmp(des[i].name, ".") != 0 && strcmp(des[i].name, "..") != 0)
                return 0;
        }
    }
    return n < 0 ? n : 1;
}


// Walk a path like "/docs/notes.txt" from the root, one name at a time
int fs_lookup(struct fs *fs, const char *path) {
    int ino = FS_ROOT_INO;
    char name[FS_NAME_MAX + 1];

    for (;;) {
        while (*path == '/')
            path++;
        if (*path == '\0')
            return ino;

        size_t len = strcspn(path, "/");
        if (len > FS_NAME_MAX)
            return -ENAMETOOLONG;
        struct inode in;
        int ret = read_inode(fs, ino, &in);
        if (ret < 0)
            return ret;
        if (!S_ISDIR(in.mode))
            return -ENOTDIR;
        memcpy(name, path, len);
        name[len] = '\0';

        ino = dir_find(fs, ino, name);
        if (ino < 0)
            return ino;
        path += len;
    }
}


// Split "/a/b/c" into the directory "/a/b" (returned as an inode number) and the last name "c" (copied into 'name')
static int lookup_parent(
    struct fs *fs, 
    const char *path,
    char name[FS_NAME_MAX + 1]
) {
    const char *slash = strrchr(path, '/');
    size_t len = strlen(slash + 1);
    if (len > FS_NAME_MAX)
        return -ENAMETOOLONG;
    memcpy(name, slash + 1, len + 1);

    char parent[PATH_MAX];
    size_t plen = slash - path;
    memcpy(parent, path, plen);
    parent[plen] = '\0';

    int dir = fs_lookup(fs, parent);
    if (dir < 0)
        return dir;
    struct inode in;
    int ret = read_inode(fs, dir, &in);
    if (ret < 0)
        return ret;
    if (!S_ISDIR(in.mode))
        return -ENOTDIR;
    return dir;
}


// Add one to the link count of inode 'ino' (delta 1), or take one away (delta -1)
static int add_link(
    struct fs *fs, 
    uint32_t ino, 
    int delta
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    in.nlink += delta;
    in.ctime = now();
    return write_inode(fs, ino, &in);
}


// Take one name away from inode 'ino'. Without a name, and with nobody who has it open, it's freed
static int drop_link(struct fs *fs, uint32_t ino) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (in.nlink == 1 && fs->open_count[ino] == 0) {
        free_inode(fs, ino);
        return 0;
    }
    return add_link(fs, ino, -1);
}


// Somebody opened inode 'ino': keep it until they're done, even if it's deleted
int fs_open(struct fs *fs, uint32_t ino) {
    if (ino >= fs->sb.ninodes)
        return -EIO;
    fs->open_count[ino]++;
    return 0;
}


// The opposite of fs_open. The last one out frees a file that has no name left.
// Like free_inode, it ignores errors: the worst case is lost space
void fs_release(struct fs *fs, uint32_t ino) {
    fs->open_count[ino]--;
    struct inode in;
    if (fs->open_count[ino] == 0 && read_inode(fs, ino, &in) == 0 && in.nlink == 0)
        free_inode(fs, ino);
}


// Create a new file or directory (depending on 'mode') at 'path'
int fs_create(
    struct fs *fs,
    const char *path,
    uint32_t mode,
    struct owner who
) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    if (dir_find(fs, dir, name) >= 0)
        return -EEXIST;

    // In a directory with the setgid bit, new things get the directory's group,
    // and new directories get the bit too
    struct inode parent;
    int ret = read_inode(fs, dir, &parent);
    if (ret < 0)
        return ret;
    if (parent.mode & S_ISGID) {
        who.gid = parent.gid;
        if (S_ISDIR(mode))
            mode |= S_ISGID;
    }

    int ino = alloc_inode(fs, mode, who);
    if (ino < 0)
        return ino;
    if (S_ISDIR(mode)) {    // a new directory starts with "." and ".."
        ret = dir_add(fs, ino, ".", ino);
        if (ret == 0)
            ret = dir_add(fs, ino, "..", dir);
    }
    if (ret == 0)
        ret = dir_add(fs, dir, name, ino);
    if (ret == 0 && S_ISDIR(mode))
        ret = add_link(fs, dir, 1); // the new directory's ".."
    if (ret < 0) {
        free_inode(fs, ino);    // give the inode back
        return ret;
    }
    return ino;
}


// Give the file at 'from' a second name, 'to'
int fs_link(struct fs *fs, const char *from, const char *to) {
    int ino = fs_lookup(fs, from);
    if (ino < 0)
        return ino;
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (S_ISDIR(in.mode))
        return -EPERM;  // a second way into a directory would make loops possible
    if (in.nlink == FS_LINK_MAX)
        return -EMLINK;

    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, to, name);
    if (dir < 0)
        return dir;
    if (dir_find(fs, dir, name) >= 0)
        return -EEXIST;
    ret = add_link(fs, ino, 1);
    if (ret < 0)
        return ret;
    ret = dir_add(fs, dir, name, ino);
    if (ret < 0)
        add_link(fs, ino, -1);  // no room for the name
    return ret;
}


// Create a symbolic link at 'path': a small file whose data is the path it points to
int fs_symlink(
    struct fs *fs,
    const char *target,
    const char *path,
    struct owner who
) {
    int ino = fs_create(fs, path, S_IFLNK | 0777, who);
    if (ino < 0)
        return ino;
    int ret = fs_write(fs, ino, target, strlen(target), 0);
    if (ret < 0) {
        fs_unlink(fs, path);
        return ret;
    }
    return 0;
}


// Copy the path a symbolic link points to into 'buf', cut to 'size' - 1 bytes and a NUL
int fs_readlink(
    struct fs *fs,
    uint32_t ino,
    char *buf,
    size_t size
) {
    int n = fs_read(fs, ino, buf, size - 1, 0);
    if (n < 0)
        return n;
    buf[n] = '\0';
    return 0;
}


int fs_unlink(struct fs *fs, const char *path) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    int ino = dir_find(fs, dir, name);
    if (ino < 0)
        return ino;
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (S_ISDIR(in.mode))
        return -EISDIR;

    ret = dir_remove(fs, dir, name);
    if (ret < 0)
        return ret;
    return drop_link(fs, ino);
}


int fs_rmdir(struct fs *fs, const char *path) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    int ino = dir_find(fs, dir, name);
    if (ino < 0)
        return ino;
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    if (!S_ISDIR(in.mode))
        return -ENOTDIR;
    ret = dir_is_empty(fs, ino);
    if (ret < 0)
        return ret;
    if (!ret)
        return -ENOTEMPTY;

    ret = dir_remove(fs, dir, name);
    if (ret < 0)
        return ret;
    free_inode(fs, ino);
    return add_link(fs, dir, -1);    // it's ".." is gone
}


// Something about inode 'ino' changed that isn't in the inode itself: its name
static int set_ctime(struct fs *fs, uint32_t ino) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    in.ctime = now();
    return write_inode(fs, ino, &in);
}


// 1 if directory 'dir' is directory 'ino' or lies anywhere below it, 0 if not.
// Follows ".." up to the root
static int is_inside(struct fs *fs, uint32_t dir, uint32_t ino) {
    // On a damaged image the ".."s could go round in a circle: no path is longer than this
    for (uint32_t i = 0; i < fs->sb.ninodes; i++) {
        if (dir == ino)
            return 1;
        if (dir == FS_ROOT_INO)
            return 0;
        int parent = dir_find(fs, dir, "..");
        if (parent < 0)
            return parent;
        dir = parent;
    }
    return -EIO;
}


// Directory 'ino' has moved from directory 'from' to directory 'to'
static int change_parent(
    struct fs *fs,
    uint32_t ino,
    uint32_t from,
    uint32_t to
) {
    if (from == to)
        return 0;
    int ret = set_dotdot(fs, ino, to);
    if (ret == 0)
        ret = add_link(fs, to, 1);
    if (ret == 0)
        ret = add_link(fs, from, -1);
    return ret;
}


// fsck found inode 'ino', which has no name. Call it "#ino", in the directory /lost+found
int fs_adopt(struct fs *fs, uint32_t ino) {
    int dir = fs_lookup(fs, "/lost+found");
    if (dir == -ENOENT)
        dir = fs_create(fs, "/lost+found", S_IFDIR | 0700, (struct owner){getuid(), getgid()});
    if (dir < 0)
        return dir;
    struct inode in;
    int ret = read_inode(fs, dir, &in);
    if (ret < 0)
        return ret;
    if (!S_ISDIR(in.mode))
        return -ENOTDIR;

    // "#7" may be taken, by an inode 7 that was found long ago: then try "#7.1", "#7.2"...
    char name[FS_NAME_MAX + 1];
    snprintf(name, sizeof(name), "#%u", ino);
    for (int i = 1; dir_find(fs, dir, name) >= 0; i++)
        snprintf(name, sizeof(name), "#%u.%d", ino, i);

    ret = dir_add(fs, dir, name, ino);
    if (ret == 0)
        ret = add_link(fs, ino, 1);
    if (ret == 0)
        ret = read_inode(fs, ino, &in);
    if (ret == 0 && S_ISDIR(in.mode))   // a directory: its ".." has to lead here
        ret = change_parent(fs, ino, dir_find(fs, ino, ".."), dir);
    return ret;
}


// Check whether 'ino' may replace 'target', which has the name it wants
static int check_replace(
    struct fs *fs,
    int is_dir,
    uint32_t target,
    int target_is_dir
) {
    if (is_dir && !target_is_dir)
        return -ENOTDIR;
    if (!is_dir && target_is_dir)
        return -EISDIR;
    if (target_is_dir) {
        int ret = dir_is_empty(fs, target);
        if (ret <= 0)
            return ret < 0 ? ret : -ENOTEMPTY;
    }
    return 0;
}


// Give the file or directory at 'from' the name 'to', replacing what's there.
// 'flags' can be RENAME_NOREPLACE (fail instead) or RENAME_EXCHANGE (swap the two)
int fs_rename(
    struct fs *fs,
    const char *from,
    const char *to,
    unsigned int flags
) {
    if (flags & ~(RENAME_NOREPLACE | RENAME_EXCHANGE))
        return -EINVAL;
    int exchange = (flags & RENAME_EXCHANGE) != 0;

    char old_name[FS_NAME_MAX + 1], new_name[FS_NAME_MAX + 1];
    int old_dir = lookup_parent(fs, from, old_name);
    if (old_dir < 0)
        return old_dir;
    int new_dir = lookup_parent(fs, to, new_name);
    if (new_dir < 0)
        return new_dir;

    int ino = dir_find(fs, old_dir, old_name);
    if (ino < 0)
        return ino;
    int target = dir_find(fs, new_dir, new_name);
    if (target == -ENOENT && !exchange)
        target = 0;     // nothing has the new name
    if (target < 0)
        return target;
    if (target != 0 && (flags & RENAME_NOREPLACE))
        return -EEXIST;
    if (target == ino)
        return 0;       // two names of the same file: nothing to do, says POSIX

    struct inode in, target_in = {0};
    int ret = read_inode(fs, ino, &in);
    if (ret == 0 && target != 0)
        ret = read_inode(fs, target, &target_in);
    if (ret < 0)
        return ret;
    int is_dir = S_ISDIR(in.mode);
    int target_is_dir = S_ISDIR(target_in.mode);

    // A directory can't go inside itself: nothing would lead to it any more
    ret = is_dir ? is_inside(fs, new_dir, ino) : 0;
    if (ret == 0 && exchange && target_is_dir)
        ret = is_inside(fs, old_dir, target);
    if (ret != 0)
        return ret < 0 ? ret : -EINVAL;
    if (target != 0 && !exchange) {
        ret = check_replace(fs, is_dir, target, target_is_dir);
        if (ret < 0)
            return ret;
    }

    // Everything is checked: now change things. The new name comes first,
    // so that there's no moment when the file has no name at all
    if (target != 0)
        ret = dir_set(fs, new_dir, new_name, ino);
    else
        ret = dir_add(fs, new_dir, new_name, ino);
    if (ret == 0)
        ret = dir_set(fs, old_dir, old_name, exchange ? target : 0);
    if (ret == 0)
        ret = set_ctime(fs, ino);
    if (ret == 0 && is_dir)
        ret = change_parent(fs, ino, old_dir, new_dir);
    if (ret < 0 || target == 0)
        return ret;

    // What happens to the thing that had the new name?
    if (exchange) {
        ret = set_ctime(fs, target);
        if (ret == 0 && target_is_dir)
            ret = change_parent(fs, target, new_dir, old_dir);
        return ret;
    }
    if (!target_is_dir)
        return drop_link(fs, target);
    free_inode(fs, target);
    return add_link(fs, new_dir, -1);   // its ".." is gone
}


int fs_stat(
    struct fs *fs, 
    uint32_t ino, 
    struct stat *st
) {
    struct inode in;
    int ret = read_inode(fs, ino, &in);
    if (ret < 0)
        return ret;
    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = in.mode;
    st->st_nlink = in.nlink;
    st->st_uid = in.uid;
    st->st_gid = in.gid;
    st->st_size = in.size;
    st->st_blocks = (blkcnt_t)in.blocks * (FS_BLOCK_SIZE / 512);
    st->st_atim = (struct timespec){in.atime.sec, in.atime.nsec};
    st->st_mtim = (struct timespec){in.mtime.sec, in.mtime.nsec};
    st->st_ctim = (struct timespec){in.ctime.sec, in.ctime.nsec};
    return 0;
}
