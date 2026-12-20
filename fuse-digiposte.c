#include "fuse-digiposte.h"

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1 << 0)
#endif
#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE (1 << 1)
#endif

static dgp_ctx* get_ctx()
{
    return (dgp_ctx*)fuse_get_context()->private_data;
}

/*
A file whose id starts with 'n' only exists locally: it was never uploaded,
or Digiposte cannot store it (empty file)
*/
static int is_local_only(const c_file *file)
{
    return file->id[0] == 'n';
}

/*
Return a newly allocated path to the cache file of the object id
*/
static char* make_cache_path(const dgp_ctx *ctx, const char *id)
{
    char *path;
    size_t len;

    len = strlen(ctx->cache_dir) + 34;
    path = malloc(len);
    if (path == NULL) {
        perror("malloc()");
        return NULL;
    }
    snprintf(path, len, "%s/%.32s", ctx->cache_dir, id);

    return path;
}

static int folder_cache_fault(c_folder *folder)
{
    return get_folder_content(folder);
}

static int file_cache_fault(const dgp_ctx *ctx, c_file *file)
{
    char *dest_path;

    dest_path = make_cache_path(ctx, file->id);
    if (dest_path == NULL) return -1;

    if (get_file(file, dest_path) == -1) {
        free(dest_path);
        return -1;
    }

    free(file->cache_path);
    file->cache_path = dest_path;
    file->cached = 1;

    return 0;
}

static void generate_new_id(char *id)
{
    static unsigned int counter = 0;
    char buf[33];

    snprintf(buf, sizeof(buf), "new-%028u", counter);
    memcpy(id, buf, 32);
    counter++;
}

static int get_subpath(const char *path, char *subpath, char *name)
{
    int i, j, k, path_len;

    path_len = strlen(path);
    i = path_len-1;
    while (path[i] != '/') i--;
    for (j=0; j<i; j++) subpath[j] = path[j];
    if (j==0) {
        subpath[j] = '/';
        subpath[j+1] = '\0';
    }
    else subpath[j] = '\0';
    for (k=i+1; k<=path_len; k++) name[k-(i+1)] = path[k];

    return strlen(name);
}

/*
If path point to a directory, return the directory and set index to -1
If path point to a file, return the containing directory and set index to the index of the file in files table
If path doesn't exist or error occured, return NULL
*/
static c_folder* resolve_path(const char *path, int *index, const dgp_ctx *ctx)
{
    int path_len, path_i, subpath_i, i;
    char subpath[PATH_MAX];
    c_folder *current_folder;

    current_folder = ctx->dgp_root;
    *index = -1;

    path_len = strlen(path);
    if (path_len == 1 && path[0] == '/') {
        *index = -1;
        return current_folder;
    }

    path_i = 1;
    do {
        subpath_i = 0;
        while (path_i < path_len && path[path_i] != '/') {
            subpath[subpath_i] = path[path_i];
            path_i++;
            subpath_i++;
        }
        subpath[subpath_i] = '\0';
        if (path_i < path_len) {
            i = find_folder_name(current_folder, subpath);
            if (i == -1) return NULL;
            current_folder = current_folder->folders[i];
        }
        else {
            i = find_folder_name(current_folder, subpath);
            if (i != -1) {
                *index = -1;
                return current_folder->folders[i];
            }
            else {
                if (!current_folder->files_loaded && folder_cache_fault(current_folder) == -1) return NULL;
                i = find_file_name(current_folder, subpath);
                if (i == -1) return NULL;
                *index = i;
                return current_folder;
            }
        }
        path_i++;
    } while (path_i < path_len);

    return NULL;
}

static void *dgp_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    dgp_ctx *ctx;

    (void)conn;

    cfg->use_ino = 0;
    cfg->direct_io = 1;
    //cfg->parallel_direct_writes = 1;
    cfg->entry_timeout = 0;
    cfg->attr_timeout = 0;
    cfg->negative_timeout = 0;

    ctx = get_ctx();

    memcpy(ctx->cache_dir, CACHE_TEMPLATE, sizeof(CACHE_TEMPLATE));
    if (mkdtemp(ctx->cache_dir) == NULL) {
        perror("mkdtemp()");
        free(ctx);
        exit(-1);
    }

    if (init_api() == -1) {
        fputs("init_api(): error\n", stderr);
        rmdir(ctx->cache_dir);
        free(ctx);
        exit(-1);
    }

    ctx->dgp_root = get_folders();
    if (ctx->dgp_root == NULL) {
        fputs("get_folders(): error\n", stderr);
        rmdir(ctx->cache_dir);
        free(ctx);
        exit(-1);
    }

    ctx->root_loaded = 1;

    return (void*)ctx;
}

