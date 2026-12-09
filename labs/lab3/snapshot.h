#ifndef LAB3_SNAPSHOT_H
#define LAB3_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

struct snapshot_entry {
    char *path;
    struct timespec modified;
    off_t size;
    mode_t permissions;
    bool directory;
};

struct snapshot {
    struct snapshot_entry *entries;
    size_t count;
    size_t capacity;
};

struct scan_problem {
    char *path;
    const char *operation;
    int error;
    struct scan_problem *next;
};

struct scan_result {
    struct snapshot snapshot;
    struct scan_problem *problems;
    const char *root_operation;
    int root_error;
};

/* A successful collection may still contain an unavailable root or branches. */
bool read_snapshot(const char *directory, const char *journal_path, struct scan_result *scan);
bool scan_skipped_path(const struct scan_result *scan, const char *path);
bool snapshot_contains(const struct snapshot *snapshot, const char *path);
bool preserve_skipped_entries(struct scan_result *scan, const struct snapshot *previous);
void free_scan(struct scan_result *scan);
void free_snapshot(struct snapshot *snapshot);

#endif
