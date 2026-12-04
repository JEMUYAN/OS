#define _XOPEN_SOURCE 700
#define FUSE_USE_VERSION 26
#include <errno.h>
#include <fuse.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include "ddriver.h"

static int disk_fd;
static char filename[129];

static int load_dentry(void)
{
    int io_size, disk_size;
    char block[1024];
    if (ddriver_ioctl(disk_fd, IOC_REQ_DEVICE_IO_SZ, &io_size) < 0 ||
        ddriver_ioctl(disk_fd, IOC_REQ_DEVICE_SIZE, &disk_size) < 0 ||
        io_size != 512 || disk_size < 501 * 1024)
        return -EIO;
    int offset = 500 * (2 * io_size);
    if (ddriver_seek(disk_fd, offset, SEEK_SET) < 0 ||
        ddriver_read(disk_fd, block, io_size) != io_size ||
        ddriver_read(disk_fd, block + io_size, io_size) != io_size)
        return -EIO;
    memcpy(filename, block, sizeof(filename) - 1);
    return 0;
}

static void demo_destroy(void *data)
{
    (void)data;
    ddriver_close(disk_fd);
    disk_fd = -1;
}

static int demo_getattr(const char *path, struct stat *st)
{
    memset(st, 0, sizeof(*st));
    if (!strcmp(path, "/")) {
        st->st_mode = S_IFDIR | 0755;
        st->st_nlink = 2;
    } else if (filename[0] && path[0] == '/' && !strcmp(path + 1, filename)) {
        st->st_mode = S_IFREG | 0644;
        st->st_nlink = 1;
    } else {
        return -ENOENT;
    }
    return 0;
}

static int demo_readdir(const char *path, void *buffer, fuse_fill_dir_t filler,
                        off_t offset, struct fuse_file_info *fi)
{
    (void)fi;
    if (strcmp(path, "/"))
        return -ENOTDIR;
    if (offset == 0 && filename[0])
        filler(buffer, filename, NULL, 1);
    return 0;
}

static struct fuse_operations operations = {
    .destroy = demo_destroy,
    .getattr = demo_getattr,
    .readdir = demo_readdir,
};

int main(int argc, char **argv)
{
    /* Load once before serving requests. The test runner may set HOME. */
    const char *home = getenv("HOME");
    char path[4096];
    int length = home ? snprintf(path, sizeof(path), "%s/ddriver", home) : 0;
    if (length < 0 || (size_t)length >= sizeof(path))
        return 1;
    disk_fd = ddriver_open(home ? path : NULL);
    if (disk_fd < 0)
        return 1;
    int status = load_dentry();
    if (status == 0)
        status = fuse_main(argc, argv, &operations, NULL);
    if (disk_fd >= 0)
        demo_destroy(NULL);
    return status ? 1 : 0;
}