static int dgp_internal_fsync(const dgp_ctx *ctx, c_folder *parent, c_file *file)
{
    char new_id[32], *new_cache_path;
    struct stat st;
    int r;

    if (!file->cached || !file->dirty) return 0;

    if (stat(file->cache_path, &st) == -1) {
        r = -errno;
        perror("stat()");
        return r;
    }
    file->size = st.st_size;

    if (file->size == 0) {
        //Digiposte does not store empty documents: keep it local only
        if (!is_local_only(file)) {
            if (delete_object(file->id, 1) == -1) {
                fputs("dgp_internal_fsync(): Error deleting remote file\n", stderr);
                return -EIO;
            }
            generate_new_id(file->id);
        }
        file->dirty = 0;
        return 0;
    }

    //Upload the new version before trashing the old one, so a failed upload loses nothing
    if (upload_file(file, parent->id, new_id) == -1) {
        fputs("dgp_internal_fsync(): Error uploading file\n", stderr);
        return -EIO;
    }

    if (!is_local_only(file) && delete_object(file->id, 1) == -1)
        fprintf(stderr, "dgp_internal_fsync(): %s uploaded, but its previous version could not be trashed\n", file->name);

    memcpy(file->id, new_id, 32);
    file->dirty = 0;

    //Keeping the old cache file name is harmless if this fails
    new_cache_path = make_cache_path(ctx, new_id);
    if (new_cache_path != NULL && rename(file->cache_path, new_cache_path) == 0) {
        free(file->cache_path);
        file->cache_path = new_cache_path;
    }
    else free(new_cache_path);

    return 0;
}

/*
Sync every dirty file under folder
Return the number of files that could not be synced
*/
static int dgp_folder_sync(const dgp_ctx *ctx, c_folder *folder)
{
    int i, failures = 0;
    const char *name = folder->name != NULL ? folder->name : "";

    for (i=0; i<folder->nb_files; i++) {
        if (dgp_internal_fsync(ctx, folder, folder->files[i]) != 0) {
            fprintf(stderr, "dgp_internal_fsync(): Syncing error on %s/%s. Retrying in 2 seconds...\n", name, folder->files[i]->name);
            sleep(2);
            if (dgp_internal_fsync(ctx, folder, folder->files[i]) != 0) {
                fprintf(stderr, "dgp_internal_fsync(): Syncing error on %s/%s. Manual upload needed, content kept in %s\n", name, folder->files[i]->name, folder->files[i]->cache_path);
                failures++;
            }
        }
    }
    for (i=0; i<folder->nb_folders; i++) failures += dgp_folder_sync(ctx, folder->folders[i]);

    return failures;
}

/*
Delete the cache files of every synced file under folder
*/
static void dgp_clean_cache(c_folder *folder)
{
    int i;

    for (i=0; i<folder->nb_files; i++) {
        if (folder->files[i]->cached && !folder->files[i]->dirty && unlink(folder->files[i]->cache_path) == -1)
            perror("unlink()");
    }
    for (i=0; i<folder->nb_folders; i++) dgp_clean_cache(folder->folders[i]);
}

static void dgp_destroy(void* private_data)
{
    dgp_ctx *ctx = (dgp_ctx*)private_data;
    int failures;

    failures = dgp_folder_sync(ctx, ctx->dgp_root);
    dgp_clean_cache(ctx->dgp_root);

    free_root(ctx->dgp_root);
    free_api();

    if (rmdir(ctx->cache_dir) == -1) {
        if (failures > 0)
            fprintf(stderr, "%d file(s) could not be synced: their content is kept in %s\n", failures, ctx->cache_dir);
        else
            perror("rmdir()");
    }

    free(ctx);
}

