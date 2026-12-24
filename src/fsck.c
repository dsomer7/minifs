// fsck.minifs: read an image without mounting it, and check every rule a healthy filesystem obeys.
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"

// Exit codes, the same as every other fsck's: see fsck(8)
#define EXIT_CLEAN      0
#define EXIT_DAMAGED    4   // problems found, and left as they are
#define EXIT_FAILED     8   // couldn't check
#define EXIT_USAGE      16

static const char *image;
static struct disk disk;
static struct fs_super sb;
static int problems;        // how many we've found

// What the inode table says, and what we find out by following it
static struct inode *inodes;    // the whole table
static uint32_t *owner;         // for every block, the inode that uses it; 0 = nobody
static uint32_t *names;         // for every inode, how many directory entries point to it
static uint32_t *parent;        // for every directory, the directory that has its name
static uint32_t *dotdot;        // for every directory, where its ".." points


// ---------- Helpers ----------

// Report a broken rule. Like printf, but adds the newline
__attribute__((format(printf, 1, 2)))
static void problem(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    printf("\n");
    problems++;
}


// For errors that make checking impossible
static void die(const char *what, int err) {
    fprintf(stderr, "%s: %s: %s\n", image, what, strerror(-err));
    exit(EXIT_FAILED);
}


static void read_block(uint32_t b, void *buf) {
    int ret = disk_read(&disk, b, buf);
    if (ret < 0)
        die("read error", ret);
}


static void *allocate(size_t n, size_t size) {
    void *p = calloc(n, size);
    if (p == NULL)
        die("out of memory", -ENOMEM);
    return p;
}


static int in_use(uint32_t ino) {
    return ino > 0 && ino < sb.ninodes && inodes[ino].mode != 0;
}


static int is_dir(uint32_t ino) {
    return in_use(ino) && S_ISDIR(inodes[ino].mode);
}


// ---------- Step 1: every inode by itself ----------

static void read_inodes(void) {
    for (uint32_t ino = 0; ino < sb.ninodes; ino += FS_INODES_PER_BLOCK)
        read_block(sb.inode_table + ino / FS_INODES_PER_BLOCK, &inodes[ino]);
}


static void check_inodes(void) {
    if (!is_dir(FS_ROOT_INO))
        problem("inode %d: the root is not a directory", FS_ROOT_INO);

    for (uint32_t ino = 1; ino < sb.ninodes; ino++) {
        struct inode *in = &inodes[ino];
        if (in->mode == 0)
            continue;   // free
        if (!S_ISREG(in->mode) && !S_ISDIR(in->mode) && !S_ISLNK(in->mode)) {
            problem("inode %u: unknown type, mode %o", ino, in->mode);
            continue;
        }
        if (in->size > FS_MAX_FILE_SIZE)
            problem("inode %u: impossible size %llu", ino, (unsigned long long)in->size);
        if (S_ISDIR(in->mode) && (in->size == 0 || in->size % FS_BLOCK_SIZE != 0))
            problem("inode %u: a directory of %llu bytes, not whole blocks", ino,
                    (unsigned long long)in->size);
    }
}


// ---------- Step 2: every block, and every name ----------

static int is_name(const struct fs_dirent *de, const char *name) {
    return strncmp(de->name, name, sizeof(de->name)) == 0;
}


// One name in directory 'dir', other than its first two
static void check_entry(uint32_t dir, struct fs_dirent *de) {
    if (de->ino == 0)
        return;     // an unused slot
    size_t len = strnlen(de->name, sizeof(de->name));
    if (len == 0 || len > FS_NAME_MAX || memchr(de->name, '/', len) != NULL
        || is_name(de, ".") || is_name(de, "..")) {
        problem("directory %u: an entry with an impossible name", dir);
        return;
    }
    if (!in_use(de->ino)) {
        problem("directory %u: '%s' points to inode %u, which is free", dir, de->name, de->ino);
        return;
    }
    if (is_dir(de->ino)) {
        if (de->ino == FS_ROOT_INO || parent[de->ino] != 0) {
            problem("directory %u: '%s' is a second name for directory %u", dir, de->name, de->ino);
            return;
        }
        parent[de->ino] = dir;
    }
    names[de->ino]++;
}


