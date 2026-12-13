#define FUSE_USE_VERSION 31

#include <errno.h>
#include <fuse.h>
#include <string.h>
#include <sys/stat.h>

static const char *hello_path = "/hello";
static const char *hello_text = "Hello from minifs!\n";


static int minifs_getattr(
    const char *path, 
    struct stat *st, 
    struct fuse_file_info *fi
) {
    (void)fi;
    memset(st, 0, sizeof(*st));

    if (strcmp(path, "/") == 0) {
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
        return 0;
    }
    if (strcmp(path, hello_path) == 0) {
        st->st_mode = S_IFREG | 0444;
        st->st_nlink = 1;
        st->st_size = strlen(hello_text);
        return 0;
    }
    return -ENOENT;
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

    if (strcmp(path, "/") != 0) {
        return -ENOENT;
    }

    filler(buf, ".", NULL, 0, 0);
    filler(buf, "..", NULL, 0, 0);
    filler(buf, hello_path + 1, NULL, 0, 0);
    return 0;
}


static int minifs_open(
    const char *path, 
    struct fuse_file_info *fi
) {
    if (strcmp(path, hello_path) != 0)
        return -ENOENT;
    if ((fi->flags & O_ACCMODE) != O_RDONLY)
        return -EACCES;
    return 0;
}


static int minifs_read(
    const char *path, 
    char *buf, 
    size_t size, 
    off_t offset, 
    struct fuse_file_info *fi
) {
    (void)fi;
    if (strcmp(path, hello_path) != 0)
        return -ENOENT;
    
    size_t len = strlen(hello_text);
    if ((size_t)offset >= len)
        return 0;
    if (offset + size > len)
        size = len - offset;
    memcpy(buf, hello_text + offset, size);
    return size;
}


static const struct fuse_operations minifs_ops = {
    .getattr = minifs_getattr,
    .readdir = minifs_readdir,
    .open    = minifs_open,
    .read    = minifs_read,
};


int main(int argc, char *argv[]) {
    return fuse_main(argc, argv, &minifs_ops, NULL);
}