static int dgp_getattr(const char *path, struct stat *stbuf, struct fuse_file_info *fi)
{
    c_folder *folder;
    int index;
    struct timespec now;
    struct fuse_context *fctx = fuse_get_context();
    dgp_ctx *ctx = (dgp_ctx*)fctx->private_data;

    (void)fi;

    timespec_get(&now, TIME_UTC);

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index == -1) {
        //Ignored by FUSE
        stbuf->st_dev = 0;
        stbuf->st_blksize = 0;
        stbuf->st_ino = 0;
        stbuf->st_rdev = 0;
        stbuf->st_blocks = 0;

        //Directory with rwxrwx---
        stbuf->st_mode = (S_IFMT & S_IFDIR) | S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP;
        stbuf->st_nlink = 2 + folder->nb_folders;
        stbuf->st_uid = fctx->uid;
        stbuf->st_gid = fctx->gid;
        stbuf->st_size = 0;
        stbuf->st_atim = now;
        stbuf->st_mtim = now;
        stbuf->st_ctim = now;
    }
    else {
        //Ignored by FUSE
        stbuf->st_dev = 0;
        stbuf->st_blksize = 0;
        stbuf->st_ino = 0;
        stbuf->st_rdev = 0;
        stbuf->st_blocks = 0;

        //File with rw-rw----
        stbuf->st_mode = (S_IFMT & S_IFREG) | S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP;
        stbuf->st_nlink = 1;
        stbuf->st_uid = fctx->uid;
        stbuf->st_gid = fctx->gid;
        stbuf->st_size = folder->files[index]->size;
        stbuf->st_atim = now;
        stbuf->st_mtim = now;
        stbuf->st_ctim = now;
    }

    return 0;
}

static int dgp_access(const char *path, int mask)
{
    struct stat stbuf;

    if (dgp_getattr(path, &stbuf, NULL) == -ENOENT) return -ENOENT;
    if (mask & X_OK && S_ISREG(stbuf.st_mode)) return -EACCES;

    return 0;
}

static int dgp_readdir(const char *path, void *buf, fuse_fill_dir_t filler, off_t offset,
                       struct fuse_file_info *fi, enum fuse_readdir_flags flags)
{
    c_folder *folder;
    int index;
    struct stat st;
    dgp_ctx *ctx = get_ctx();

    (void)offset;
    (void)fi;
    (void)flags;

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index != -1) return -ENOTDIR;

    for (index=0; index < folder->nb_folders; index++) {
        memset(&st, 0, sizeof(st));
        st.st_ino = 0;
        st.st_mode = (S_IFMT & S_IFDIR) | S_IRUSR | S_IWUSR | S_IXUSR | S_IRGRP | S_IWGRP | S_IXGRP;
        if (filler(buf, folder->folders[index]->name, &st, 0, 0))
            return 0;
    }

    if (!folder->files_loaded && folder_cache_fault(folder) == -1) return -EIO;
    for (index=0; index < folder->nb_files; index++) {
        memset(&st, 0, sizeof(st));
        st.st_ino = 0;
        st.st_mode = (S_IFMT & S_IFREG) | S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP;
        if (filler(buf, folder->files[index]->name, &st, 0, 0))
            break;
    }

    return 0;
}

static int dgp_mkdir(const char *path, mode_t mode)
{
    c_folder *folder;
    int index, path_len;
    char *subpath, *name, id[32];
    dgp_ctx *ctx = get_ctx();

    (void)mode;

    path_len = strlen(path);
    subpath = malloc((path_len+1)*sizeof(char));
    if (subpath == NULL) {
        perror("malloc()");
        return -ENOMEM;
    }
    name = malloc((path_len+1)*sizeof(char));
    if (name == NULL) {
        perror("malloc()");
        free(subpath);
        return -ENOMEM;
    }

    get_subpath(path, subpath, name);

    folder = resolve_path(subpath, &index, ctx);
    if (folder == NULL) {
        free(name);
        free(subpath);
        return -ENOENT;
    }
    if (index != -1) {
        free(name);
        free(subpath);
        return -ENOTDIR;
    }

    if (create_folder(name, folder->id, id) == -1) {
        fputs("create_folder(): API error\n", stderr);
        free(name);
        free(subpath);
        return -EIO;
    }

    if (add_folder(folder, id, name) == NULL) {
        fputs("add_folder(): Error creating folder into c_folder struct\n", stderr);
        free(name);
        free(subpath);
        return -EIO;
    }

    free(name);
    free(subpath);

    return 0;
}

/*
Delete the file at index in folder, remotely and locally
*/
static int remove_file_entry(c_folder *folder, int index)
{
    c_file *file = folder->files[index];

    if (!is_local_only(file) && delete_object(file->id, 1) == -1) return -EIO;

    if (file->cached && unlink(file->cache_path) == -1) perror("unlink()");

    if (remove_file(folder, index) == -1) {
        fputs("remove_file_entry(): Error removing file from struct\n", stderr);
        return -EIO;
    }

    return 0;
}