// Block 'b' is block 'n' of directory 'dir'
static void check_dir_block(uint32_t dir, uint32_t b, uint32_t n) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    read_block(b, des);
    int first = 0;
    if (n == 0) {   // the first two entries are "." and "..", always
        if (des[0].ino != dir || !is_name(&des[0], "."))
            problem("directory %u: its first entry isn't '.', pointing to itself", dir);
        if (des[1].ino == 0 || !is_name(&des[1], ".."))
            problem("directory %u: its second entry isn't '..'", dir);
        else
            dotdot[dir] = des[1].ino;
        first = 2;
    }
    for (int i = first; i < FS_DIRENTS_PER_BLOCK; i++)
        check_entry(dir, &des[i]);
}


// Check what hangs off *ptr, a block number in inode 'ino' or in one of its pointer blocks.
// 'depth' is 0 for a data block, 1 or 2 for pointers, as in free_tree. 'n' is the first
// data block of the file that it leads to. Returns how many blocks there are
static uint32_t check_tree(uint32_t ino, uint32_t *ptr, int depth, uint32_t n) {
    uint32_t b = *ptr;
    if (b == 0)
        return 0;   // a hole
    if (b < sb.data_start || b >= sb.nblocks) {
        problem("inode %u: impossible block number %u", ino, b);
        return 0;
    }
    if (owner[b] != 0) {
        problem("inode %u: block %u already belongs to inode %u", ino, b, owner[b]);
        return 0;
    }
    if (depth == 0 && (uint64_t)n * FS_BLOCK_SIZE >= inodes[ino].size) {
        problem("inode %u: block %u is past the end of the file", ino, b);
        return 0;
    }
    owner[b] = ino;

    uint32_t count = 1;
    if (depth > 0) {
        uint32_t ptrs[FS_PTRS_PER_BLOCK];
        read_block(b, ptrs);
        uint32_t span = depth == 1 ? 1 : FS_PTRS_PER_BLOCK;     // data blocks per entry
        for (uint32_t i = 0; i < FS_PTRS_PER_BLOCK; i++)
            count += check_tree(ino, &ptrs[i], depth - 1, n + i * span);
    } else if (is_dir(ino)) {
        check_dir_block(ino, b, n);
    }
    return count;
}


static void check_blocks(void) {
    for (uint32_t ino = 1; ino < sb.ninodes; ino++) {
        if (!in_use(ino))
            continue;
        struct inode *in = &inodes[ino];
        uint32_t count = 0;
        for (uint32_t i = 0; i < FS_NDIRECT; i++)
            count += check_tree(ino, &in->direct[i], 0, i);
        count += check_tree(ino, &in->indirect, 1, FS_NDIRECT);
        count += check_tree(ino, &in->double_indirect, 2, FS_NDIRECT + FS_PTRS_PER_BLOCK);
        if (count != in->blocks)
            problem("inode %u: says it has %u blocks, but has %u", ino, in->blocks, count);
    }
}


// ---------- Step 3: the tree of directories, and link counts ----------

// 1 if going up from directory 'ino' leads back to it: a circle, cut off from the root
static int in_circle(uint32_t ino) {
    uint32_t up = parent[ino];
    for (uint32_t i = 0; i < sb.ninodes && up != 0; i++) {
        if (up == ino)
            return 1;
        up = parent[up];
    }
    return 0;   // up is 0 above the root, and above a directory without a name
}


static void check_links(void) {
    for (uint32_t ino = 1; ino < sb.ninodes; ino++) {
        if (!in_use(ino))
            continue;
        if (is_dir(ino) && inodes[ino].direct[0] == 0)
            problem("directory %u: has no first block", ino);
        if (is_dir(ino) && in_circle(ino))
            problem("directory %u: in a circle of directories, cut off from the root", ino);
        if (ino != FS_ROOT_INO && names[ino] == 0)
            problem("inode %u: in use, but has no name (an orphan)", ino);
        if (!is_dir(ino))
            continue;
        uint32_t up = ino == FS_ROOT_INO ? FS_ROOT_INO : parent[ino];
        if (up == 0 && !is_dir(dotdot[ino]))
            up = FS_ROOT_INO;   // an orphan, and even its ".." leads nowhere
        if (up != 0 && dotdot[ino] != up)
            problem("directory %u: '..' points to %u, but should point to %u",
                    ino, dotdot[ino], up);
    }

    // A directory also has a "." of its own, and a ".." in each directory inside it
    for (uint32_t ino = 1; ino < sb.ninodes; ino++) {
        if (is_dir(ino)) {
            names[ino]++;
            if (is_dir(dotdot[ino]))
                names[dotdot[ino]]++;
        }
    }
    for (uint32_t ino = 1; ino < sb.ninodes; ino++) {
        if (in_use(ino) && names[ino] != inodes[ino].nlink)
            problem("inode %u: link count is %u, but should be %u", ino,
                    inodes[ino].nlink, names[ino]);
    }
}


