#define FUSE_USE_VERSION 31

#include <errno.h>
#include <fuse.h>
#include <stdio.h>
#include <string.h>

#include "fs.h"

static struct fs fs;

static void *minifs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->use_ino = 1; /* report our inode numbers, not libfuse's own */
    return NULL;
}

static int minifs_getattr(const char *path, struct stat *st,
                          struct fuse_file_info *fi)
{
    (void)fi;
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;
    fs_stat(&fs, ino, st);
    return 0;
}

static int minifs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                          off_t offset, struct fuse_file_info *fi,
                          enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);
    struct fs_dirent de;
    for (off_t off = 0; fs_read(&fs, ino, &de, sizeof(de), off) > 0;
         off += sizeof(de)) {
        if (de.ino != 0)
            filler(buf, de.name, NULL, 0, 0);
    }
    return 0;
}

static int minifs_open(const char *path, struct fuse_file_info *fi)
{
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;
    if ((fi->flags & O_ACCMODE) != O_RDONLY)
        return -EROFS; /* read-only, for now */
    fi->fh = ino;
    return 0;
}

static int minifs_read(const char *path, char *buf, size_t size, off_t offset,
                       struct fuse_file_info *fi)
{
    (void)path;
    return fs_read(&fs, fi->fh, buf, size, offset);
}

static const struct fuse_operations minifs_ops = {
    .init    = minifs_init,
    .getattr = minifs_getattr,
    .readdir = minifs_readdir,
    .open    = minifs_open,
    .read    = minifs_read,
};

static void add_file(const char *path, const char *text)
{
    int ino = fs_create(&fs, path, S_IFREG | 0644);
    if (ino < 0) {
        fprintf(stderr, "%s: %s\n", path, strerror(-ino));
        return;
    }
    fs_write(&fs, ino, text, strlen(text), 0);
}

int main(int argc, char *argv[])
{
    fs_init(&fs);
    fs_create(&fs, "/docs", S_IFDIR | 0755);
    add_file("/hello", "Hello from minifs!\n");
    add_file("/docs/notes.txt", "Inodes hold the data.\n"
                                "Directories hold the names.\n");
    return fuse_main(argc, argv, &minifs_ops, NULL);
}