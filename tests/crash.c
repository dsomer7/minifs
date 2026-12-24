// crashtest: what would be on the disk if the power went off right now? Run some operations on
// a small image, and log every block they write. Then build the image as it would be after a
// crash, for every possible moment, and see what fsck and minifs make of it.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "fs.h"

#define IMAGE_BLOCKS    256     // 1 MiB
#define MAX_WRITES      256     // in one step
#define MAX_SUBSET      12      // up to this many writes, try every subset: 4096 of them
#define MAX_MESSAGES    64
#define TREE_SIZE       4096

typedef char image_t[IMAGE_BLOCKS][FS_BLOCK_SIZE];

static struct disk disk;
static struct fs fs;
static struct owner me;
static char path[] = "/tmp/crashtest-XXXXXX";       // the image the operations run on
static char crashed[] = "/tmp/crashtest-XXXXXX";    // the image after a crash

// Everything written since the log was last emptied. data == NULL: an fsync
static struct { uint32_t blockno; char *data; } wlog[MAX_WRITES];
static int nlog;

static int reorder;     // -r: between two fsyncs, the disk may write in any order
static int ordered;       // -o data=ordered: only metadata goes through the journal
static int verbose;     // -v: show what's there when it's neither the old state nor the new one

// How the crashes of one step ended
static int crashes, damaged, before, after, neither;
// What fsck said, with N for every number, and after how many crashes it said so
static struct { char text[128]; int count; int last; } messages[MAX_MESSAGES];
static int nmessages, total;


static void check(int ret, const char *what) {
    if (ret < 0) {
        fprintf(stderr, "crashtest: %s: %s\n", what, strerror(-ret));
        exit(2);
    }
}


// ---------- The operations ----------

static void write_file(const char *name, char c, int first, int nblocks) {
    int ino = fs_lookup(&fs, name);
    if (ino == -ENOENT)
        ino = fs_create(&fs, name, S_IFREG | 0644, me);
    check(ino, name);
    char block[FS_BLOCK_SIZE];
    memset(block, c, sizeof(block));
    for (int i = first; i < first + nblocks; i++)
        check(fs_write(&fs, ino, block, sizeof(block), (off_t)i * FS_BLOCK_SIZE), name);
}

static void create(void)    { write_file("/a.txt", 'a', 0, 2); }
static void append(void)    { write_file("/a.txt", 'a', 2, 1); }
static void make_dir(void)  { check(fs_create(&fs, "/docs", S_IFDIR | 0755, me), "mkdir"); }
static void move(void)      { check(fs_rename(&fs, "/a.txt", "/docs/a.txt", 0), "rename"); }
static void hard_link(void) { check(fs_link(&fs, "/docs/a.txt", "/b.txt"), "link"); }
static void unlink_1(void)  { check(fs_unlink(&fs, "/docs/a.txt"), "unlink"); }
static void unlink_2(void)  { check(fs_unlink(&fs, "/b.txt"), "unlink"); }
static void reuse(void)     { write_file("/c.txt", 'c', 0, 3); }
static void overwrite(void) { write_file("/c.txt", 'd', 0, 2); }
static void save_new(void)  { write_file("/c.tmp", 'e', 0, 2); }
static void replace(void)   { check(fs_rename(&fs, "/c.tmp", "/c.txt", 0), "rename"); }
static void big_file(void)  { write_file("/big", 'f', 0, 13); }
static void cut(void)       { check(fs_truncate(&fs, fs_lookup(&fs, "/big"), 5000), "truncate"); }
static void swap(void) {
    check(fs_unlink(&fs, "/big"), "unlink");
    write_file("/d.txt", 'g', 0, 2);
}
static void rm_dir(void)    { check(fs_rmdir(&fs, "/docs"), "rmdir"); }

static const struct {
    const char *name;
    void (*run)(void);
    int may_mix;    // with -o, a crash may leave old and new contents mixed
} steps[] = {
    {"create a.txt, 2 blocks", create, 0},
    {"append a block", append, 0},
    {"mkdir docs", make_dir, 0},
    {"mv a.txt docs", move, 0},
    {"ln docs/a.txt b.txt", hard_link, 0},
    {"rm docs/a.txt", unlink_1, 0},
    {"rm b.txt", unlink_2, 0},
    {"create c.txt, 3 blocks", reuse, 0},
    {"overwrite 2 of them", overwrite, 1},
    {"create c.tmp", save_new, 0},
    {"mv c.tmp c.txt", replace, 0},
    {"create big, 13 blocks", big_file, 0},
    {"truncate big", cut, 0},
    {"rmdir docs", rm_dir, 0},
    {"rm big, create d.txt", swap, 0},
};
#define NSTEPS ((int)(sizeof(steps) / sizeof(steps[0])))


