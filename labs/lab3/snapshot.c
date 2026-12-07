#define _XOPEN_SOURCE 700

#include "snapshot.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void free_snapshot(struct snapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; ++i)
        free(snapshot->files[i].path);
    free(snapshot->files);
    *snapshot = (struct snapshot){0};
}

static bool is_journal_file(const char *path, const char *journal_path)
{
    size_t length = strlen(journal_path);
    if (strncmp(path, journal_path, length) != 0)
        return false;
    const char *suffix = path + length;
    return *suffix == '\0' ||
           (suffix[0] == '.' && suffix[1] >= '1' && suffix[1] <= '3' && suffix[2] == '\0');
}

static bool append_file(struct snapshot *snapshot, const char *path, const struct stat *st)
{
    if (snapshot->count == snapshot->capacity) {
        size_t capacity = snapshot->capacity ? snapshot->capacity * 2 : 64;
        if (capacity < snapshot->capacity || capacity > SIZE_MAX / sizeof *snapshot->files) {
            errno = ENOMEM;
            return false;
        }
        struct file_entry *files = realloc(snapshot->files, capacity * sizeof *files);
        if (!files)
            return false;
        snapshot->files = files;
        snapshot->capacity = capacity;
    }
    char *copy = strdup(path);
    if (!copy)
        return false;
    snapshot->files[snapshot->count++] = (struct file_entry){
        .path = copy,
        .modified = st->st_mtim,
        .size = st->st_size,
        .permissions = st->st_mode & 07777
    };
    return true;
}

static char *join_path(const char *parent, const char *name)
{
    const char *separator = strcmp(parent, "/") == 0 ? "" : "/";
    size_t size = strlen(parent) + strlen(separator) + strlen(name) + 1;
    char *path = malloc(size);
    if (path)
        snprintf(path, size, "%s%s%s", parent, separator, name);
    return path;
}

static bool walk_directory(int parent_fd, const char *name, const char *path,
                           const char *journal_path, struct snapshot *snapshot)
{
    int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return false;
    DIR *directory = fdopendir(fd);
    if (!directory) {
        int error = errno;
        close(fd);
        errno = error;
        return false;
    }

    bool success = true;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            success = errno == 0;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        struct stat st;
        if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            success = false;
            break;
        }
        if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode))
            continue;

        char *child = join_path(path, entry->d_name);
        if (!child) {
            success = false;
            break;
        }
        if (S_ISDIR(st.st_mode))
            success = walk_directory(fd, entry->d_name, child, journal_path, snapshot);
        else if (!is_journal_file(child, journal_path))
            success = append_file(snapshot, child, &st);

        int error = errno;
        free(child);
        if (!success) {
            errno = error;
            break;
        }
    }
    int error = errno;
    if (closedir(directory) < 0 && success)
        return false;
    errno = error;
    return success;
}

static int by_path(const void *left, const void *right)
{
    const struct file_entry *first = left;
    const struct file_entry *second = right;
    return strcmp(first->path, second->path);
}

bool read_snapshot(const char *directory, const char *journal_path, struct snapshot *snapshot)
{
    // AT_FDCWD - относительный путь из текущего каталога
    if (!walk_directory(AT_FDCWD, directory, directory, journal_path, snapshot)) {
        int error = errno;
        free_snapshot(snapshot);
        errno = error;
        return false;
    }
    if (snapshot->count > 1)
        qsort(snapshot->files, snapshot->count, sizeof *snapshot->files, by_path);
    return true;
}
