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

void freeSnapshot(struct Snapshot* snapshot) {
  for (size_t i = 0; i < snapshot->count; ++i) {
    free(snapshot->entries[i].path);
  }
  free(snapshot->entries);
  *snapshot = (struct Snapshot){0};
}

void freeScan(struct ScanResult* scan) {
  freeSnapshot(&scan->snapshot);
  while (scan->problems) {
    struct ScanProblem* problem = scan->problems;
    scan->problems = problem->next;
    free(problem->path);
    free(problem);
  }
}

static bool isJournalFile(const char* path, const char* journalPath) {
  size_t length = strlen(journalPath);
  if (strncmp(path, journalPath, length) != 0) {
    return false;
  }
  const char* suffix = path + length;
  return *suffix == '\0' ||
         (suffix[0] == '.' && suffix[1] >= '1' && suffix[1] <= '3' && suffix[2] == '\0');
}

static bool appendEntry(struct Snapshot* snapshot, struct SnapshotEntry entry) {
  if (snapshot->count == snapshot->capacity) {
    size_t capacity = snapshot->capacity ? snapshot->capacity * 2 : 64;
    if (capacity < snapshot->capacity || capacity > SIZE_MAX / sizeof *snapshot->entries) {
      errno = ENOMEM;
      return false;
    }
    struct SnapshotEntry* entries = realloc(snapshot->entries, capacity * sizeof *entries);
    if (!entries) {
      return false;
    }
    snapshot->entries = entries;
    snapshot->capacity = capacity;
  }
  entry.path = strdup(entry.path);
  if (!entry.path) {
    return false;
  }
  snapshot->entries[snapshot->count++] = entry;
  return true;
}

static char* joinPath(const char* parent, const char* name) {
  const char* separator = strcmp(parent, "/") == 0 ? "" : "/";
  size_t size = strlen(parent) + strlen(separator) + strlen(name) + 1;
  char* path = malloc(size);
  if (path) {
    snprintf(path, size, "%s%s%s", parent, separator, name);
  }
  return path;
}

static bool recordProblem(struct ScanResult* scan,
                          bool root,
                          const char* path,
                          const char* operation,
                          int error) {
  if (root) {
    scan->rootOperation = operation;
    scan->rootError = error;
    return true;
  }
  struct ScanProblem* problem = malloc(sizeof *problem);
  if (!problem) {
    return false;
  }
  char* copy = strdup(path);
  if (!copy) {
    int allocationError = errno;
    free(problem);
    errno = allocationError;
    return false;
  }
  *problem = (struct ScanProblem){copy, operation, error, scan->problems};
  scan->problems = problem;
  return true;
}

static bool walkDirectory(int parentFd,
                          const char* name,
                          const char* path,
                          bool root,
                          const char* journalPath,
                          struct ScanResult* scan) {
  int fd = openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    return recordProblem(scan, root, path, "open directory", errno);
  }
  DIR* directory = fdopendir(fd);
  if (!directory) {
    int error = errno;
    close(fd);
    return recordProblem(scan, root, path, "read directory", error);
  }

  int readError = 0;
  int collectionError = 0;
  for (;;) {
    errno = 0;
    struct dirent* entry = readdir(directory);
    if (!entry) {
      readError = errno;
      break;
    }
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    char* child = joinPath(path, entry->d_name);
    if (!child) {
      collectionError = errno;
      break;
    }
    bool success = true;
    struct stat st;
    if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW) < 0) {
      success = recordProblem(scan, false, child, "stat entry", errno);
    } else if (S_ISDIR(st.st_mode) || (S_ISREG(st.st_mode) && !isJournalFile(child, journalPath))) {
      struct SnapshotEntry item = {
        .path = child,
        .modified = st.st_mtim,
        .size = st.st_size,
        .permissions = st.st_mode & 07777,
        .directory = S_ISDIR(st.st_mode),
      };
      success = appendEntry(&scan->snapshot, item);
      if (success && item.directory) {
        success = walkDirectory(fd, entry->d_name, child, false, journalPath, scan);
      }
    }

    if (!success) {
      collectionError = errno;
    }
    free(child);
    if (!success) {
      break;
    }
  }
  if (closedir(directory) < 0 && !readError) {
    readError = errno;
  }
  if (collectionError) {
    errno = collectionError;
    return false;
  }
  return !readError || recordProblem(scan, root, path, "read directory", readError);
}

static int compareByPath(const void* left, const void* right) {
  const struct SnapshotEntry* first = left;
  const struct SnapshotEntry* second = right;
  return strcmp(first->path, second->path);
}

static void sortSnapshot(struct Snapshot* snapshot) {
  if (snapshot->count > 1) {
    qsort(snapshot->entries, snapshot->count, sizeof *snapshot->entries, compareByPath);
  }
}

bool readSnapshot(const char* directory, const char* journalPath, struct ScanResult* scan) {
  char root[PATH_MAX];
  if (!realpath(directory, root)) {
    return recordProblem(scan, true, directory, "open directory", errno);
  }
  // AT_FDCWD - относительный путь из текущего каталога
  if (!walkDirectory(AT_FDCWD, root, root, true, journalPath, scan)) {
    return false;
  }
  sortSnapshot(&scan->snapshot);
  return true;
}

bool isPathInSkippedBranch(const struct ScanResult* scan, const char* path) {
  for (const struct ScanProblem* problem = scan->problems; problem; problem = problem->next) {
    size_t length = strlen(problem->path);
    if (strncmp(path, problem->path, length) == 0 &&
        (path[length] == '\0' || path[length] == '/')) {
      return true;
    }
  }
  return false;
}

static bool containsPath(const struct SnapshotEntry* entries, size_t count, const char* path) {
  struct SnapshotEntry key = {.path = (char*)path};
  return count != 0 && bsearch(&key, entries, count, sizeof *entries, compareByPath) != NULL;
}

bool snapshotContainsPath(const struct Snapshot* snapshot, const char* path) {
  return containsPath(snapshot->entries, snapshot->count, path);
}

bool preserveSkippedEntries(struct ScanResult* scan, const struct Snapshot* previous) {
  if (!scan->problems) {
    return true;
  }
  struct Snapshot* current = &scan->snapshot;
  /* Only the entries actually read in this scan form the sorted prefix. */
  size_t observed = current->count;
  for (size_t i = 0; i < previous->count; ++i) {
    struct SnapshotEntry old = previous->entries[i];
    if (isPathInSkippedBranch(scan, old.path) &&
        !containsPath(current->entries, observed, old.path) && !appendEntry(current, old)) {
      return false;
    }
  }
  if (current->count != observed) {
    sortSnapshot(current);
  }
  return true;
}
