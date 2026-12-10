#ifndef LAB3_SNAPSHOT_H
#define LAB3_SNAPSHOT_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>
#include <time.h>

struct SnapshotEntry {
  char* path;
  struct timespec modified;
  off_t size;
  mode_t permissions;
  bool directory;
};

struct Snapshot {
  struct SnapshotEntry* entries;
  size_t count;
  size_t capacity;
};

struct ScanProblem {
  char* path;
  const char* operation;
  int error;
  struct ScanProblem* next;
};

struct ScanResult {
  struct Snapshot snapshot;
  struct ScanProblem* problems;
  const char* rootOperation;
  int rootError;
};

/* A successful collection may still contain an unavailable root or branches. */
bool readSnapshot(const char* directory, const char* journalPath, struct ScanResult* scan);
bool isPathInSkippedBranch(const struct ScanResult* scan, const char* path);
bool snapshotContainsPath(const struct Snapshot* snapshot, const char* path);
bool preserveSkippedEntries(struct ScanResult* scan, const struct Snapshot* previous);
void freeScan(struct ScanResult* scan);
void freeSnapshot(struct Snapshot* snapshot);

#endif
