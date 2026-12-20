#define FUSE_USE_VERSION 31

#define _GNU_SOURCE

#ifdef linux
/* For pread()/pwrite()/utimensat() */
#define _XOPEN_SOURCE 700
#endif

#include <fuse.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#ifdef HAVE_SETXATTR
#include <sys/xattr.h>
#endif

#include "digiposte_api.h"
#include "data_structures.h"

#ifndef DGP_FUSE_H
#define DGP_FUSE_H

/* Private cache directory, created with mkdtemp() at mount time */
#define CACHE_TEMPLATE "/tmp/.cache-dgp-fuse-XXXXXX"

typedef struct dgp_ctx {
    c_folder *dgp_root;
    char root_loaded;
    char cache_dir[sizeof(CACHE_TEMPLATE)];
} dgp_ctx;

#endif
