#define _XOPEN_SOURCE 700

#include "snapshot.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

void free_snapshot(struct snapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; ++i)
        free(snapshot->entries[i].path);
    free(snapshot->entries);
    *snapshot = (struct snapshot){0};
}

void free_scan(struct scan_result *scan)
{
    free_snapshot(&scan->snapshot);
    while (scan->problems) {
        struct scan_problem *problem = scan->problems;
        scan->problems = problem->next;
        free(problem->path);
        free(problem);
    }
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

static bool append_entry(struct snapshot *snapshot, struct snapshot_entry entry)
{
    if (snapshot->count == snapshot->capacity) {
        size_t capacity = snapshot->capacity ? snapshot->capacity * 2 : 64;
        if (capacity < snapshot->capacity || capacity > SIZE_MAX / sizeof *snapshot->entries) {
            errno = ENOMEM;
            return false;
        }
        struct snapshot_entry *entries = realloc(snapshot->entries, capacity * sizeof *entries);
        if (!entries)
            return false;
        snapshot->entries = entries;
        snapshot->capacity = capacity;
    }
    entry.path = strdup(entry.path);
    if (!entry.path)
        return false;
    snapshot->entries[snapshot->count++] = entry;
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

static bool record_problem(struct scan_result *scan, bool root, const char *path,
                           const char *operation, int error)
{
    if (root) {
        scan->root_operation = operation;
        scan->root_error = error;
        return true;
    }
    struct scan_problem *problem = malloc(sizeof *problem);
    if (!problem)
        return false;
    char *copy = strdup(path);
    if (!copy) {
        int allocation_error = errno;
        free(problem);
        errno = allocation_error;
        return false;
    }
    *problem = (struct scan_problem){copy, operation, error, scan->problems};
    scan->problems = problem;
    return true;
}

static bool walk_directory(int parent_fd, const char *name, const char *path, bool root,
                           const char *journal_path, struct scan_result *scan)
{
    int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return record_problem(scan, root, path, "open directory", errno);
    DIR *directory = fdopendir(fd);
    if (!directory) {
        int error = errno;
        close(fd);
        return record_problem(scan, root, path, "read directory", error);
    }

    int read_error = 0;
    int collection_error = 0;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            read_error = errno;
            break;
        }
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
            continue;

        char *child = join_path(path, entry->d_name);
        if (!child) {
            collection_error = errno;
            break;
        }
        bool success = true;
        struct stat st;
        if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
            success = record_problem(scan, false, child, "stat entry", errno);
        } else if (S_ISDIR(st.st_mode) ||
                   (S_ISREG(st.st_mode) && !is_journal_file(child, journal_path))) {
            struct snapshot_entry item = {
                .path = child,
                .modified = st.st_mtim,
                .size = st.st_size,
                .permissions = st.st_mode & 07777,
                .directory = S_ISDIR(st.st_mode)
            };
            success = append_entry(&scan->snapshot, item);
            if (success && item.directory)
                success = walk_directory(fd, entry->d_name, child, false, journal_path, scan);
        }

        if (!success)
            collection_error = errno;
        free(child);
        if (!success)
            break;
    }
    if (closedir(directory) < 0 && !read_error)
        read_error = errno;
    if (collection_error) {
        errno = collection_error;
        return false;
    }
    return !read_error || record_problem(scan, root, path, "read directory", read_error);
}

static int by_path(const void *left, const void *right)
{
    const struct snapshot_entry *first = left;
    const struct snapshot_entry *second = right;
    return strcmp(first->path, second->path);
}

static void sort_snapshot(struct snapshot *snapshot)
{
    if (snapshot->count > 1)
        qsort(snapshot->entries, snapshot->count, sizeof *snapshot->entries, by_path);
}

bool read_snapshot(const char *directory, const char *journal_path, struct scan_result *scan)
{
    char root[PATH_MAX];
    if (!realpath(directory, root))
        return record_problem(scan, true, directory, "open directory", errno);
    // AT_FDCWD - относительный путь из текущего каталога
    if (!walk_directory(AT_FDCWD, root, root, true, journal_path, scan))
        return false;
    sort_snapshot(&scan->snapshot);
    return true;
}

bool scan_skipped_path(const struct scan_result *scan, const char *path)
{
    for (const struct scan_problem *problem = scan->problems; problem; problem = problem->next) {
        size_t length = strlen(problem->path);
        if (strncmp(path, problem->path, length) == 0 &&
            (path[length] == '\0' || path[length] == '/'))
            return true;
    }
    return false;
}

static bool contains_path(const struct snapshot_entry *entries, size_t count, const char *path)
{
    struct snapshot_entry key = {.path = (char *)path};
    return count != 0 && bsearch(&key, entries, count, sizeof *entries, by_path) != NULL;
}

bool snapshot_contains(const struct snapshot *snapshot, const char *path)
{
    return contains_path(snapshot->entries, snapshot->count, path);
}

bool preserve_skipped_entries(struct scan_result *scan, const struct snapshot *previous)
{
    if (!scan->problems)
        return true;
    struct snapshot *current = &scan->snapshot;
    /* Only the entries actually read in this scan form the sorted prefix. */
    size_t observed = current->count;
    for (size_t i = 0; i < previous->count; ++i) {
        struct snapshot_entry old = previous->entries[i];
        if (scan_skipped_path(scan, old.path) &&
            !contains_path(current->entries, observed, old.path) &&
            !append_entry(current, old))
            return false;
    }
    if (current->count != observed)
        sort_snapshot(current);
    return true;
}
