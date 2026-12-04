#define _XOPEN_SOURCE 700
#include "newfs.h"
#include "bonus.h"
#include <stdbool.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <time.h>

enum {
    SECTOR = 512, BLOCK = 1024, MAX_DISK_BLOCKS = 80 * 1024,
    INODE_MAP_BLOCK = 1, DATA_MAP_BLOCK = 2,
    INODE_BLOCKS = 128, MAX_DATA_MAP_BLOCKS = MAX_DISK_BLOCKS / (BLOCK * 8),
    INODES = 1024, ROOT = 0, DIRECT = 6, INDIRECT = 8,
    POINTERS = BLOCK / sizeof(uint32_t), MAX_BLOCKS = DIRECT + INDIRECT * POINTERS,
    MAX_FILE_SIZE = MAX_BLOCKS * BLOCK,
};

#define DISK_MAGIC UINT32_C(0x4e465335)

/* Fixed-width records only. Block pointers are data-region indexes plus one. */
struct disk_super {
    uint32_t magic, version, block_size, blocks, root, inode_count;
    uint32_t super_offset, super_blocks;
    uint32_t inode_map_offset, inode_map_blocks, data_map_offset, data_map_blocks;
    uint32_t inode_offset, inode_blocks, data_offset, data_blocks;
};

static struct disk_super disk_layout(unsigned blocks)
{
    unsigned bitmap_blocks = (blocks + BLOCK * 8 - 1) / (BLOCK * 8);
    unsigned inode_offset = DATA_MAP_BLOCK + bitmap_blocks;
    unsigned data_offset = inode_offset + INODE_BLOCKS;
    return (struct disk_super){
        DISK_MAGIC, 1, BLOCK, blocks, ROOT, INODES,
        0, 1, INODE_MAP_BLOCK, 1, DATA_MAP_BLOCK, bitmap_blocks,
        inode_offset, INODE_BLOCKS, data_offset, blocks - data_offset,
    };
}

struct disk_inode {
    int64_t atime, mtime, ctime;
    uint32_t size, mode, links, uid, gid, parent;
    uint32_t direct[DIRECT], indirect[INDIRECT];
    uint32_t reserved[6];
};

struct disk_dentry {
    char name[MAX_NAME_LEN];
    uint32_t ino;
};

enum { ENTRIES_PER_BLOCK = BLOCK / sizeof(struct disk_dentry) };
_Static_assert(sizeof(struct disk_inode) == 128, "inode record size");
_Static_assert(sizeof(struct disk_inode) * INODES == INODE_BLOCKS * BLOCK,
               "inode table size");

union cached_block {
    char bytes[BLOCK];
    uint32_t pointers[POINTERS];
    struct disk_dentry entries[ENTRIES_PER_BLOCK];
};

static struct {
    int fd;
    bool ready;
    bool new_image;
    struct disk_super layout;
    unsigned char inode_map[BLOCK], data_map[MAX_DATA_MAP_BLOCKS * BLOCK];
    struct disk_inode inodes[INODES];
    bool ino_loaded[INODES], ino_dirty[INODES];
    union cached_block data[MAX_DISK_BLOCKS];
    bool data_loaded[MAX_DISK_BLOCKS], data_dirty[MAX_DISK_BLOCKS];
} fs;

static int disk_transfer(size_t offset, void *buffer, size_t length, bool write)
{
    char *cursor = buffer;
    while (length) {
        char sector[SECTOR];
        size_t within = offset % SECTOR;
        size_t part = SECTOR - within;
        if (part > length)
            part = length;
        if (ddriver_seek(fs.fd, offset - within, SEEK_SET) < 0)
            return -EIO;
        if (!write || part != SECTOR) {
            if (ddriver_read(fs.fd, sector, SECTOR) != SECTOR)
                return -EIO;
        }
        if (write) {
            memcpy(sector + within, cursor, part);
            if (part != SECTOR && ddriver_seek(fs.fd, offset - within, SEEK_SET) < 0)
                return -EIO;
            if (ddriver_write(fs.fd, sector, SECTOR) != SECTOR)
                return -EIO;
        } else {
            memcpy(cursor, sector + within, part);
        }
        offset += part;
        cursor += part;
        length -= part;
    }
    return 0;
}

static bool marked(const unsigned char *map, unsigned index)
{
    return (map[index / 8] & (1u << (index % 8))) != 0;
}

