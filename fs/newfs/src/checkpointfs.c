#include "checkpointfs.h"
#include "bonus.h"
#include "newfs.h"

static int regular_stat(const char *path, struct stat *st)
{
    CHECK(newfs_getattr(path, st));
    return S_ISREG(st->st_mode) ? 0 : -EISDIR;
}

static int copy_file(const char *source, const char *target)
{
    struct stat st;
    CHECK(regular_stat(source, &st));
    CHECK(newfs_mknod(target, S_IFREG | 0644, 0));

    char buffer[4096];
    struct fuse_file_info fi = {0};
    int status = 0;
    for (off_t offset = 0; offset < st.st_size;) {
        size_t request = st.st_size - offset;
        if (request > sizeof(buffer))
            request = sizeof(buffer);
        int count = newfs_read(source, buffer, request, offset, &fi);
        if (count <= 0) {
            status = count < 0 ? count : -EIO;
            break;
        }
        int written = newfs_write(target, buffer, count, offset, &fi);
        if (written != count) {
            status = written < 0 ? written : -EIO;
            break;
        }
        offset += count;
    }
    if (status < 0)
        newfs_unlink(target);
    return status;
}

int checkpointfs_create(const char *source, const char *id)
{
    struct stat st;
    CHECK(regular_stat(source, &st));
    char target[CHECKPOINTFS_PATH_MAX];
    CHECK(checkpointfs_path(source, id, target, sizeof(target)));
    char parent[CHECKPOINTFS_PATH_MAX];
    strcpy(parent, target);
    *strrchr(parent, '/') = '\0';
    int status = newfs_getattr(parent, &st);
    if (status == -ENOENT) {
        CHECK(newfs_mkdir(parent, 0755));
    } else {
        CHECK(status);
        if (!S_ISDIR(st.st_mode))
            return -ENOTDIR;
    }
    return copy_file(source, target);
}

int checkpointfs_copy(const char *source, const char *source_id, const char *target_id)
{
    char from[CHECKPOINTFS_PATH_MAX], to[CHECKPOINTFS_PATH_MAX];
    CHECK(checkpointfs_path(source, source_id, from, sizeof(from)));
    CHECK(checkpointfs_path(source, target_id, to, sizeof(to)));
    return copy_file(from, to);
}

int checkpointfs_restore(const char *source, const char *hist_id, const char *new_id)
{
    struct stat st;
    CHECK(regular_stat(source, &st));
    char branch[CHECKPOINTFS_PATH_MAX];
    CHECK(checkpointfs_path(source, new_id, branch, sizeof(branch)));
    CHECK(checkpointfs_copy(source, hist_id, new_id));

    /* Change the existing entry in place. A full parent cannot prevent relinking. */
    int status = newfs_replace_link(branch, source);
    if (status < 0)
        newfs_unlink(branch);
    return status;
}
