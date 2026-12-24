// random: do the same random things in two directories, and stop at the first difference.
//   random MINE OTHER SEED COUNT
// MINE is on minifs, OTHER on a filesystem that we trust. The same SEED does the same things.

#define _GNU_SOURCE     // for renameat2, which only Linux has

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_DATA 200000

static char data[MAX_DATA], buf[2][MAX_DATA];

// What an operation gave, in one of the directories
struct result {
    long ret;       // -1 for an error
    int err;        // which error
    struct stat st;
    long nread;
};


// A path of one to three names from a small choice, so that the operations often meet
static void random_path(char *path) {
    int depth = 1 + rand() % 2 + (rand() % 4 == 0);
    path[0] = '\0';
    for (int i = 0; i < depth; i++)
        sprintf(path + strlen(path), "%s%c", i > 0 ? "/" : "", 'a' + rand() % 4);
}


// Everything about one operation that's left to chance
struct operation {
    int what;
    char path[16], other[16];
    off_t offset;
    size_t size;
    const char *start;      // of the data to write
};

static const char *const names[] = {
    "write", "write", "write", "read", "read", "truncate", "mkdir", "mkdir",
    "rmdir", "unlink", "rename", "rename", "exchange", "link", "link",
    "symlink", "chmod",
};
#define NNAMES ((int)(sizeof(names) / sizeof(names[0])))


static struct operation random_operation(void) {
    static struct operation op;     // the last one: often, the next is about the same two paths
    op.what = rand() % NNAMES;
    if (rand() % 3 != 0) {
        random_path(op.path);
        random_path(op.other);
    }
    // Mostly near the start, but sometimes where the indirect blocks begin, or the double ones
    static const off_t places[] = {0, 0, 1000, 12 * 4096, 1036 * 4096};
    op.offset = places[rand() % 5] + rand() % 10000;
    op.size = rand() % (rand() % 10 == 0 ? MAX_DATA / 2 : 6000);
    op.start = data + rand() % (MAX_DATA / 2);
    return op;
}


// Do 'op' in directory 'dir'
static struct result run(int dir, const struct operation *op, char *into) {
    struct result r = {.ret = -1};
    const char *name = names[op->what];
    int fd = -1;

    if (strcmp(name, "write") == 0) {
        fd = openat(dir, op->path, O_WRONLY | O_CREAT, 0644);
        r.ret = fd < 0 ? -1 : pwrite(fd, op->start, op->size, op->offset);
    } else if (strcmp(name, "read") == 0) {
        fd = openat(dir, op->path, O_RDONLY);
        r.ret = r.nread = fd < 0 ? -1 : pread(fd, into, op->size, op->offset);
    } else if (strcmp(name, "truncate") == 0) {
        fd = openat(dir, op->path, O_WRONLY);
        r.ret = fd < 0 ? -1 : ftruncate(fd, op->offset);
    } else if (strcmp(name, "mkdir") == 0) {
        r.ret = mkdirat(dir, op->path, 0755);
    } else if (strcmp(name, "rmdir") == 0) {
        r.ret = unlinkat(dir, op->path, AT_REMOVEDIR);
    } else if (strcmp(name, "unlink") == 0) {
        r.ret = unlinkat(dir, op->path, 0);
    } else if (strcmp(name, "rename") == 0) {
        r.ret = renameat(dir, op->path, dir, op->other);
    } else if (strcmp(name, "exchange") == 0) {
        r.ret = renameat2(dir, op->path, dir, op->other, RENAME_EXCHANGE);
    } else if (strcmp(name, "link") == 0) {
        r.ret = linkat(dir, op->path, dir, op->other, 0);
    } else if (strcmp(name, "symlink") == 0) {
        r.ret = symlinkat(op->other, dir, op->path);
    } else if (strcmp(name, "chmod") == 0) {
        r.ret = fchmodat(dir, op->path, 0700 + op->size % 0100, 0);
    }
    r.err = r.ret < 0 ? errno : 0;
    if (fd >= 0)
        close(fd);
    if (fstatat(dir, op->path, &r.st, AT_SYMLINK_NOFOLLOW) < 0)
        memset(&r.st, 0, sizeof(r.st));
    return r;
}


// 1 if both directories gave the same. How big a directory is, and how many links it has,
// is every filesystem's own business
static int same(const struct result *a, const struct result *b) {
    if (a->ret != b->ret || a->err != b->err || a->st.st_mode != b->st.st_mode)
        return 0;
    if (!S_ISDIR(a->st.st_mode)
        && (a->st.st_size != b->st.st_size || a->st.st_nlink != b->st.st_nlink))
        return 0;
    return a->nread <= 0 || memcmp(buf[0], buf[1], a->nread) == 0;
}


int main(int argc, char *argv[]) {
    if (argc != 5) {
        fprintf(stderr, "usage: %s MINE OTHER SEED COUNT\n", argv[0]);
        return 2;
    }
    int dirs[2];
    for (int i = 0; i < 2; i++) {
        dirs[i] = open(argv[1 + i], O_RDONLY | O_DIRECTORY);
        if (dirs[i] < 0) {
            perror(argv[1 + i]);
            return 2;
        }
    }
    srand(atoi(argv[3]));
    int count = atoi(argv[4]), failures = 0;
    for (int i = 0; i < MAX_DATA; i++)
        data[i] = rand() >> 8;

    for (int i = 0; i < count; i++) {
        struct operation op = random_operation();
        struct result a = run(dirs[0], &op, buf[0]), b = run(dirs[1], &op, buf[1]);
        failures += b.ret < 0;
        if (!same(&a, &b)) {
            printf("seed %s, operation %d: %s %s (%s) offset %ld size %zu\n", argv[3], i,
                   names[op.what], op.path, op.other, (long)op.offset, op.size);
            printf("  minifs: %ld %s, mode %o, size %ld, %ld links\n", a.ret, strerror(a.err),
                   a.st.st_mode, (long)a.st.st_size, (long)a.st.st_nlink);
            printf("  other:  %ld %s, mode %o, size %ld, %ld links\n", b.ret, strerror(b.err),
                   b.st.st_mode, (long)b.st.st_size, (long)b.st.st_nlink);
            return 1;
        }
    }
    printf("seed %s: %d operations, %d of them errors, all the same\n", argv[3], count, failures);
    return 0;
}