static void mark(unsigned char *map, unsigned index, bool used)
{
    unsigned char bit = 1u << (index % 8);
    if (used)
        map[index / 8] |= bit;
    else
        map[index / 8] &= (unsigned char)~bit;
}

static int reserve(unsigned char *map, unsigned limit)
{
    for (unsigned index = 0; index < limit; ++index) {
        if (!marked(map, index)) {
            mark(map, index, true);
            return index;
        }
    }
    return -ENOSPC;
}

static int inode_get(unsigned ino, struct disk_inode **out)
{
    if (ino >= INODES || !marked(fs.inode_map, ino))
        return -EIO;
    if (!fs.ino_loaded[ino]) {
        size_t offset = fs.layout.inode_offset * BLOCK + ino * sizeof(fs.inodes[ino]);
        CHECK(disk_transfer(offset, &fs.inodes[ino], sizeof(fs.inodes[ino]), false));
        fs.ino_loaded[ino] = true;
    }
    *out = &fs.inodes[ino];
    return 0;
}

static int data_get(unsigned pointer, union cached_block **out)
{
    if (!pointer || pointer > fs.layout.data_blocks || !marked(fs.data_map, pointer - 1))
        return -EIO;
    unsigned index = pointer - 1;
    if (!fs.data_loaded[index]) {
        CHECK(disk_transfer((fs.layout.data_offset + index) * BLOCK,
                            fs.data[index].bytes, BLOCK, false));
        fs.data_loaded[index] = true;
    }
    *out = &fs.data[index];
    return 0;
}

static int data_alloc(void)
{
    int index = reserve(fs.data_map, fs.layout.data_blocks);
    if (index < 0)
        return index;
    memset(&fs.data[index], 0, BLOCK);
    fs.data_loaded[index] = true;
    fs.data_dirty[index] = true;
    return index + 1;
}

static void data_drop(unsigned pointer)
{
    mark(fs.data_map, pointer - 1, false);
    fs.data_dirty[pointer - 1] = false;
}

/* Dense files and directories share the same logical-block translator. */
static int mapped_block(struct disk_inode *inode, unsigned logical, bool allocate,
                        unsigned *physical)
{
    if (logical >= MAX_BLOCKS)
        return -EFBIG;
    uint32_t *slot;
    unsigned indirect_index = 0;
    unsigned table = 0;
    bool new_table = false;
    if (logical < DIRECT) {
        slot = &inode->direct[logical];
    } else {
        indirect_index = (logical - DIRECT) / POINTERS;
        table = inode->indirect[indirect_index];
        if (!table) {
            if (!allocate)
                return -EIO;
            int result = data_alloc();
            if (result < 0)
                return result;
            table = result;
            new_table = true;
        }
        union cached_block *block;
        CHECK(data_get(table, &block));
        slot = &block->pointers[(logical - DIRECT) % POINTERS];
    }
    if (!*slot && allocate) {
        int result = data_alloc();
        if (result < 0) {
            if (new_table)
                data_drop(table);
            return result;
        }
        *slot = result;
        if (table) {
            inode->indirect[indirect_index] = table;
            fs.data_dirty[table - 1] = true;
        }
    }
    if (!*slot)
        return -EIO;
    *physical = *slot;
    return 0;
}

static int release_last_block(struct disk_inode *inode, unsigned logical)
{
    unsigned physical;
    CHECK(mapped_block(inode, logical, false, &physical));
    if (logical < DIRECT) {
        inode->direct[logical] = 0;
    } else {
        unsigned index = (logical - DIRECT) / POINTERS;
        unsigned slot = (logical - DIRECT) % POINTERS;
        unsigned table = inode->indirect[index];
        union cached_block *block;
        CHECK(data_get(table, &block));
        block->pointers[slot] = 0;
        if (slot == 0) {
            inode->indirect[index] = 0;
            data_drop(table);
        } else {
            fs.data_dirty[table - 1] = true;
        }
    }
    data_drop(physical);
    return 0;
}

static unsigned block_count(const struct disk_inode *inode)
{
    unsigned per_block = S_ISDIR(inode->mode) ? ENTRIES_PER_BLOCK : BLOCK;
    return (inode->size + per_block - 1) / per_block;
}