/*
Delete an empty folder, remotely and locally
*/
static int remove_folder_entry(const dgp_ctx *ctx, c_folder *folder)
{
    if (folder == ctx->dgp_root) return -EPERM;

    //Files are loaded on demand: an unlisted folder may still contain some
    if (!folder->files_loaded && folder_cache_fault(folder) == -1) return -EIO;
    if (folder->nb_files + folder->nb_folders > 0) return -ENOTEMPTY;

    if (delete_object(folder->id, 0) == -1) return -EIO;

    if (remove_folder(folder) == -1) {
        fputs("remove_folder_entry(): Error removing folder from struct\n", stderr);
        return -EIO;
    }

    return 0;
}

static int dgp_unlink(const char *path)
{
    c_folder *folder;
    int index;
    dgp_ctx *ctx = get_ctx();

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index == -1) return -EISDIR;

    return remove_file_entry(folder, index);
}

static int dgp_rmdir(const char *path)
{
    c_folder *folder;
    int index;
    dgp_ctx *ctx = get_ctx();

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index != -1) return -ENOTDIR;

    return remove_folder_entry(ctx, folder);
}

static int dgp_rename(const char *from, const char *to, unsigned int flags)
{
    c_folder *from_folder, *to_folder, *src_parent, *dest_parent;
    c_file *file = NULL;
    int r, from_index, to_index, is_file, local_only;
    char *from_subpath = NULL, *from_name = NULL, *to_subpath = NULL, *to_name = NULL, *new_name = NULL;
    const char *id;
    dgp_ctx *ctx = get_ctx();

    if (flags & ~RENAME_NOREPLACE) return -EINVAL; //RENAME_EXCHANGE and others not supported

    from_subpath = malloc(strlen(from)+1);
    from_name = malloc(strlen(from)+1);
    to_subpath = malloc(strlen(to)+1);
    to_name = malloc(strlen(to)+1);
    if (from_subpath == NULL || from_name == NULL || to_subpath == NULL || to_name == NULL) {
        perror("malloc()");
        r = -ENOMEM;
        goto out;
    }

    get_subpath(from, from_subpath, from_name);
    get_subpath(to, to_subpath, to_name);

    from_folder = resolve_path(from, &from_index, ctx);
    if (from_folder == NULL) { r = -ENOENT; goto out; }
    is_file = (from_index != -1);

    dest_parent = resolve_path(to_subpath, &to_index, ctx);
    if (dest_parent == NULL) { r = -ENOENT; goto out; }
    if (to_index != -1) { r = -ENOTDIR; goto out; }
    if (!dest_parent->files_loaded && folder_cache_fault(dest_parent) == -1) { r = -EIO; goto out; }

    if (!is_file && is_ancestor_or_self(from_folder, dest_parent)) { r = -EINVAL; goto out; }

    //Replace an existing destination, like rename(2) does
    to_folder = resolve_path(to, &to_index, ctx);
    if (to_folder != NULL) {
        if (flags & RENAME_NOREPLACE) { r = -EEXIST; goto out; }

        if (is_file) {
            if (to_index == -1) { r = -EISDIR; goto out; }
            if (to_folder == from_folder && to_index == from_index) { r = 0; goto out; }
            r = remove_file_entry(to_folder, to_index);
        }
        else {
            if (to_index != -1) { r = -ENOTDIR; goto out; }
            if (to_folder == from_folder) { r = 0; goto out; }
            r = remove_folder_entry(ctx, to_folder);
        }
        if (r != 0) goto out;

        //Removing the destination may have shifted indexes
        from_folder = resolve_path(from, &from_index, ctx);
        if (from_folder == NULL) { r = -ENOENT; goto out; }
    }

    new_name = malloc(strlen(to_name)+1);
    if (new_name == NULL) {
        perror("malloc()");
        r = -ENOMEM;
        goto out;
    }
    strcpy(new_name, to_name);

    if (is_file) {
        file = from_folder->files[from_index];
        src_parent = from_folder;
        id = file->id;
    }
    else {
        src_parent = from_folder->parent;
        id = from_folder->id;
    }

    //A file never uploaded only needs to change locally
    local_only = is_file && is_local_only(file);

    if (src_parent != dest_parent) {
        if (!local_only && move_object(id, dest_parent->id, is_file) == -1) { r = -EIO; goto out; }

        if ((is_file && move_file(src_parent, dest_parent, from_index) == NULL) ||
            (!is_file && move_folder(from_folder, dest_parent) == NULL)) {
            fputs("dgp_rename(): Error moving object in struct\n", stderr);
            r = -EIO;
            goto out;
        }
    }

    if (strcmp(from_name, to_name) != 0) {
        if (!local_only && rename_object(id, to_name, is_file) == -1) { r = -EIO; goto out; }

        if (is_file) {
            free(file->name);
            file->name = new_name;
        }
        else {
            free(from_folder->name);
            from_folder->name = new_name;
        }
        new_name = NULL;
    }

    r = 0;

out:
    free(from_subpath);
    free(from_name);
    free(to_subpath);
    free(to_name);
    free(new_name);

    return r;
}