// ---------- Step 4: the bitmaps and the free counts ----------

static int should_be_used(const char *what, uint32_t n) {
    if (what[0] == 'i')
        return n == 0 || in_use(n);     // inode 0 is never given out
    return n < sb.data_start || owner[n] != 0;
}


// Compare the bitmap that starts at block 'start' with what we found. 'what' is "inode" or
// "block". Neighbours with the same problem get one line. Returns how many are free
static uint32_t check_bitmap(const char *what, uint32_t start, uint32_t nbits) {
    uint8_t block[FS_BLOCK_SIZE];
    uint32_t nfree = 0, first = 0;
    int wrong = 0;  // 1 or 2 while we're in a row of wrong bits: see below
    for (uint32_t n = 0; n <= nbits; n++) {
        int now = 0;
        if (n < nbits) {
            uint32_t i = n % FS_BITS_PER_BLOCK;
            if (i == 0)
                read_block(start + n / FS_BITS_PER_BLOCK, block);
            int marked = block[i / 8] >> (i % 8) & 1;
            int used = should_be_used(what, n);
            nfree += !used;
            now = marked == used ? 0 : used ? 1 : 2;
        }
        if (now == wrong)
            continue;
        if (wrong != 0) {   // a row ends here
            const char *text = wrong == 1 ? "in use, but marked as free" : "free, but marked as in use";
            if (first == n - 1)
                problem("%s %u: %s", what, first, text);
            else
                problem("%ss %u-%u: %s", what, first, n - 1, text);
        }
        wrong = now;
        first = n;
    }
    return nfree;
}


static void check_free(void) {
    uint32_t free_inodes = check_bitmap("inode", sb.inode_bitmap, sb.ninodes);
    uint32_t free_blocks = check_bitmap("block", sb.block_bitmap, sb.nblocks);
    if (sb.free_inodes != free_inodes)
        problem("superblock: says %u inodes are free, but %u are", sb.free_inodes, free_inodes);
    if (sb.free_blocks != free_blocks)
        problem("superblock: says %u blocks are free, but %u are", sb.free_blocks, free_blocks);
}


// ---------- Everything together ----------

static void check(void) {
    inodes = allocate(sb.ninodes, sizeof(*inodes));
    owner = allocate(sb.nblocks, sizeof(*owner));
    names = allocate(sb.ninodes, sizeof(*names));
    parent = allocate(sb.ninodes, sizeof(*parent));
    dotdot = allocate(sb.ninodes, sizeof(*dotdot));

    read_inodes();
    check_inodes();
    check_blocks();
    check_links();
    check_free();

    free(inodes);
    free(owner);
    free(names);
    free(parent);
    free(dotdot);
}


int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s IMAGE\n", argv[0]);
        return EXIT_USAGE;
    }
    image = argv[1];
    int ret = disk_open(&disk, image, O_RDONLY);
    if (ret < 0)
        die("can't open", ret);
    ret = fs_read_super(&disk, &sb);
    if (ret < 0)
        die("not a minifs image, or a damaged superblock", ret);

    if (sb.state != FS_CLEAN)
        printf("%s: was not unmounted cleanly\n", image);
    check();
    disk_close(&disk);
    if (problems > 0) {
        printf("%s: %d problem%s\n", image, problems, problems == 1 ? "" : "s");
        return EXIT_DAMAGED;
    }
    printf("%s: no problems, %u of %u inodes and %u of %u blocks in use\n", image,
           sb.ninodes - sb.free_inodes, sb.ninodes, sb.nblocks - sb.free_blocks, sb.nblocks);
    return EXIT_CLEAN;
}