// ---------- What's in a filesystem, as text ----------

// Add everything in directory 'dir' to 'tree': names, types, links, sizes, contents
static void describe(struct fs *f, const char *dir, char *tree) {
    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    int ino = fs_lookup(f, dir), n;
    check(ino, dir);
    for (off_t off = 0; (n = fs_read(f, ino, des, FS_BLOCK_SIZE, off)) > 0; off += FS_BLOCK_SIZE) {
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino == 0 || strcmp(des[i].name, ".") == 0 || strcmp(des[i].name, "..") == 0)
                continue;
            struct stat st;
            check(fs_stat(f, des[i].ino, &st), "stat");
            char name[256];
            snprintf(name, sizeof(name), "%s/%s", dir, des[i].name);
            size_t len = strlen(tree);
            len += snprintf(tree + len, TREE_SIZE - len, " %s %o %d %lld ", name, st.st_mode,
                            (int)st.st_nlink, (long long)st.st_size);
            if (S_ISDIR(st.st_mode)) {
                describe(f, name, tree);
                continue;
            }
            // Of the contents, the first byte of every block is enough
            for (off_t pos = 0; pos < st.st_size && len < TREE_SIZE - 1; pos += FS_BLOCK_SIZE) {
                check(fs_read(f, des[i].ino, &tree[len], 1, pos), "read");
                if (tree[len] == '\0')
                    tree[len] = '0';
                tree[++len] = '\0';
            }
        }
    }
    check(n, dir);
}


// ---------- Crashing ----------

static void log_write(uint32_t blockno, const void *data) {
    if (nlog == MAX_WRITES)
        check(-ENOSPC, "log");
    wlog[nlog].blockno = blockno;
    wlog[nlog].data = NULL;
    if (data != NULL) {
        wlog[nlog].data = malloc(FS_BLOCK_SIZE);
        if (wlog[nlog].data == NULL)
            check(-ENOMEM, "log");
        memcpy(wlog[nlog].data, data, FS_BLOCK_SIZE);
    }
    nlog++;
}


// Count a line of fsck's output, once per crash
static void count_message(const char *line) {
    char text[128];
    size_t n = 0;
    for (; *line != '\0' && *line != '\n' && n < sizeof(text) - 1; line++) {
        int digit = *line >= '0' && *line <= '9';
        if (!digit)
            text[n++] = *line;
        else if (n == 0 || text[n - 1] != 'N')
            text[n++] = 'N';
    }
    text[n] = '\0';
    int i = 0;
    while (i < nmessages && strcmp(messages[i].text, text) != 0)
        i++;
    if (i == MAX_MESSAGES)
        return;
    if (i == nmessages) {
        strcpy(messages[i].text, text);
        nmessages++;
    }
    if (messages[i].last != total)
        messages[i].count++;
    messages[i].last = total;
}


// The power went off, and this is the image. How bad is it?
static void examine(image_t image, const char *tree_before, const char *tree_after) {
    int fd = open(crashed, O_WRONLY);
    if (fd < 0 || write(fd, image, sizeof(image_t)) != sizeof(image_t))
        check(-errno, crashed);
    close(fd);
    crashes++;
    total++;

    char line[256];
    snprintf(line, sizeof(line), "./build/fsck.minifs %s 2>&1", crashed);
    FILE *out = popen(line, "r");
    if (out == NULL)
        check(-errno, "fsck");
    while (fgets(line, sizeof(line), out) != NULL) {
        if (line[0] != '/')     // not one of the lines that start with the image's name
            count_message(line);
    }
    int status = pclose(out);
    if (!WIFEXITED(status))
        check(-EIO, "fsck");    // it crashed
    if (WEXITSTATUS(status) != 0) {
        damaged++;
        return;
    }

    // fsck has nothing to say. So what's in there?
    struct disk d;
    struct fs f;
    static char tree[TREE_SIZE];
    tree[0] = '\0';
    check(disk_open(&d, crashed, O_RDWR), crashed);
    check(fs_mount(&f, &d), "mount");
    describe(&f, "", tree);
    free(f.open_count);
    free(f.freed);
    disk_close(&d);
    if (strcmp(tree, tree_after) == 0)
        after++;
    else if (strcmp(tree, tree_before) == 0)
        before++;
    else {
        neither++;
        if (verbose)
            printf("  neither: %s\n", tree);
    }
}