static int resize_blocks(struct disk_inode *inode, unsigned before, unsigned after)
{
    if (after > MAX_BLOCKS)
        return -EFBIG;
    for (unsigned logical = before; logical < after; ++logical) {
        unsigned physical;
        int status = mapped_block(inode, logical, true, &physical);
        if (status < 0) {
            while (logical > before)
                release_last_block(inode, --logical);
            return status;
        }
    }
    while (before > after)
        CHECK(release_last_block(inode, --before));
    return 0;
}

static void init_inode(unsigned ino, mode_t mode, unsigned parent)
{
    const struct fuse_context *ctx = ino == ROOT ? NULL : fuse_get_context();
    int64_t now = time(NULL);
    fs.inodes[ino] = (struct disk_inode) {
        .atime = now, .mtime = now, .ctime = now, .mode = mode,
        .links = ino == ROOT ? 2 : 1, .parent = parent,
        .uid = ctx ? ctx->uid : getuid(), .gid = ctx ? ctx->gid : getgid(),
    };
    fs.ino_loaded[ino] = fs.ino_dirty[ino] = true;
}

static int flush_image(void)
{
    for (unsigned i = 0; i < fs.layout.data_blocks; ++i) {
        if (fs.data_dirty[i]) {
            CHECK(disk_transfer((fs.layout.data_offset + i) * BLOCK,
                                fs.data[i].bytes, BLOCK, true));
            fs.data_dirty[i] = false;
        }
    }
    for (unsigned i = 0; i < INODES; ++i) {
        if (fs.ino_dirty[i]) {
            CHECK(disk_transfer(fs.layout.inode_offset * BLOCK + i * sizeof(fs.inodes[i]),
                                &fs.inodes[i], sizeof(fs.inodes[i]), true));
            fs.ino_dirty[i] = false;
        }
    }
    CHECK(disk_transfer(INODE_MAP_BLOCK * BLOCK, fs.inode_map, BLOCK, true));
    CHECK(disk_transfer(DATA_MAP_BLOCK * BLOCK, fs.data_map, fs.layout.data_map_blocks * BLOCK, true));
    if (fs.new_image) {
        struct disk_super super = fs.layout;
        CHECK(disk_transfer(0, &super, sizeof(super), true));
        fs.new_image = false;
    }
    return fsync(fs.fd) == 0 ? 0 : -errno;
}

static int mount_image(char *device)
{
    fs.fd = ddriver_open(device);
    if (fs.fd < 0)
        return fs.fd;
    if (flock(fs.fd, LOCK_EX | LOCK_NB) < 0)
        return -errno;
    int io, capacity;
    CHECK(ddriver_ioctl(fs.fd, IOC_REQ_DEVICE_IO_SZ, &io));
    CHECK(ddriver_ioctl(fs.fd, IOC_REQ_DEVICE_SIZE, &capacity));
    if (io != SECTOR || capacity % BLOCK || capacity / BLOCK > MAX_DISK_BLOCKS ||
        capacity / BLOCK < 4096)
        return -EINVAL;
    fs.layout = disk_layout(capacity / BLOCK);
    struct disk_super super;
    CHECK(disk_transfer(0, &super, sizeof(super), false));
    const struct disk_super empty = {0};
    if (!memcmp(&super, &empty, sizeof(super))) {
        fs.new_image = true;
        mark(fs.inode_map, ROOT, true);
        init_inode(ROOT, S_IFDIR | 0755, ROOT);
        fs.inodes[ROOT].uid = getuid();
        fs.inodes[ROOT].gid = getgid();
        CHECK(flush_image());
    } else if (memcmp(&super, &fs.layout, sizeof(super))) {
        return -EINVAL;
    } else {
        CHECK(disk_transfer(INODE_MAP_BLOCK * BLOCK, fs.inode_map, BLOCK, false));
        CHECK(disk_transfer(DATA_MAP_BLOCK * BLOCK, fs.data_map, fs.layout.data_map_blocks * BLOCK, false));
        struct disk_inode *root;
        CHECK(inode_get(ROOT, &root));
        if (!S_ISDIR(root->mode))
            return -EIO;
    }
    fs.ready = true;
    return 0;
}

static void close_image(void)
{
    if (fs.fd < 0)
        return;
    if (fs.ready) {
        int status = flush_image();
        if (status < 0)
            fprintf(stderr, "newfs: flush failed: %s\n", strerror(-status));
    }
    ddriver_close(fs.fd);
    fs.fd = -1;
    fs.ready = false;
}

