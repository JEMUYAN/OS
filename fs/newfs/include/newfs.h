#ifndef NEWFS_H
#define NEWFS_H

#define FUSE_USE_VERSION 26
#include <fuse.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "ddriver.h"

#define MAX_NAME_LEN 128

int newfs_getattr(const char *, struct stat *);
int newfs_readdir(const char *, void *, fuse_fill_dir_t, off_t, struct fuse_file_info *);
int newfs_mkdir(const char *, mode_t);
int newfs_mknod(const char *, mode_t, dev_t);

#endif
