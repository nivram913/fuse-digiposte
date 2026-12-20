#define _POSIX_C_SOURCE 200809L

#include <signal.h>
#include <json-c/json.h>
#ifdef USE_APPARMOR
#include <sys/apparmor.h>
#endif
#include "digiposte_api.h"

static int read_fd = -1, write_fd = -1;

/*
Write the whole buffer to the API subsystem
Return 0 on success, -1 otherwise
*/
static int write_all(const char *buf, size_t len)
{
    ssize_t r;

    while (len > 0) {
        r = write(write_fd, buf, len);
        if (r == -1) {
            if (errno == EINTR) continue;
            perror("write()");
            return -1;
        }
        buf += r;
        len -= r;
    }

    return 0;
}

/*
Send a request to the API subsystem
Fields are separated by '\0' and the request is terminated by '\n'
Return 0 on success, -1 otherwise
*/
static int send_request(const char *fields[], int nb_fields)
{
    char *req;
    size_t len = 0, field_len;
    int i, r;

    for (i=0; i<nb_fields; i++) len += strlen(fields[i]) + 1;

    req = malloc(len);
    if (req == NULL) {
        perror("malloc()");
        return -1;
    }

    len = 0;
    for (i=0; i<nb_fields; i++) {
        field_len = strlen(fields[i]);
        memcpy(req+len, fields[i], field_len);
        len += field_len;
        req[len++] = (i == nb_fields-1) ? '\n' : '\0';
    }

    r = write_all(req, len);
    free(req);

    return r;
}

/*
Read one response from the API subsystem: everything up to and including the
terminating '\0', however many reads it takes
Return a newly allocated string, or NULL on error or if the subsystem exited
*/
static char* read_response()
{
    char *buf, *tmp;
    size_t allocated = BUF_SIZE, len = 0;
    ssize_t r;

    buf = malloc(allocated);
    if (buf == NULL) {
        perror("malloc()");
        return NULL;
    }

    for (;;) {
        if (allocated - len < CHUNK_SIZE) {
            tmp = realloc(buf, allocated*2);
            if (tmp == NULL) {
                perror("realloc()");
                free(buf);
                return NULL;
            }
            buf = tmp;
            allocated *= 2;
        }

        r = read(read_fd, buf+len, CHUNK_SIZE);
        if (r == -1) {
            if (errno == EINTR) continue;
            perror("read()");
            free(buf);
            return NULL;
        }
        if (r == 0) {
            fputs("API subsystem closed the pipe\n", stderr);
            free(buf);
            return NULL;
        }

        len += r;
        if (buf[len-1] == '\0') return buf;
    }
}

static int is_error(const char *resp)
{
    if (strcmp(resp, "err") == 0) {
        fputs("API returned an error\n", stderr);
        return 1;
    }
    return 0;
}

/*
Send a request and expect "OK" as response
Return 0 on success, -1 otherwise
*/
static int request_ok(const char *fields[], int nb_fields)
{
    char *resp;
    int r = 0;

    if (send_request(fields, nb_fields) == -1) return -1;
    resp = read_response();
    if (resp == NULL) return -1;

    if (is_error(resp)) r = -1;
    else if (strcmp(resp, "OK") != 0) {
        fputs("API returned an unexpected response\n", stderr);
        r = -1;
    }

    free(resp);
    return r;
}

/*
Send a request and expect a 32 characters object id as response
Return 0 on success, -1 otherwise
*/
static int request_id(const char *fields[], int nb_fields, char *new_id)
{
    char *resp;
    int r = 0;

    if (send_request(fields, nb_fields) == -1) return -1;
    resp = read_response();
    if (resp == NULL) return -1;

    if (is_error(resp)) r = -1;
    else if (strlen(resp) != 32) {
        fputs("API returned an unexpected id\n", stderr);
        r = -1;
    }
    else memcpy(new_id, resp, 32);

    free(resp);
    return r;
}

/*
Request a JSON document
Return the parsed object or NULL on error
*/
static json_object* request_json(const char *fields[], int nb_fields)
{
    char *resp;
    json_object *root;

    if (send_request(fields, nb_fields) == -1) return NULL;
    resp = read_response();
    if (resp == NULL) return NULL;

    if (is_error(resp)) {
        free(resp);
        return NULL;
    }

    root = json_tokener_parse(resp);
    if (root == NULL) fputs("json_tokener_parse(): error\n", stderr);

    free(resp);
    return root;
}

/*
Object ids are stored as 32 chars without terminator: make a C string of one
The root folder has no remote id: give an empty string for it (or for NULL)
*/
static void id_to_str(char str[33], const char *id)
{
    if (id == NULL || id[0] == 'r') {
        str[0] = '\0';
        return;
    }
    memcpy(str, id, 32);
    str[32] = '\0';
}

/*
Return the string value of a JSON object's id if it is a valid 32 chars id,
NULL otherwise
*/
static const char* json_id(json_object *obj)
{
    const char *id;

    id = json_object_get_string(json_object_object_get(obj, "id"));
    if (id == NULL || strlen(id) != 32) {
        fputs("API returned an object with an invalid id, skipping it\n", stderr);
        return NULL;
    }
    return id;
}