void *newfs_init(struct fuse_conn_info *connection)
{
    (void)connection;
    return NULL;
}

void newfs_destroy(void *data)
{
    (void)data;
    close_image();
}

static int dir_entry(struct disk_inode *directory, unsigned position, bool dirty,
                     struct disk_dentry **entry)
{
    unsigned block;
    CHECK(mapped_block(directory, position / ENTRIES_PER_BLOCK, false, &block));
    union cached_block *cached;
    CHECK(data_get(block, &cached));
    if (dirty)
        fs.data_dirty[block - 1] = true;
    *entry = &cached->entries[position % ENTRIES_PER_BLOCK];
    return 0;
}

static int dir_find(unsigned parent, const char *name, unsigned *position, unsigned *ino)
{
    struct disk_inode *directory;
    CHECK(inode_get(parent, &directory));
    if (!S_ISDIR(directory->mode))
        return -ENOTDIR;
    for (unsigned i = 0; i < directory->size; ++i) {
        struct disk_dentry *entry;
        CHECK(dir_entry(directory, i, false, &entry));
        if (strncmp(entry->name, name, sizeof(entry->name)) == 0) {
            if (position)
                *position = i;
            *ino = entry->ino;
            return 0;
        }
    }
    return -ENOENT;
}

/* With leaf != NULL, stop at the final parent and return the final component. */
static int lookup(const char *path, unsigned *ino, char *leaf)
{
    if (!fs.ready || !path || path[0] != '/')
        return -EINVAL;
    unsigned current = ROOT;
    const char *start = path + 1;
    for (;;) {
        start += strspn(start, "/");
        if (!*start)
            break;
        size_t length = strcspn(start, "/");
        if (length >= MAX_NAME_LEN)
            return -ENAMETOOLONG;
        char name[MAX_NAME_LEN];
        memcpy(name, start, length);
        name[length] = '\0';
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            return -EINVAL;
        start += length;
        if (leaf && !start[strspn(start, "/")]) {
            strcpy(leaf, name);
            *ino = current;
            return 0;
        }
        CHECK(dir_find(current, name, NULL, &current));
    }
    *ino = current;
    return leaf ? -EBUSY : 0;
}

static void changed(unsigned ino)
{
    fs.inodes[ino].ctime = time(NULL);
    fs.ino_dirty[ino] = true;
}

static void modified(unsigned ino)
{
    changed(ino);
    fs.inodes[ino].mtime = fs.inodes[ino].ctime;
}

static int dir_append(unsigned parent, const char *name, unsigned ino)
{
    struct disk_inode *directory = &fs.inodes[parent];
    unsigned before = block_count(directory);
    unsigned after = directory->size / ENTRIES_PER_BLOCK + 1;
    CHECK(resize_blocks(directory, before, after));
    struct disk_dentry *entry;
    int status = dir_entry(directory, directory->size, true, &entry);
    if (status < 0) {
        resize_blocks(directory, after, before);
        return status;
    }
    *entry = (struct disk_dentry){ .ino = ino };
    strcpy(entry->name, name);
    ++directory->size;
    modified(parent);
    return 0;
}

static int dir_remove(unsigned parent, unsigned position)
{
    struct disk_inode *directory = &fs.inodes[parent];
    struct disk_dentry *entry, *last;
    CHECK(dir_entry(directory, position, true, &entry));
    CHECK(dir_entry(directory, directory->size - 1, true, &last));
    unsigned before = block_count(directory);
    *entry = *last;
    memset(last, 0, sizeof(*last));
    --directory->size;
    CHECK(resize_blocks(directory, before, block_count(directory)));
    modified(parent);
    return 0;
}

static int create_node(const char *path, mode_t mode)
{
    unsigned parent, existing;
    char name[MAX_NAME_LEN];
    CHECK(lookup(path, &parent, name));
    int status = dir_find(parent, name, NULL, &existing);
    if (status != -ENOENT)
        return status == 0 ? -EEXIST : status;
    int ino = reserve(fs.inode_map, INODES);
    if (ino < 0)
        return ino;
    status = dir_append(parent, name, ino);
    if (status < 0) {
        mark(fs.inode_map, ino, false);
        return status;
    }
    init_inode(ino, mode, parent);
    return 0;
}

