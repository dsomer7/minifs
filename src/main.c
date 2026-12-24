#define FUSE_USE_VERSION 31

#include <errno.h>
#include <fcntl.h>
#include <fuse.h>
#include <stdio.h>
#include <string.h>

#include "fs.h"

static struct disk disk;
static struct fs fs;
static const char *image; // the disk image's path, from the command line
static int hard_remove;   // -o hard_remove: don't let libfuse hide deleted files
static enum atime_mode atime = ATIME_RELATIVE;  // -o strictatime or -o noatime
static int ordered;       // -o data=ordered: only metadata goes through the journal

static void *minifs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    conn->max_write = 128 * 1024;   // no bigger, so that a write always fits into a transaction
    cfg->use_ino = 1; // report our inode numbers, not libfuse's own
    cfg->attr_timeout = 0; // a file with two names: the kernel can't tell what's stale
    cfg->auto_cache = atime != ATIME_STRICT; // keep the contents of files in memory between two opens
    cfg->hard_remove = hard_remove;
    // FUSE calls this only after a successful mount
    int ret = fs_mark_mounted(&fs);
    if (ret < 0) {
        fprintf(stderr, "%s: %s\n", image, strerror(-ret));
        fuse_exit(fuse_get_context()->fuse);
    }
    return NULL;
}

// Every operation that can change something ends here, whatever its result
static int end_op(int ret) {
    int err = fs_end_op(&fs);
    return err < 0 && ret >= 0 ? err : ret;
}


// The inode an operation is about. An open file has its number in fi->fh, and
// may have no path any more: then 'path' is NULL
static int find_inode(const char *path, struct fuse_file_info *fi) {
    if (fi != NULL)
        return fi->fh;
    return fs_lookup(&fs, path);
}


static int minifs_getattr(
    const char *path, 
    struct stat *st,
    struct fuse_file_info *fi
) {
    int ino = find_inode(path, fi);
    if (ino < 0)
        return ino;
    return fs_stat(&fs, ino, st);
}

static int minifs_readdir(
    const char *path, 
    void *buf, 
    fuse_fill_dir_t filler,
    off_t offset, 
    struct fuse_file_info *fi,
    enum fuse_readdir_flags flags
) {
    (void)offset;
    (void)fi;
    (void)flags;
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;

    struct fs_dirent des[FS_DIRENTS_PER_BLOCK];
    int n;
    for (off_t off = 0; (n = fs_read(&fs, ino, des, FS_BLOCK_SIZE, off)) > 0;
         off += FS_BLOCK_SIZE) {
        for (int i = 0; i < FS_DIRENTS_PER_BLOCK; i++) {
            if (des[i].ino != 0)
                filler(buf, des[i].name, NULL, 0, 0);
        }
    }
    return end_op(n < 0 ? n : fs_accessed(&fs, ino));
}


static int minifs_open(const char *path, struct fuse_file_info *fi
) {
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;
    if (fi->flags & O_TRUNC) {
        int ret = fs_truncate(&fs, ino, 0);
        if (ret < 0)
            return ret;
    }
    fi->fh = ino;
    return end_op(fs_open(&fs, ino));
}


// The last descriptor of an open file was closed
static int minifs_release(const char *path, struct fuse_file_info *fi) {
    (void)path;
    fs_release(&fs, fi->fh);
    return end_op(0);
}


static int minifs_read(
    const char *path, 
    char *buf, 
    size_t size, 
    off_t offset,
    struct fuse_file_info *fi
) {
    (void)path;
    int n = fs_read(&fs, fi->fh, buf, size, offset);
    if (n < 0)
        return n;
    int ret = fs_accessed(&fs, fi->fh);
    return end_op(ret < 0 ? ret : n);
}


// The user who made the system call we're answering
static struct owner caller(void) {
    struct fuse_context *ctx = fuse_get_context();
    return (struct owner){ctx->uid, ctx->gid};
}


static int minifs_create(
    const char *path, 
    mode_t mode, 
    struct fuse_file_info *fi
) {
    int ino = fs_create(&fs, path, S_IFREG | (mode & 07777), caller());
    if (ino < 0)
        return ino;
    fi->fh = ino;
    return end_op(fs_open(&fs, ino));
}


static int minifs_write(
    const char * path, 
    const char *buf, 
    size_t size, 
    off_t offset, 
    struct fuse_file_info *fi
) {
    (void)path;
    return end_op(fs_write(&fs, fi->fh, buf, size, offset));
}


static int minifs_truncate(
    const char *path, 
    off_t size, 
    struct fuse_file_info *fi
) {
    int ino = find_inode(path, fi);
    if (ino < 0)
        return ino;
    return end_op(fs_truncate(&fs, ino, size));
}


static int minifs_chmod(
    const char *path,
    mode_t mode,
    struct fuse_file_info *fi
) {
    int ino = find_inode(path, fi);
    if (ino < 0)
        return ino;
    return end_op(fs_chmod(&fs, ino, mode));
}


static int minifs_chown(
    const char *path,
    uid_t uid,
    gid_t gid,
    struct fuse_file_info *fi
) {
    int ino = find_inode(path, fi);
    if (ino < 0)
        return ino;
    return end_op(fs_chown(&fs, ino, uid, gid));
}