int init_api()
{
    int cts_pipe[2], stc_pipe[2], child;
    char args_read_fd[16], args_write_fd[16];
    char *resp;

    if (pipe(cts_pipe) == -1) {
        perror("pipe()");
        return -1;
    }
    if (pipe(stc_pipe) == -1) {
        perror("pipe()");
        close(cts_pipe[0]);
        close(cts_pipe[1]);
        return -1;
    }

    child = fork();
    if (child == -1) {
        perror("fork()");
        close(cts_pipe[0]);
        close(cts_pipe[1]);
        close(stc_pipe[0]);
        close(stc_pipe[1]);
        return -1;
    }
    else if (child == 0) {
#ifdef USE_APPARMOR
        if (aa_change_onexec("fuse-digiposte//api-subsystem") == -1) {
            perror("aa_change_onexec()");
            _exit(1);
        }
#endif

        close(stc_pipe[0]);
        close(cts_pipe[1]);

        snprintf(args_read_fd, sizeof(args_read_fd), "%d", cts_pipe[0]);
        snprintf(args_write_fd, sizeof(args_write_fd), "%d", stc_pipe[1]);

        execlp("python3", "python3", DGP_API_SUBSYSTEM, "--server", args_read_fd, args_write_fd, NULL);
        perror("execlp()");
        _exit(1);
    }

    close(stc_pipe[1]);
    close(cts_pipe[0]);

    read_fd = stc_pipe[0];
    write_fd = cts_pipe[1];

    /* If the subsystem dies, report errors instead of being killed by SIGPIPE */
    signal(SIGPIPE, SIG_IGN);

    resp = read_response();
    if (resp == NULL || strcmp(resp, "ready") != 0) {
        fputs("API subsystem failed to start\n", stderr);
        free(resp);
        free_api();
        return -1;
    }
    free(resp);

    return 0;
}

void free_api()
{
    if (read_fd != -1) close(read_fd);
    if (write_fd != -1) close(write_fd);
    read_fd = write_fd = -1;
}

static void construct_folder_rec(c_folder *folder, json_object *root)
{
    int n, i;
    json_object *j_folders, *tmp;
    const char *id, *name, *location;
    c_folder *new;

    j_folders = json_object_object_get(root, "folders");
    n = json_object_array_length(j_folders);
    for (i=0; i<n; i++) {
        tmp = json_object_array_get_idx(j_folders, i);
        location = json_object_get_string(json_object_object_get(tmp, "location"));
        if (location != NULL && strcmp(location, "TRASH") == 0) continue;

        id = json_id(tmp);
        name = json_object_get_string(json_object_object_get(tmp, "name"));
        if (id == NULL || name == NULL) continue;

        new = add_folder(folder, id, name);
        if (new == NULL) continue;

        construct_folder_rec(new, tmp);
    }
}

c_folder* get_folders()
{
    c_folder *folder;
    json_object *root;
    const char *fields[] = {"get_folders_tree"};

    root = request_json(fields, 1);
    if (root == NULL) return NULL;

    folder = add_folder(NULL, "root-000000000000000000000000000", NULL);
    if (folder != NULL) construct_folder_rec(folder, root);

    json_object_put(root);

    return folder;
}

int get_folder_content(c_folder *folder)
{
    json_object *root, *j_file, *tmp;
    const char *id, *name;
    char folder_id[33];
    const char *fields[] = {"get_folder_content", folder_id};
    int i, n;

    id_to_str(folder_id, folder->id);

    root = request_json(fields, 2);
    if (root == NULL) return -1;

    j_file = json_object_object_get(root, "documents");
    n = json_object_array_length(j_file);
    for (i=0; i<n; i++) {
        tmp = json_object_array_get_idx(j_file, i);
        id = json_id(tmp);
        name = json_object_get_string(json_object_object_get(tmp, "filename"));
        if (id == NULL || name == NULL) continue;
        add_file(folder, id, name, (size_t)json_object_get_int64(json_object_object_get(tmp, "size")));
    }

    folder->files_loaded = 1;

    json_object_put(root);

    return 0;
}

int get_file(const c_file *file, const char *dest_path)
{
    char file_id[33];
    const char *fields[] = {"get_file", file_id, dest_path};

    id_to_str(file_id, file->id);
    return request_ok(fields, 3);
}

int create_folder(const char *name, const char *parent_id, char *new_id)
{
    char parent[33];
    const char *fields[] = {"create_folder", name, parent};

    id_to_str(parent, parent_id);
    return request_id(fields, 3, new_id);
}

int rename_object(const char *id, const char *new_name, const char is_file)
{
    char object_id[33];
    const char *fields[] = {"rename_object", is_file ? "1" : "0", object_id, new_name};

    id_to_str(object_id, id);
    return request_ok(fields, 4);
}

int delete_object(const char *id, const char is_file)
{
    char object_id[33];
    const char *fields[] = {"delete_object", is_file ? "1" : "0", object_id};

    id_to_str(object_id, id);
    return request_ok(fields, 3);
}

int move_object(const char *id, const char *to_folder_id, const char is_file)
{
    char object_id[33], dest_id[33];
    const char *fields[] = {"move_object", is_file ? "1" : "0", object_id, dest_id};

    id_to_str(object_id, id);
    id_to_str(dest_id, to_folder_id);
    return request_ok(fields, 4);
}

int upload_file(const c_file *file, const char *to_folder_id, char *new_id)
{
    char dest_id[33], size[32];
    const char *fields[] = {"upload_file", dest_id, file->cache_path, file->name, size};

    id_to_str(dest_id, to_folder_id);
    snprintf(size, sizeof(size), "%zu", file->size);
    return request_id(fields, 5, new_id);
}
