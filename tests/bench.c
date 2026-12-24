// bench: how fast is a filesystem? Runs the same jobs several times in a directory, and prints
// the median of each, with the slowest and the fastest.
//   bench DIRECTORY    any mounted filesystem, through ordinary system calls
//   bench -d IMAGE     a minifs image, by calling fs.c directly: no kernel, no FUSE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "fs.h"

#define ROUNDS      7
#define MIB         (1024 * 1024)
#define BIG_SIZE    (64 * MIB)      // the big file
#define CHUNK       (128 * 1024)    // read and written in pieces of this size
#define NRANDOM     4000            // reads of 4 KiB at random places
#define NFILES      1000            // small files
#define SMALL_SIZE  1024
#define NSYNCS      50              // small writes, each with its own fsync

static int direct;      // -d
static struct disk disk;
static struct fs fs;
static char data[CHUNK], buf[CHUNK];


// Stop at the first error: a benchmark of something that failed means nothing
static long check(long ret, const char *what) {
    if (ret < 0) {
        fprintf(stderr, "%s: %s\n", what, strerror(direct ? (int)-ret : errno));
        exit(1);
    }
    return ret;
}


// ---------- One set of functions, two ways to do it ----------

// Paths in fs.c start at the root of the image: "/big". For the kernel, we leave out the slash,
// and "big" is in the current directory
static const char *name(const char *path) {
    return direct ? path : path + 1;
}


// Returns a descriptor, or in direct mode an inode number
static int open_file(const char *path, int flags) {
    path = name(path);
    if (!direct)
        return check(open(path, flags, 0644), path);
    int ino = fs_lookup(&fs, path);
    if (ino == -ENOENT && (flags & O_CREAT))
        ino = fs_create(&fs, path, S_IFREG | 0644, (struct owner){getuid(), getgid()});
    check(ino, path);
    check(fs_open(&fs, ino), path);
    check(fs_end_op(&fs), path);
    return ino;
}


static void close_file(int fd) {
    if (!direct) {
        close(fd);
        return;
    }
    fs_release(&fs, fd);
    check(fs_end_op(&fs), "close");
}


static void write_at(int fd, size_t size, off_t offset) {
    long n = direct ? fs_write(&fs, fd, data, size, offset) : pwrite(fd, data, size, offset);
    if (direct)
        check(fs_end_op(&fs), "write");
    if (check(n, "write") != (long)size) {
        fprintf(stderr, "write: disk full\n");
        exit(1);
    }
}


static void read_at(int fd, size_t size, off_t offset) {
    check(direct ? fs_read(&fs, fd, buf, size, offset) : pread(fd, buf, size, offset), "read");
}


static void sync_file(int fd) {
    check(direct ? fs_sync(&fs) : fsync(fd), "fsync");
}


static void stat_path(const char *path) {
    path = name(path);
    struct stat st;
    check(direct ? fs_stat(&fs, check(fs_lookup(&fs, path), path), &st) : stat(path, &st), path);
}


static void unlink_path(const char *path) {
    path = name(path);
    check(direct ? fs_unlink(&fs, path) : unlink(path), path);
    if (direct)
        check(fs_end_op(&fs), path);
}


// ---------- The jobs. Each returns how much it did, in its own unit ----------

static double big_write(void) {
    int fd = open_file("/big", O_CREAT | O_RDWR);
    for (off_t off = 0; off < BIG_SIZE; off += CHUNK)
        write_at(fd, CHUNK, off);
    sync_file(fd);
    close_file(fd);
    return BIG_SIZE / MIB;
}


static double big_read(void) {
    int fd = open_file("/big", O_RDONLY);
    for (off_t off = 0; off < BIG_SIZE; off += CHUNK)
        read_at(fd, CHUNK, off);
    close_file(fd);
    return BIG_SIZE / MIB;
}


// Before a job that reads: make the kernel forget the contents of the big file
static void forget(void) {
    if (direct)
        return;
    int fd = open_file("/big", O_RDONLY);
    int err = posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
    if (err != 0) {
        errno = err;
        check(-1, "posix_fadvise");
    }
    close_file(fd);
}