int newfs_mkdir(const char *path, mode_t mode)
{
    return create_node(path, S_IFDIR | (mode & 0777));
}

int newfs_mknod(const char *path, mode_t mode, dev_t device)
{
    (void)device;
    if ((mode & S_IFMT) && !S_ISREG(mode))
        return -EOPNOTSUPP;
    return create_node(path, S_IFREG | (mode & 0777));
}

static int path_inode(const char *path, unsigned *ino, struct disk_inode **inode)
{
    CHECK(lookup(path, ino, NULL));
    return inode_get(*ino, inode);
}

int newfs_getattr(const char *path, struct stat *st)
{
    unsigned ino;
    struct disk_inode *inode;
    CHECK(path_inode(path, &ino, &inode));
    memset(st, 0, sizeof(*st));
    st->st_ino = ino + 1;
    st->st_mode = inode->mode;
    st->st_nlink = inode->links;
    st->st_uid = inode->uid;
    st->st_gid = inode->gid;
    st->st_size = S_ISDIR(inode->mode) ? inode->size * sizeof(struct disk_dentry) : inode->size;
    st->st_blksize = BLOCK;
    unsigned blocks = block_count(inode);
    unsigned indirect = blocks > DIRECT ? (blocks - DIRECT + POINTERS - 1) / POINTERS : 0;
    st->st_blocks = 2 * (blocks + indirect);
    st->st_atime = inode->atime;
    st->st_mtime = inode->mtime;
    st->st_ctime = inode->ctime;
    return 0;
}

int newfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                   struct fuse_file_info *fi)
{
    (void)fi;
    unsigned ino;
    struct disk_inode *inode;
    CHECK(path_inode(path, &ino, &inode));
    if (!S_ISDIR(inode->mode))
        return -ENOTDIR;
    if (offset < 0)
        return -EINVAL;
    for (off_t i = offset; i < inode->size; ++i) {
        struct disk_dentry *entry;
        CHECK(dir_entry(inode, i, false, &entry));
        if (!memchr(entry->name, '\0', sizeof(entry->name)))
            return -EIO;
        if (filler(buf, entry->name, NULL, i + 1))
            break;
    }
    return 0;
}

int newfs_utimens(const char *path, const struct timespec times[2])
{
    unsigned ino;
    struct disk_inode *inode;
    CHECK(path_inode(path, &ino, &inode));
    int64_t now = time(NULL);
    if (!times || times[0].tv_nsec != UTIME_OMIT)
        inode->atime = !times || times[0].tv_nsec == UTIME_NOW ? now : times[0].tv_sec;
    if (!times || times[1].tv_nsec != UTIME_OMIT)
        inode->mtime = !times || times[1].tv_nsec == UTIME_NOW ? now : times[1].tv_sec;
    changed(ino);
    return 0;
}

static int regular_file(const char *path, unsigned *ino, struct disk_inode **inode)
{
    CHECK(path_inode(path, ino, inode));
    return S_ISREG((*inode)->mode) ? 0 : -EISDIR;
}

static int file_transfer(struct disk_inode *inode, size_t offset, void *buffer,
                         size_t count, bool write)
{
    char *cursor = buffer;
    while (count) {
        unsigned physical;
        CHECK(mapped_block(inode, offset / BLOCK, false, &physical));
        union cached_block *block;
        CHECK(data_get(physical, &block));
        size_t within = offset % BLOCK;
        size_t part = BLOCK - within;
        if (part > count)
            part = count;
        if (write) {
            memcpy(block->bytes + within, cursor, part);
            fs.data_dirty[physical - 1] = true;
        } else {
            memcpy(cursor, block->bytes + within, part);
        }
        offset += part;
        cursor += part;
        count -= part;
    }
    return 0;
}

int newfs_read(const char *path, char *buf, size_t size, off_t offset,
                struct fuse_file_info *fi)
{
    (void)fi;
    unsigned ino;
    struct disk_inode *inode;
    CHECK(regular_file(path, &ino, &inode));
    if (offset < 0)
        return -EINVAL;
    if (offset >= inode->size)
        return 0;
    if (size > inode->size - (size_t)offset)
        size = inode->size - (size_t)offset;
    CHECK(file_transfer(inode, offset, buf, size, false));
    return size;
}

