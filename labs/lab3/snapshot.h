#ifndef LAB3_SNAPSHOT_H
#define LAB3_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

struct file_entry {
    char *path;
    struct timespec modified;
    off_t size;
    mode_t permissions;
};

struct snapshot {
    struct file_entry *files;
    size_t count;
    size_t capacity;
};

bool read_snapshot(const char *directory, const char *journal_path, struct snapshot *snapshot);
void free_snapshot(struct snapshot *snapshot);

#endif