static double random_read(void) {
    int fd = open_file("/big", O_RDONLY);
    if (!direct)
        posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);     // don't read ahead
    uint32_t x = 1;
    for (int i = 0; i < NRANDOM; i++) {
        x = x * 1664525 + 1013904223;   // a very simple random number generator
        read_at(fd, 4096, (off_t)(x >> 8) % (BIG_SIZE / 4096) * 4096);
    }
    close_file(fd);
    return NRANDOM;
}


static double create_files(void) {
    char path[32];
    int fd = -1;
    for (int i = 0; i < NFILES; i++) {
        sprintf(path, "/small%d", i);
        fd = open_file(path, O_CREAT | O_WRONLY);
        write_at(fd, SMALL_SIZE, 0);
        if (i == NFILES - 1)
            sync_file(fd);
        close_file(fd);
    }
    return NFILES;
}


static double stat_files(void) {
    char path[32];
    for (int i = 0; i < NFILES; i++) {
        sprintf(path, "/small%d", i);
        stat_path(path);
    }
    return NFILES;
}


static double delete_files(void) {
    char path[32];
    for (int i = 0; i < NFILES; i++) {
        sprintf(path, "/small%d", i);
        unlink_path(path);
    }
    return NFILES;
}


static double sync_writes(void) {
    int fd = open_file("/log", O_CREAT | O_WRONLY);
    for (int i = 0; i < NSYNCS; i++) {
        write_at(fd, 100, i * 100);
        sync_file(fd);
    }
    close_file(fd);
    return NSYNCS;
}


static const struct {
    const char *name, *unit;
    void (*prepare)(void);      // not timed
    double (*run)(void);
} jobs[] = {
    {"write 64 MiB, fsync", "MiB/s", NULL, big_write},
    {"read it", "MiB/s", forget, big_read},
    {"read it again", "MiB/s", NULL, big_read},
    {"read 4 KiB at random", "reads/s", forget, random_read},
    {"create 1000 files", "files/s", NULL, create_files},
    {"stat them", "files/s", NULL, stat_files},
    {"delete them", "files/s", NULL, delete_files},
    {"write 100 bytes, fsync", "times/s", NULL, sync_writes},
};
#define NJOBS ((int)(sizeof(jobs) / sizeof(jobs[0])))


static double seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}


static int compare(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}


int main(int argc, char *argv[]) {
    direct = argc == 3 && strcmp(argv[1], "-d") == 0;
    if (argc != 2 && !direct) {
        fprintf(stderr, "usage: %s DIRECTORY | -d IMAGE\n", argv[0]);
        return 2;
    }
    if (direct) {
        check(disk_open(&disk, argv[2], O_RDWR), argv[2]);
        check(fs_mount(&fs, &disk), "mount");
        check(fs_mark_mounted(&fs), "mount");
    } else {
        check(chdir(argv[1]), argv[1]);
    }

    // Contents that can't be compressed: the disk under us may try
    srand(1);
    for (int i = 0; i < CHUNK; i++)
        data[i] = rand() >> 8;

    static double speed[NJOBS][ROUNDS];
    for (int r = 0; r < ROUNDS; r++) {
        for (int j = 0; j < NJOBS; j++) {
            if (jobs[j].prepare != NULL)
                jobs[j].prepare();
            double start = seconds();
            double amount = jobs[j].run();
            speed[j][r] = amount / (seconds() - start);
        }
        unlink_path("/big");
        unlink_path("/log");
    }

    printf("%-24s %10s %10s %10s\n", "", "median", "slowest", "fastest");
    for (int j = 0; j < NJOBS; j++) {
        qsort(speed[j], ROUNDS, sizeof(double), compare);
        printf("%-24s %10.0f %10.0f %10.0f  %s\n", jobs[j].name, speed[j][ROUNDS / 2],
               speed[j][0], speed[j][ROUNDS - 1], jobs[j].unit);
    }
    if (direct) {
        fs_destroy(&fs);
        disk_close(&disk);
    }
    return 0;
}
