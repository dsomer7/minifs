// mkfs.minifs: create a disk image and write an empty filesystem onto it.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fs.h"


// "64M" -> 67108864. Suffixes K, M and G; no suffix means bytes. Returns -1 if 's' isn't a size.
static long long parse_size(const char *s) {
    char *end;
    long long n = strtoll(s, &end, 10);
    if (end == 0 || n <= 0)
        return -1;
    switch(*end) {
    case 'K': n *= 1024LL; end++; break;
    case 'M': n *= 1024LL * 1024; end++; break;
    case 'G': n *= 1024LL * 1024 * 1024; end++; break;
    }
    return *end == '\0' ? n : -1;
}


// Print one region of the layout: blocks first to end - 1.
static void region(const char *name, uint32_t first, uint32_t end) {
    printf("  %-13s blocks %u-%u (%u)\n", name, first, end - 1, end - first);
}

int main(int argc, char *argv[]) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s IMAGE SIZE   (SIZE like 64M or 1G)\n",
                argv[0]);
        return 1;
    }
    const char *path = argv[1];
    long long size = parse_size(argv[2]);
    if (size < 0 || size / FS_BLOCK_SIZE > UINT32_MAX) {
        fprintf(stderr, "%s: not a size I can use: %s\n", argv[0], argv[2]);
        return 1;
    }

    struct disk disk;
    struct fs_super sb;
    int ret = disk_create(&disk, path, size / FS_BLOCK_SIZE);
    if (ret < 0) {
        fprintf(stderr, "%s: %s\n", path, strerror(-ret));
        return 1;
    }
    ret = fs_format(&disk, &sb);
    disk_close(&disk);
    if (ret < 0) {
        fprintf(stderr, "%s: %s\n", path, strerror(-ret));
        return 1;
    }

    printf("%s: %u blocks of %u bytes, %u inodes\n", path, sb.nblocks,
           sb.block_size, sb.ninodes);
    region("superblock", 0, sb.inode_bitmap);
    region("inode bitmap", sb.inode_bitmap, sb.block_bitmap);
    region("block bitmap", sb.block_bitmap, sb.inode_table);
    region("inode table", sb.inode_table, sb.journal);
    region("journal", sb.journal, sb.data_start);
    region("data", sb.data_start, sb.nblocks);
    return 0;
}