static int minifs_utimens(
    const char *path, 
    const struct timespec tv[2], 
    struct fuse_file_info *fi
) {
    int ino = find_inode(path, fi);
    if (ino < 0)
        return ino;
    return end_op(fs_set_times(&fs, ino, tv));
}


static int minifs_mkdir(const char *path, mode_t mode) {
    int ino = fs_create(&fs, path, S_IFDIR | (mode & 07777), caller());
    return end_op(ino < 0 ? ino : 0);
}


static int minifs_link(const char *from, const char *to) {
    return end_op(fs_link(&fs, from, to));
}


static int minifs_symlink(const char *target, const char *path) {
    return end_op(fs_symlink(&fs, target, path, caller()));
}


static int minifs_readlink(const char *path, char *buf, size_t size) {
    int ino = fs_lookup(&fs, path);
    if (ino < 0)
        return ino;
    int ret = fs_readlink(&fs, ino, buf, size);
    return end_op(ret < 0 ? ret : fs_accessed(&fs, ino));
}


static int minifs_unlink(const char *path) {
    return end_op(fs_unlink(&fs, path));
}


static int minifs_rmdir(const char *path) {
    return end_op(fs_rmdir(&fs, path));
}


static int minifs_rename(const char *from, const char *to, unsigned int flags) {
    return end_op(fs_rename(&fs, from, to, flags));
}


static int minifs_statfs(const char *path, struct statvfs *sv) {
    (void)path;
    return fs_statfs(&fs, sv);
}


static int minifs_fsync(
    const char *path,
    int datasync,
    struct fuse_file_info *fi
) {
    (void)path;
    (void)datasync;
    (void)fi;
    return fs_sync(&fs);
}


static void minifs_destroy(void *private_data) {
    (void)private_data;
    fs_destroy(&fs);
}


static const struct fuse_operations minifs_ops = {
    .init     = minifs_init,
    .getattr  = minifs_getattr,
    .readdir  = minifs_readdir,
    .open     = minifs_open,
    .release  = minifs_release,
    .read     = minifs_read,
    .create   = minifs_create,
    .write    = minifs_write,
    .truncate = minifs_truncate,
    .chmod    = minifs_chmod,
    .chown    = minifs_chown,
    .utimens  = minifs_utimens,
    .mkdir    = minifs_mkdir,
    .link     = minifs_link,
    .symlink  = minifs_symlink,
    .readlink = minifs_readlink,
    .unlink   = minifs_unlink,
    .rmdir    = minifs_rmdir,
    .rename   = minifs_rename,
    .statfs   = minifs_statfs,
    .fsync    = minifs_fsync,
    .fsyncdir = minifs_fsync,
    .destroy  = minifs_destroy,
};


// Called by fuse_opt_parse for every argument. Keep what's for us: the disk image,
// which is the first one that isn't an option, and our own options after -o.
// Everything else goes to libfuse
static int take_arg(
    void *data,
    const char *arg,
    int key,
    struct fuse_args *outargs
) {
    (void)data;
    (void)outargs;
    if (key == FUSE_OPT_KEY_NONOPT && image == NULL) {
        image = arg;
        return 0;   // used it: libfuse won't see it
    }
    if (key == FUSE_OPT_KEY_OPT && strcmp(arg, "hard_remove") == 0) {
        hard_remove = 1;
        return 0;
    }
    if (key == FUSE_OPT_KEY_OPT && strcmp(arg, "data=ordered") == 0) {
        ordered = 1;
        return 0;
    }
    if (key == FUSE_OPT_KEY_OPT && strcmp(arg, "strictatime") == 0) {
        atime = ATIME_STRICT;
        return 0;
    }
    if (key == FUSE_OPT_KEY_OPT && strcmp(arg, "noatime") == 0) {
        atime = ATIME_NEVER;
        return 0;
    }
    return 1;
}


int main(int argc, char *argv[]) {
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    fuse_opt_parse(&args, NULL, NULL, take_arg);
    fuse_opt_add_arg(&args, "-s");  // one thread
    fuse_opt_add_arg(&args, "-odefault_permissions");  // the kernel checks modes and owners
    if (image == NULL) {
        fprintf(stderr, "usage: %s IMAGE MOUNTPOINT [options]\n", argv[0]);
        return 1;
    }

    int ret = disk_open(&disk, image, O_RDWR);
    if (ret == 0)
        ret = fs_mount(&fs, &disk);
    if (ret < 0) {
        fprintf(stderr, "%s: %s\n", image, strerror(-ret));
        return 1;
    }
    fs.atime = atime;
    fs.ordered = ordered;
    if (fs.unclean)
        fprintf(stderr, "%s: was not unmounted cleanly; "
                        "%d blocks recovered from the journal\n", image, fs.recovered);
    ret = fuse_main(args.argc, args.argv, &minifs_ops, NULL);
    fuse_opt_free_args(&args);
    disk_close(&disk);
    fprintf(stderr, "minifs: %llu block reads, %llu block writes, "
                    "%llu cache hits\n", (unsigned long long)disk.reads,
            (unsigned long long)disk.writes, (unsigned long long)disk.hits);
    return ret;
}