static int dgp_link(const char *from, const char *to)
{
    (void)from;
    (void)to;
    return -ENOTSUP;
}

static int dgp_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)path;
    (void)mode;
    (void)fi;
    return -ENOTSUP;
}

static int dgp_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    (void)path;
    (void)uid;
    (void)gid;
    (void)fi;
    return -ENOTSUP;
}

/*
Timestamps are not stored: accept the change so tools like touch work
*/
static int dgp_utimens(const char *path, const struct timespec tv[2], struct fuse_file_info *fi)
{
    int index;

    (void)tv;
    (void)fi;

    if (resolve_path(path, &index, get_ctx()) == NULL) return -ENOENT;

    return 0;
}

static int dgp_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    int index, r;
    dgp_ctx *ctx = get_ctx();
    c_folder *folder;
    c_file *file;

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index == -1) return -EISDIR;
    file = folder->files[index];

    if (!file->cached && file_cache_fault(ctx, file) == -1) return -EIO;

    if (fi != NULL) {
        if (ftruncate(fi->fh, size) == -1) {
            r = -errno;
            perror("ftruncate()");
            return r;
        }
    }
    else {
        if (truncate(file->cache_path, size) == -1) {
            r = -errno;
            perror("truncate()");
            return r;
        }
    }

    file->size = size;
    file->dirty = 1;

    return 0;
}

static int dgp_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    c_folder *folder;
    c_file *file;
    int index, path_len, fh, flags, r;
    char *subpath, *name, id[32];
    dgp_ctx *ctx = get_ctx();

    (void)mode; //Cache files are private, the mode is not stored remotely

    //mknod() has no file info
    flags = (fi != NULL) ? fi->flags : (O_WRONLY | O_EXCL);

    folder = resolve_path(path, &index, ctx);
    if (folder != NULL) return -EEXIST;

    path_len = strlen(path);
    subpath = malloc(path_len+1);
    if (subpath == NULL) {
        perror("malloc()");
        return -ENOMEM;
    }
    name = malloc(path_len+1);
    if (name == NULL) {
        perror("malloc()");
        free(subpath);
        return -ENOMEM;
    }

    get_subpath(path, subpath, name);

    folder = resolve_path(subpath, &index, ctx);
    if (folder == NULL) {
        free(subpath);
        free(name);
        return -ENOENT;
    }
    if (index != -1) {
        free(subpath);
        free(name);
        return -ENOTDIR;
    }
    //Loading the content later would list the file twice
    if (!folder->files_loaded && folder_cache_fault(folder) == -1) {
        free(subpath);
        free(name);
        return -EIO;
    }

    generate_new_id(id);

    file = add_file(folder, id, name, 0);
    free(subpath);
    free(name);
    if (file == NULL) {
        fputs("dgp_create(): Error adding file to struct\n", stderr);
        return -EIO;
    }

    file->cache_path = make_cache_path(ctx, id);
    if (file->cache_path == NULL) {
        remove_file(folder, folder->nb_files-1);
        return -ENOMEM;
    }

    fh = open(file->cache_path, flags | O_CREAT, S_IRUSR | S_IWUSR);
    if (fh == -1) {
        r = -errno;
        perror("open()");
        remove_file(folder, folder->nb_files-1);
        return r;
    }
    if (fi != NULL) fi->fh = fh;
    else close(fh);

    file->dirty = 1;
    file->cached = 1;

    return 0;
}

static int dgp_mknod(const char *path, mode_t mode, dev_t rdev)
{
    (void)rdev;
    if (!S_ISREG(mode)) return -EPERM;
    return dgp_create(path, mode, NULL);
}

