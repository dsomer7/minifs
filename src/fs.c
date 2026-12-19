#include "fs.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>


static struct timespec now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return ts;
}


// ---------- Bitmaps: bit n of a bitmap says wether thing n is in use ----------

// Set bit 'n' of the bitmap that starts at block 'start' to 'value'
static int bitmap_set(struct disk *d, uint32_t start, uint32_t n, int value) {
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
static int bitmap_alloc(struct disk *d, uint32_t start, uint32_t nbits) {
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


// How many of the first 'nbits' bits of the bitmap are 0
static int64_t bitmap_count_free(struct disk *d, uint32_t start, uint32_t nbits) {
    uint8_t block[FS_BLOCK_SIZE];
    int64_t count = 0;
    for (uint32_t n = 0; n < nbits; n++) {
        uint32_t i = n % FS_BITS_PER_BLOCK;
        if (i == 0) {
            int ret = disk_read(d, start + n / FS_BITS_PER_BLOCK, block);
            if (ret < 0)
                return ret;
        }
        if (!(block[i / 8] & (1 << (i % 8))))
            count++;
    }
    return count;
}


// ---------- Inodes and blocks ----------

static void init_inode(struct inode *in, uint32_t mode) {
    struct timespec t = now();
    *in = (struct inode){
        .mode = mode,
        .nlink = S_ISDIR(mode) ? 2 : 1,
        .uid = getuid(),
        .gid = getgid(),
        .atime = t,
        .mtime = t,
        .ctime = t,
    };
}


// Take a free inode from the inode bitmap, fill it in, return its number
static int alloc_inode(struct fs *fs, uint32_t mode) {
    int ino = bitmap_alloc(fs->disk, fs->sb.inode_bitmap, fs->sb.ninodes);
    if (ino < 0)
        return ino;
    init_inode(&fs->inodes[ino], mode);
    return ino;
}


static int resize(struct fs *fs, struct inode *in, uint64_t size);


static void free_inode(struct fs *fs, uint32_t ino) {
    struct inode *in = &fs->inodes[ino];
    resize(fs, in, 0);  // give its blocks back; can't fail
    memset(in, 0, sizeof(*in));
    bitmap_set(fs->disk, fs->sb.inode_bitmap, ino, 0);
}


// Take a free block from the block bitmap, zero it, return its number
static int alloc_block(struct fs *fs) {
    static const char zeros[FS_BLOCK_SIZE];
    int b = bitmap_alloc(fs->disk, fs->sb.block_bitmap, fs->sb.nblocks);
    if (b < 0)
        return b;
    int ret = disk_write(fs->disk, b, zeros);
    return ret < 0 ? ret : b;
}


// If the bitmap can't be written, the block stays marked as used:
// lost space, but nothing breaks. So errors are ignored
static void free_block(struct fs *fs, uint32_t b) {
    bitmap_set(fs->disk, fs->sb.block_bitmap, b, 0);
}


// Write an empty filesystem onto 'disk': plan the layout, zero the
// bitmaps and the inode table, and write the superblock.
int fs_format(struct disk *disk, struct fs_super *sb) {
    uint32_t n = disk->nblocks;
    uint32_t ninodes = n / 4;   // one inode per 16 KiB, like ext4
    ninodes = (ninodes + FS_INODES_PER_BLOCK - 1) / FS_INODES_PER_BLOCK * FS_INODES_PER_BLOCK;
    if (ninodes > FS_BITS_PER_BLOCK)
        ninodes = FS_BITS_PER_BLOCK;    // what one bitmap block can track

    *sb = (struct fs_super){
        .magic = FS_MAGIC,
        .version = FS_VERSION,
        .block_size = FS_BLOCK_SIZE,
        .nblocks = n,
        .ninodes = ninodes,
        .inode_bitmap = 1,
        .block_bitmap = 2,
    };
    sb->inode_table = sb->block_bitmap + (n + FS_BITS_PER_BLOCK - 1) / FS_BITS_PER_BLOCK;
    sb->data_start = sb->inode_table + ninodes / FS_INODES_PER_BLOCK;
    if (sb->data_start >= n)
        return -ENOSPC; // not even one data block
    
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

    memcpy(block, sb, sizeof(*sb)); // the superblock, last
    return disk_write(disk, 0, block);
}


int fs_mount(struct fs *fs, struct disk *disk) {
    char block[FS_BLOCK_SIZE];
    int ret = disk_read(disk, 0, block);
    if (ret < 0)
        return ret;
    memset(fs, 0, sizeof(*fs));
    memcpy(&fs->sb, block, sizeof(fs->sb));
    if (fs->sb.magic != FS_MAGIC)
        return -EMEDIUMTYPE;
    if (fs->sb.version != FS_VERSION || fs->sb.block_size != FS_BLOCK_SIZE
        || fs->sb.nblocks > disk->nblocks)
        return -EINVAL;

    fs->disk = disk;
    fs->inodes = calloc(fs->sb.ninodes, sizeof(struct inode));
    if (fs->inodes == NULL)
        return -ENOMEM;
    // The root directory: mkfs marked inode 1 as used.
    init_inode(&fs->inodes[FS_ROOT_INO], S_IFDIR | 0755);
    return 0;
}


void fs_destroy(struct fs *fs) {
    free(fs->inodes);
    fs->inodes = NULL;
}


// Numbers for df, counted in the bitmaps.
int fs_statfs(struct fs *fs, struct statvfs *sv) {
    int64_t free_blocks = bitmap_count_free(fs->disk, fs->sb.block_bitmap,
                                            fs->sb.nblocks);
    if (free_blocks < 0)
        return free_blocks;
    int64_t free_inodes = bitmap_count_free(fs->disk, fs->sb.inode_bitmap,
                                            fs->sb.ninodes);
    if (free_inodes < 0)
        return free_inodes;

    memset(sv, 0, sizeof(*sv));
    sv->f_bsize = FS_BLOCK_SIZE;
    sv->f_frsize = FS_BLOCK_SIZE;
    sv->f_blocks = fs->sb.nblocks;
    sv->f_bfree = free_blocks;
    sv->f_bavail = free_blocks;
    sv->f_files = fs->sb.ninodes - FS_ROOT_INO;
    sv->f_ffree = free_inodes;
    sv->f_favail = free_inodes;
    sv->f_namemax = FS_NAME_MAX;
    return 0;
}


// Grow or shrink an inode's data to exactly 'size' bytes. New bytes are 0
static int resize(
    struct fs *fs, 
    struct inode *in, 
    uint64_t size
) {
    if (size > FS_MAX_FILE_SIZE)
        return -EFBIG;
    uint32_t old_count = (in->size + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE;
    uint32_t new_count = (size + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE;

    // Shrinking into the middle of a block: zero the rest of that block,
    // so that growing the file again later shows zeros, not old data
    if (size < in->size && size % FS_BLOCK_SIZE != 0) {
        char block[FS_BLOCK_SIZE];
        uint32_t b = in->direct[size / FS_BLOCK_SIZE];
        int ret = disk_read(fs->disk, b, block);
        if (ret < 0)
            return ret;
        memset(block + size % FS_BLOCK_SIZE, 0, FS_BLOCK_SIZE - size % FS_BLOCK_SIZE);
        ret = disk_write(fs->disk, b, block);
        if (ret < 0)
            return ret;
    }

    // Growing: a new, zeroed block for every new block of the file
    for (uint32_t i = old_count; i < new_count; i++) {
        int b = alloc_block(fs);
        if (b < 0) {
            while (i-- > old_count) {   // undo: give back what we took
                free_block(fs, in->direct[i]);
                in->direct[i] = 0;
            }
            return b;
        }
        in->direct[i] = b;
    }
    // Shrinking: give back the blocks past the new end
    for (uint32_t i = new_count; i < old_count; i++) {
        free_block(fs, in->direct[i]);
        in->direct[i] = 0;
    }
    in->size = size;
    return 0;
}


int fs_read(struct fs *fs, uint32_t ino, void *buf, size_t size, off_t offset) {
    struct inode *in = &fs->inodes[ino];
    if ((uint64_t)offset >= in->size)
        return 0;
    if (offset + size > in->size)
        size = in->size - offset;

    char block[FS_BLOCK_SIZE];
    size_t done = 0;
    while (done < size) {
        uint64_t pos = offset + done;
        size_t start = pos % FS_BLOCK_SIZE;
        size_t n = FS_BLOCK_SIZE - start;
        if (n > size - done)
            n = size - done;
        int ret = disk_read(fs->disk, in->direct[pos / FS_BLOCK_SIZE], block);
        if (ret < 0)
            return ret;
        memcpy((char *)buf + done, block + start, n);
        done += n;
    }
    return size;
}


int fs_write(struct fs *fs, uint32_t ino, const void *buf, size_t size, off_t offset) {
    struct inode *in = &fs->inodes[ino];
    if (offset + size > in->size) {
        int ret = resize(fs, in, offset + size);
        if (ret < 0)
            return ret;
    }

    char block[FS_BLOCK_SIZE];
    size_t done = 0;
    while (done < size) {
        uint64_t pos = offset + done;
        uint32_t b = in->direct[pos / FS_BLOCK_SIZE];
        size_t start = pos % FS_BLOCK_SIZE;
        size_t n = FS_BLOCK_SIZE - start;
        if (n > size - done)
            n = size - done;
        if (n < FS_BLOCK_SIZE) {    // part of a block: read it first
            int ret = disk_read(fs->disk, b, block);
            if (ret < 0)
                return ret;
        }
        memcpy(block + start, (const char *)buf + done, n);
        int ret = disk_write(fs->disk, b, block);
        if (ret < 0)
            return ret;
        done += n;
    }
    in->mtime = in->ctime = now();
    return size;
}


int fs_truncate(
    struct fs *fs, 
    uint32_t ino, 
    uint64_t size
) {
    struct inode *in = &fs->inodes[ino];
    int ret = resize(fs, in, size);
    if (ret < 0)
        return ret;
    in->mtime = in->ctime = now();
    return 0;
}

// Set the access and modification times. Like utimensat(2): tv == NULL
// means "now" for both, and each one can be UTIME_NOW or UTIME_OMIT
void fs_set_times(
    struct fs *fs, 
    uint32_t ino, 
    const struct timespec tv[2]
) {
    struct inode *in = &fs->inodes[ino];
    struct timespec t = now();
    struct timespec *times[2] = {&in->atime, &in->mtime};

    for (int i = 0; i < 2; i++) {
        if (tv == NULL || tv[i].tv_nsec == UTIME_NOW)
            *times[i] = t;
        else if (tv[i].tv_nsec != UTIME_OMIT)
            *times[i] = tv[i];
    }
    in->ctime = t;
}


// The inode number that 'name' has in directory 'dir', or -ENOENT
static int dir_find(
    struct fs *fs, 
    uint32_t dir, 
    const char *name
) {
    struct fs_dirent de;
    for (off_t off = 0; fs_read(fs, dir, &de, sizeof(de), off) > 0;
         off += sizeof(de)) {
        if (de.ino != 0 && strcmp(de.name, name) == 0)
            return de.ino;
    }
    return -ENOENT;
}


// Add the entry 'name' -> 'ino' to directory 'dir': in the first unused
// slot, or at the end if there is none
static int dir_add(
    struct fs *fs, 
    uint32_t dir, 
    const char *name, 
    uint32_t ino
) {
    struct fs_dirent de;
    off_t off = 0;
    while (fs_read(fs, dir, &de, sizeof(de), off) > 0 && de.ino != 0)
        off += sizeof(de);

    memset(&de, 0, sizeof(de));
    de.ino = ino;
    strcpy(de.name, name);
    int ret = fs_write(fs, dir, &de, sizeof(de), off);
    return ret < 0 ? ret : 0;
}


// Remove the entry 'name' from directory 'dir', leaving an unused slot
static int dir_remove(
    struct fs *fs, 
    uint32_t dir, 
    const char *name
) {
    struct fs_dirent de;
    for (off_t off = 0; fs_read(fs, dir, &de, sizeof(de), off) > 0;
         off += sizeof(de)) {
        if (de.ino != 0 && strcmp(de.name, name) == 0) {
            memset(&de, 0, sizeof(de));
            int ret = fs_write(fs, dir, &de, sizeof(de), off);
            return ret < 0 ? ret : 0;
        }
    }
    return -ENOENT;
}


static int dir_is_empty(
    struct fs *fs, 
    uint32_t dir
) {
    struct fs_dirent de;
    for (off_t off = 0; fs_read(fs, dir, &de, sizeof(de), off) > 0;
         off += sizeof(de)) {
        if (de.ino != 0)
            return 0;
    }
    return 1;
}


// Walk a path like "/docs/notes.txt" from the root, one name at a time
int fs_lookup(
    struct fs *fs, 
    const char *path
) {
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
        if (!S_ISDIR(fs->inodes[ino].mode))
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
    if (!S_ISDIR(fs->inodes[dir].mode))
        return -ENOTDIR;
    return dir;
}


// Create a new file or directory (depending on 'mode') at 'path'
int fs_create(
    struct fs *fs, 
    const char *path, 
    uint32_t mode
) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    if (dir_find(fs, dir, name) >= 0)
        return -EEXIST;

    int ino = alloc_inode(fs, mode);
    if (ino < 0)
        return ino;
    int ret = dir_add(fs, dir, name, ino);
    if (ret < 0) {
        free_inode(fs, ino); // give the inode back
        return ret;
    }
    if (S_ISDIR(mode))
        fs->inodes[dir].nlink++; // the new directory's ".."
    return ino;
}


int fs_unlink(struct fs *fs, const char *path) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    int ino = dir_find(fs, dir, name);
    if (ino < 0)
        return ino;
    struct inode *in = &fs->inodes[ino];
    if (S_ISDIR(in->mode))
        return -EISDIR;

    int ret = dir_remove(fs, dir, name);
    if (ret < 0)
        return ret;
    in->nlink--;
    in->ctime = now();
    if (in->nlink == 0)
        free_inode(fs, ino);
    return 0;
}


int fs_rmdir(struct fs *fs, const char *path) {
    char name[FS_NAME_MAX + 1];
    int dir = lookup_parent(fs, path, name);
    if (dir < 0)
        return dir;
    int ino = dir_find(fs, dir, name);
    if (ino < 0)
        return ino;
    if (!S_ISDIR(fs->inodes[ino].mode))
        return -ENOTDIR;
    if (!dir_is_empty(fs, ino))
        return -ENOTEMPTY;

    int ret = dir_remove(fs, dir, name);
    if (ret < 0)
        return ret;
    fs->inodes[dir].nlink--; // its ".." is gone
    free_inode(fs, ino);
    return 0;
}


void fs_stat(
    struct fs *fs, 
    uint32_t ino, 
    struct stat *st
) {
    const struct inode *in = &fs->inodes[ino];
    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = in->mode;
    st->st_nlink = in->nlink;
    st->st_uid = in->uid;
    st->st_gid = in->gid;
    st->st_size = in->size;
    st->st_blocks = (in->size + FS_BLOCK_SIZE - 1) / FS_BLOCK_SIZE * (FS_BLOCK_SIZE / 512);
    st->st_atim = in->atime;
    st->st_mtim = in->mtime;
    st->st_ctim = in->ctime;
}