int newfs_write(const char *path, const char *buf, size_t size, off_t offset,
                 struct fuse_file_info *fi)
{
    (void)fi;
    unsigned ino;
    struct disk_inode *inode;
    CHECK(regular_file(path, &ino, &inode));
    if (offset < 0)
        return -EINVAL;
    if (!size)
        return 0;
    if (offset > MAX_FILE_SIZE || size > MAX_FILE_SIZE - (size_t)offset)
        return -EFBIG;
    unsigned before = block_count(inode);
    size_t end = (size_t)offset + size;
    unsigned after = end > inode->size ? (end + BLOCK - 1) / BLOCK : before;
    CHECK(resize_blocks(inode, before, after));
    int status = file_transfer(inode, offset, (void *)buf, size, true);
    if (status < 0) {
        resize_blocks(inode, after, before);
        return status;
    }
    if (end > inode->size)
        inode->size = end;
    modified(ino);
    return size;
}

int newfs_truncate(const char *path, off_t length)
{
    unsigned ino;
    struct disk_inode *inode;
    CHECK(regular_file(path, &ino, &inode));
    if (length < 0)
        return -EINVAL;
    if (length > MAX_FILE_SIZE)
        return -EFBIG;
    if (length < inode->size && length % BLOCK) {
        const char zero[BLOCK] = {0};
        CHECK(file_transfer(inode, length, (void *)zero, BLOCK - length % BLOCK, true));
    }
    CHECK(resize_blocks(inode, block_count(inode), (length + BLOCK - 1) / BLOCK));
    inode->size = length;
    modified(ino);
    return 0;
}

int newfs_open(const char *path, struct fuse_file_info *fi)
{
    (void)fi;
    unsigned ino;
    struct disk_inode *inode;
    return regular_file(path, &ino, &inode);
}

int newfs_opendir(const char *path, struct fuse_file_info *fi)
{
    (void)fi;
    unsigned ino;
    struct disk_inode *inode;
    CHECK(path_inode(path, &ino, &inode));
    return S_ISDIR(inode->mode) ? 0 : -ENOTDIR;
}

static int newfs_chmod(const char *path, mode_t mode)
{
    unsigned ino;
    struct disk_inode *inode;
    CHECK(path_inode(path, &ino, &inode));
    inode->mode = (inode->mode & S_IFMT) | (mode & 0777);
    changed(ino);
    return 0;
}

static int drop_link(unsigned ino)
{
    struct disk_inode *inode = &fs.inodes[ino];
    if (inode->links > 1) {
        --inode->links;
        changed(ino);
        return 0;
    }
    CHECK(resize_blocks(inode, block_count(inode), 0));
    memset(inode, 0, sizeof(*inode));
    mark(fs.inode_map, ino, false);
    fs.ino_dirty[ino] = true;
    return 0;
}

static int remove_node(const char *path, bool directory)
{
    unsigned parent, position, ino;
    char name[MAX_NAME_LEN];
    CHECK(lookup(path, &parent, name));
    CHECK(dir_find(parent, name, &position, &ino));
    struct disk_inode *inode;
    CHECK(inode_get(ino, &inode));
    if (directory != (bool)S_ISDIR(inode->mode))
        return directory ? -ENOTDIR : -EISDIR;
    if (directory && inode->size)
        return -ENOTEMPTY;
    CHECK(dir_remove(parent, position));
    return drop_link(ino);
}

int newfs_unlink(const char *path)
{
    return remove_node(path, false);
}

int newfs_rmdir(const char *path)
{
    return remove_node(path, true);
}

int newfs_link(const char *source, const char *target)
{
    unsigned ino, parent, existing;
    struct disk_inode *inode;
    CHECK(path_inode(source, &ino, &inode));
    if (S_ISDIR(inode->mode))
        return -EPERM;
    char name[MAX_NAME_LEN];
    CHECK(lookup(target, &parent, name));
    int status = dir_find(parent, name, NULL, &existing);
    if (status != -ENOENT)
        return status == 0 ? -EEXIST : status;
    CHECK(dir_append(parent, name, ino));
    ++inode->links;
    changed(ino);
    return 0;
}