static void apply(image_t image, int i) {
    memcpy(image[wlog[i].blockno], wlog[i].data, FS_BLOCK_SIZE);
}


// Crash at every moment of a step that started with 'base' on the disk. The fsyncs cut its
// writes into groups, and a group only starts when the one before is safely on the disk
static void crash_everywhere(image_t base, const char *from, const char *to) {
    static image_t image;
    for (int start = 0; start < nlog; ) {
        int end = start;
        while (wlog[end].data != NULL)
            end++;      // there's always an fsync at the end
        int n = end - start;
        if (reorder && n <= MAX_SUBSET) {
            // Any of these n writes may have reached the disk: bit i of 'set' says if number i did
            for (int set = 0; set < (1 << n) - 1; set++) {
                memcpy(image, base, sizeof(image));
                for (int i = 0; i < n; i++) {
                    if (set & (1 << i))
                        apply(image, start + i);
                }
                examine(image, from, to);
            }
        } else {
            // The first k reached the disk. With 'reorder', also all but one of the first k
            for (int k = 0; k < n; k++) {
                for (int missing = reorder ? 0 : k; missing <= k; missing++) {
                    memcpy(image, base, sizeof(image));
                    for (int i = 0; i < k; i++) {
                        if (i != missing)
                            apply(image, start + i);
                    }
                    examine(image, from, to);
                }
            }
        }
        for (int i = start; i < end; i++)
            apply(base, i);
        start = end + 1;
    }
    examine(base, from, to);    // and after the last one
}


static void run_step(int s, image_t base) {
    static char trees[2][TREE_SIZE];
    trees[0][0] = trees[1][0] = '\0';
    describe(&fs, "", trees[0]);
    nlog = 0;
    disk.on_write = log_write;
    steps[s].run();
    check(fs_sync(&fs), "sync");
    disk.on_write = NULL;
    describe(&fs, "", trees[1]);

    crashes = damaged = before = after = neither = 0;
    crash_everywhere(base, trees[0], trees[1]);
    printf("%-24s %7d %8d %7d %6d %8d  ", steps[s].name, crashes, damaged, before, after, neither);
    for (int i = 0; i < nlog - 1; i++) {
        if (wlog[i].data == NULL)
            printf(" |");
        else
            printf(" %u", wlog[i].blockno);
    }
    printf("\n");
    fflush(stdout);
    for (int i = 0; i < nlog; i++)
        free(wlog[i].data);
}


int main(int argc, char *argv[]) {
    int opt;
    while ((opt = getopt(argc, argv, "rvo")) != -1) {
        if (opt == 'r')
            reorder = 1;
        else if (opt == 'v')
            verbose = 1;
        else if (opt == 'o')
            ordered = 1;
        else {
            fprintf(stderr, "usage: %s [-r] [-v] [-o]\n", argv[0]);
            return 2;
        }
    }
    int fd = mkstemp(path), fd2 = mkstemp(crashed);
    if (fd < 0 || fd2 < 0)
        check(-errno, "mkstemp");
    close(fd2);
    struct fs_super sb;
    check(disk_create(&disk, path, IMAGE_BLOCKS), path);
    check(fs_format(&disk, &sb), "format");
    check(fs_mount(&fs, &disk), "mount");
    fs.ordered = ordered;
    check(fs_mark_mounted(&fs), "mount");

    static image_t base;    // what's on the disk before each step
    if (pread(fd, base, sizeof(base), 0) != sizeof(base))
        check(-EIO, path);
    close(fd);

    printf("%-24s %7s %8s %7s %6s %8s   %s\n", "", "crashes", "damaged", "before", "after",
           "neither", "blocks written (| = fsync)");
    int bad = 0;
    for (int s = 0; s < NSTEPS; s++) {
        run_step(s, base);
        bad += damaged + (ordered && steps[s].may_mix ? 0 : neither);
    }
    fs_destroy(&fs);
    disk_close(&disk);
    unlink(path);
    unlink(crashed);

    if (nmessages > 0)
        printf("\ncrashes  what fsck said\n");
    for (int i = 0; i < nmessages; i++)
        printf("%7d  %s\n", messages[i].count, messages[i].text);
    printf("\n%d crashes, %d of them did harm\n", total, bad);
    return bad > 0;
}