static int dgp_open(const char *path, struct fuse_file_info *fi)
{
    c_folder *folder;
    c_file *file;
    int index, fh, r;
    dgp_ctx *ctx = get_ctx();

    //Handled by dgp_create()
    if (fi->flags & O_CREAT) return -EINVAL;

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index == -1) return -EISDIR;

    file = folder->files[index];
    if (!file->cached && file_cache_fault(ctx, file) == -1) return -EIO;

    fh = open(file->cache_path, fi->flags);
    if (fh == -1) {
        r = -errno;
        perror("open()");
        return r;
    }
    fi->fh = fh;

    //Opening for writing is not a change: only writes and truncation are
    if (fi->flags & O_TRUNC) {
        file->size = 0;
        file->dirty = 1;
    }

    return 0;
}

static int dgp_read(const char *path, char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    ssize_t r;

    (void)path;

    r = pread(fi->fh, buf, size, offset);
    if (r == -1) {
        r = -errno;
        perror("pread()");
        return r;
    }

    return r;
}

static int dgp_write(const char *path, const char *buf, size_t size, off_t offset, struct fuse_file_info *fi)
{
    ssize_t r;
    int index;
    c_folder *folder;
    struct stat st;

    r = pwrite(fi->fh, buf, size, offset);
    if (r == -1) {
        r = -errno;
        perror("pwrite()");
        return r;
    }

    folder = resolve_path(path, &index, get_ctx());
    if (folder != NULL && index != -1) {
        folder->files[index]->dirty = 1;
        if (fstat(fi->fh, &st) == 0) folder->files[index]->size = st.st_size;
    }

    return r;
}

static int dgp_statfs(const char *path, struct statvfs *stbuf)
{
    (void)path;
    (void)stbuf;
    return -ENOTSUP;
}

static int dgp_fsync(const char *path, int isdatasync, struct fuse_file_info *fi)
{
    c_folder *folder;
    int index;
    dgp_ctx *ctx = get_ctx();

    (void)isdatasync;
    (void)fi;

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL) return -ENOENT;
    if (index == -1) return -EISDIR;

    return dgp_internal_fsync(ctx, folder, folder->files[index]);
}

static int dgp_release(const char *path, struct fuse_file_info *fi)
{
    c_folder *folder;
    int index;
    dgp_ctx *ctx = get_ctx();

    close(fi->fh);

    folder = resolve_path(path, &index, ctx);
    if (folder == NULL || index == -1) return 0;
    if (folder->files[index]->dirty && dgp_internal_fsync(ctx, folder, folder->files[index]) != 0)
        fprintf(stderr, "dgp_release(): Syncing error on %s, will retry at next close or unmount\n", path);

    return 0;
}

static off_t dgp_lseek(const char *path, off_t off, int whence, struct fuse_file_info *fi)
{
    off_t r;

    (void)path;

    r = lseek(fi->fh, off, whence);
    if (r == -1) {
        r = -errno;
        perror("lseek()");
        return r;
    }

    return r;
}

static const struct fuse_operations dgp_oper = {
    .init       = dgp_init,
    .destroy    = dgp_destroy,
    .getattr    = dgp_getattr,
    .access     = dgp_access,
    .readdir    = dgp_readdir,
    .mknod      = dgp_mknod,
    .mkdir      = dgp_mkdir,
    .unlink     = dgp_unlink,
    .rmdir      = dgp_rmdir,
    .rename     = dgp_rename,
    .link       = dgp_link,
    .chmod      = dgp_chmod,
    .chown      = dgp_chown,
    .truncate   = dgp_truncate,
    .utimens    = dgp_utimens,
    .open       = dgp_open,
    .create     = dgp_create,
    .read       = dgp_read,
    .write      = dgp_write,
    .statfs     = dgp_statfs,
    .release    = dgp_release,
    .fsync      = dgp_fsync,
    .lseek      = dgp_lseek,
};

int main(int argc, char *argv[])
{
    dgp_ctx *ctx;

    ctx = malloc(sizeof(dgp_ctx));
    if (ctx == NULL) {
        perror("malloc()");
        return -errno;
    }
    ctx->dgp_root = NULL;
    ctx->root_loaded = 0;

    //Downloaded documents are personal: keep the cache private
    umask(077);

    return fuse_main(argc, argv, &dgp_oper, ctx);
}