/* Replace an existing directory entry with a hard link in one callback. */
int newfs_replace_link(const char *source, const char *target)
{
    unsigned ino, parent, old_ino, position;
    struct disk_inode *inode, *old;
    char name[MAX_NAME_LEN];
    CHECK(regular_file(source, &ino, &inode));
    CHECK(lookup(target, &parent, name));
    CHECK(dir_find(parent, name, &position, &old_ino));
    CHECK(inode_get(old_ino, &old));
    if (!S_ISREG(old->mode))
        return -EISDIR;
    if (old_ino == ino)
        return 0;
    struct disk_dentry *entry;
    CHECK(dir_entry(&fs.inodes[parent], position, true, &entry));
    entry->ino = ino;
    ++inode->links;
    changed(ino);
    modified(parent);
    return drop_link(old_ino);
}

int newfs_rename(const char *from, const char *to)
{
    unsigned parent, target_parent, position, target_pos, ino, target;
    char name[MAX_NAME_LEN], target_name[MAX_NAME_LEN];
    CHECK(lookup(from, &parent, name));
    CHECK(lookup(to, &target_parent, target_name));
    CHECK(dir_find(parent, name, &position, &ino));
    struct disk_inode *inode;
    CHECK(inode_get(ino, &inode));
    bool directory = S_ISDIR(inode->mode);
    if (directory) {
        unsigned ancestor = target_parent;
        while (ancestor != ROOT) {
            if (ancestor == ino)
                return -EINVAL;
            struct disk_inode *entry;
            CHECK(inode_get(ancestor, &entry));
            ancestor = entry->parent;
        }
    }
    int status = dir_find(target_parent, target_name, &target_pos, &target);
    if (status == 0) {
        if (target == ino)
            return 0;
        struct disk_inode *old;
        CHECK(inode_get(target, &old));
        if (directory != (bool)S_ISDIR(old->mode))
            return directory ? -ENOTDIR : -EISDIR;
        if (directory && old->size)
            return -ENOTEMPTY;
        struct disk_dentry *entry;
        CHECK(dir_entry(&fs.inodes[target_parent], target_pos, true, &entry));
        entry->ino = ino;
        CHECK(drop_link(target));
    } else if (status != -ENOENT) {
        return status;
    } else if (parent == target_parent) {
        struct disk_dentry *entry;
        CHECK(dir_entry(&fs.inodes[parent], position, true, &entry));
        strcpy(entry->name, target_name);
        modified(parent);
        changed(ino);
        return 0;
    } else {
        CHECK(dir_append(target_parent, target_name, ino));
    }
    CHECK(dir_remove(parent, position));
    modified(target_parent);
    if (directory)
        inode->parent = target_parent;
    changed(ino);
    return 0;
}

static int newfs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path;
    (void)datasync;
    (void)fi;
    return flush_image();
}

static struct fuse_operations operations = {
    .init = newfs_init, .destroy = newfs_destroy,
    .mkdir = newfs_mkdir, .mknod = newfs_mknod, .getattr = newfs_getattr,
    .readdir = newfs_readdir, .utimens = newfs_utimens,
    .open = newfs_open, .opendir = newfs_opendir,
    .read = newfs_read, .write = newfs_write, .truncate = newfs_truncate,
    .unlink = newfs_unlink, .rmdir = newfs_rmdir, .link = newfs_link,
    .rename = newfs_rename, .chmod = newfs_chmod, .fsync = newfs_fsync,
};

struct options { char *device; };
static const struct fuse_opt options[] = {
    { "--device=%s", offsetof(struct options, device), 1 },
    FUSE_OPT_END
};

int main(int argc, char **argv)
{
    fs.fd = -1;
    struct options opt = {0};
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    int status = fuse_opt_parse(&args, &opt, options, NULL);
    /* The emulated disk has a shared seek cursor and cache. Serialize callbacks. */
    if (status == 0)
        status = fuse_opt_add_arg(&args, "-s");
    if (status == 0)
        status = fuse_opt_add_arg(&args, "-ouse_ino,default_permissions");
    if (status == 0)
        status = bonus_register(&operations);
    if (status == 0)
        status = mount_image(opt.device);
    if (status < 0) {
        fprintf(stderr, "newfs: setup failed: %s\n", strerror(-status));
    } else {
        status = fuse_main(args.argc, args.argv, &operations, NULL);
    }
    close_image();
    free(opt.device);
    fuse_opt_free_args(&args);
    return status ? 1 : 0;
}
