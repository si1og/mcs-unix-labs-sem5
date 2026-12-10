#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#include "snapshot.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

struct Config {
  char directory[PATH_MAX];
  int intervalSeconds;
};

enum {
  CONFIG_RETRY_SECONDS = 5
};

enum IssueScope {
  ROOT_ISSUE,
  BRANCH_ISSUE,
  SCAN_ISSUE,
  CONFIG_ISSUE,
  REOPEN_ISSUE,
  RUNTIME_ISSUE
};

struct ActiveIssue {
  enum IssueScope scope;
  char* path;
  const char* operation;
  char* reason;
  size_t number;
  struct ActiveIssue* next;
};

struct SystemProblem {
  int error;
  size_t number;
};

struct Monitoring {
  struct Snapshot previous;
  bool hasBaseline;
  bool hasConfig;
};

static char journalPath[PATH_MAX];
static FILE* journal;
static time_t runStarted;
static bool runHasLog;
static bool journalNeedsHeader;
static int rotationStep;
static size_t lastIssueNumber;
static struct ActiveIssue* issues;

static bool openJournal(void) {
  FILE* next = fopen(journalPath, "a");
  if (!next) {
    return false;
  }
  if (journal) {
    struct stat oldStat, newStat;
    if (fstat(fileno(journal), &oldStat) < 0 || fstat(fileno(next), &newStat) < 0 ||
        oldStat.st_dev != newStat.st_dev || oldStat.st_ino != newStat.st_ino) {
      journalNeedsHeader = true;
    }
    fclose(journal);
  } else if (runHasLog) {
    journalNeedsHeader = true;
  }
  journal = next;
  return true;
}

static bool openConfiguredJournal(const char* configPath) {
  if (!journalPath[0]) {
    char parent[PATH_MAX], resolved[PATH_MAX];
    size_t parentLength = (size_t)(strrchr(configPath, '/') - configPath);
    if (parentLength == 0) {
      strcpy(parent, "/");
    } else {
      memcpy(parent, configPath, parentLength);
      parent[parentLength] = '\0';
    }
    if (!realpath(parent, resolved)) {
      return false;
    }
    const char* separator = strcmp(resolved, "/") == 0 ? "" : "/";
    int length = snprintf(journalPath, sizeof journalPath, "%s%sdaemon.log", resolved, separator);
    if (length < 0 || (size_t)length >= sizeof journalPath) {
      journalPath[0] = '\0';
      errno = ENAMETOOLONG;
      return false;
    }
  }
  return openJournal();
}

/* Rotate on the first log entry of a new local day. */
static bool rotateJournal(time_t now) {
  if (rotationStep == 0) {
    struct stat st;
    struct tm current, previous;
    if (fstat(fileno(journal), &st) < 0) {
      return false;
    }
    if (st.st_size == 0) {
      return true;
    }
    if (!localtime_r(&now, &current) || !localtime_r(&st.st_mtime, &previous)) {
      return false;
    }
    if (current.tm_year == previous.tm_year && current.tm_yday == previous.tm_yday) {
      return true;
    }
    rotationStep = 3;
  }

  char oldPath[PATH_MAX + 3], newPath[PATH_MAX + 3];
  for (; rotationStep > 1; --rotationStep) {
    snprintf(oldPath, sizeof oldPath, "%s.%c", journalPath, '0' + rotationStep - 1);
    snprintf(newPath, sizeof newPath, "%s.%c", journalPath, '0' + rotationStep);
    if (rename(oldPath, newPath) < 0 && errno != ENOENT) {
      return false;
    }
  }
  snprintf(newPath, sizeof newPath, "%s.1", journalPath);
  if (rename(journalPath, newPath) < 0) {
    return false;
  }
  if (openJournal()) {
    rotationStep = 0;
    return true;
  }

  int error = errno;
  if (rename(newPath, journalPath) < 0) {
    return false;
  }
  errno = error;
  return false;
}

/* Journal failures must be reported without writing to the same journal. */
static void updateSystemProblem(struct SystemProblem* problem, const char* operation, int error) {
  if (problem->error == error) {
    return;
  }
  if (!error) {
    syslog(LOG_NOTICE, "RESOLVED #%zu: %s", problem->number, operation);
  } else {
    if (!problem->error) {
      problem->number = ++lastIssueNumber;
    }
    syslog(LOG_ERR, "ERROR #%zu: %s: %s", problem->number, operation, strerror(error));
  }
  problem->error = error;
}

static void formatTimestamp(time_t value, char* stamp, size_t size) {
  struct tm localTime;
  if (!localtime_r(&value, &localTime) || !strftime(stamp, size, "%Y-%m-%d %H:%M:%S", &localTime)) {
    snprintf(stamp, size, "unknown time");
  }
}

static void logEvent(int priority, const char* format, ...) {
  va_list args;
  if (priority <= LOG_NOTICE) {
    va_start(args, format);
    vsyslog(priority, format, args);
    va_end(args);
  }
  if (!journal) {
    return;
  }

  static struct SystemProblem rotationProblem, writeProblem;
  time_t now = time(NULL);
  char stamp[32];
  formatTimestamp(now, stamp, sizeof stamp);
  int rotationError = rotateJournal(now) ? 0 : (errno ? errno : EIO);
  updateSystemProblem(&rotationProblem, "rotate journal", rotationError);

  clearerr(journal);
  if (journalNeedsHeader && runHasLog) {
    char started[32];
    formatTimestamp(runStarted, started, sizeof started);
    fprintf(journal, "%s === RUN CONTINUED pid=%ld started=%s ===\n", stamp, (long)getpid(),
            started);
  }
  fprintf(journal, "%s ", stamp);
  va_start(args, format);
  vfprintf(journal, format, args);
  va_end(args);
  fputc('\n', journal);
  int writeError = fflush(journal) == EOF || ferror(journal) ? (errno ? errno : EIO) : 0;
  updateSystemProblem(&writeProblem, "write journal", writeError);
  if (!writeError) {
    journalNeedsHeader = false;
    runHasLog = true;
  }
}

static struct ActiveIssue** findIssueSlot(enum IssueScope scope, const char* path) {
  struct ActiveIssue** slot = &issues;
  while (*slot && ((*slot)->scope != scope || strcmp((*slot)->path, path) != 0)) {
    slot = &(*slot)->next;
  }
  return slot;
}

static void reportIssue(enum IssueScope scope,
                        const char* path,
                        const char* operation,
                        const char* reason) {
  static struct SystemProblem memoryProblem;
  struct ActiveIssue** slot = findIssueSlot(scope, path);
  struct ActiveIssue* issue = *slot;
  if (issue && strcmp(issue->operation, operation) == 0 && strcmp(issue->reason, reason) == 0) {
    return;
  }

  char* copy = strdup(reason);
  if (!copy) {
    updateSystemProblem(&memoryProblem, "track active errors", ENOMEM);
    return;
  }
  bool changed = issue != NULL;
  if (!issue) {
    char* key = strdup(path);
    issue = malloc(sizeof *issue);
    if (!issue || !key) {
      free(key);
      free(issue);
      free(copy);
      updateSystemProblem(&memoryProblem, "track active errors", ENOMEM);
      return;
    }
    *issue = (struct ActiveIssue){.scope = scope, .path = key, .number = ++lastIssueNumber};
    *slot = issue;
  }
  free(issue->reason);
  issue->reason = copy;
  issue->operation = operation;
  logEvent(LOG_ERR, "ERROR #%zu%s: %s %s: %s", issue->number, changed ? " changed" : "", operation,
           path, issue->reason);
  updateSystemProblem(&memoryProblem, "track active errors", 0);
}

static void removeIssue(struct ActiveIssue** slot) {
  struct ActiveIssue* issue = *slot;
  *slot = issue->next;
  free(issue->reason);
  free(issue->path);
  free(issue);
}

static void finishIssue(struct ActiveIssue** slot, bool restored, const char* reason) {
  struct ActiveIssue* issue = *slot;
  logEvent(LOG_NOTICE, "%s #%zu: %s %s", restored ? "RESOLVED" : "CLOSED", issue->number,
           issue->path, reason);
  removeIssue(slot);
}

static void resolveIssue(enum IssueScope scope, const char* path, const char* reason) {
  struct ActiveIssue** slot = findIssueSlot(scope, path);
  if (*slot) {
    finishIssue(slot, true, reason);
  }
}

// обрезаем пробелы при чтении конфига
static char* trimWhitespace(char* str) {
  while (isspace((unsigned char)*str)) {
    ++str;
  }
  char* end = str + strlen(str);
  while (end > str && isspace((unsigned char)end[-1])) {
    --end;
  }
  *end = '\0';
  return str;
}

// функция загрузки конфига из файла
static bool loadConfig(const char* path, struct Config* config, char* error, size_t errorSize) {
  FILE* input = fopen(path, "r");
  if (!input) {
    snprintf(error, errorSize, "%s", strerror(errno));
    return false;
  }

  char* line = NULL;
  size_t capacity = 0;
  size_t number = 0;
  bool hasDirectory = false;
  bool hasInterval = false;
  // валидность конфига
  bool valid = false;
  // причина, по которой ломается конфиг
  const char* reason = NULL;

  while (getline(&line, &capacity, input) >= 0) {
    ++number;
    char* key = trimWhitespace(line);
    // скипаем комменты
    if (*key == '\0' || *key == '#') {
      continue;
    }
    char* value = strchr(key, '=');
    if (!value) {
      reason = "expected key=value";
      break;
    }
    // читаем ключ-значние
    *value++ = '\0';
    key = trimWhitespace(key);
    value = trimWhitespace(value);
    if (strcmp(key, "directory") == 0) {
      if (hasDirectory || *value == '\0') {
        reason = "expected one nonempty directory value";
        break;
      }
      int length;
      if (*value == '/') {
        length = snprintf(config->directory, sizeof config->directory, "%s", value);
      } else {
        while (value[0] == '.' && value[1] == '/') {
          value += 2;
        }
        length = snprintf(config->directory, sizeof config->directory, "%.*s/%s",
                          (int)(strrchr(path, '/') - path), path, value);
      }
      if (length < 0 || (size_t)length >= sizeof config->directory) {
        reason = "directory path is too long";
        break;
      }
      hasDirectory = true;
    } else if (strcmp(key, "interval_seconds") == 0) {
      char* end;
      errno = 0;
      long interval = strtol(value, &end, 10);
      if (hasInterval || errno || end == value || *end != '\0' || interval < 1 ||
          interval > INT_MAX) {
        reason = "expected one positive integer interval_seconds";
        break;
      }
      config->intervalSeconds = (int)interval;
      hasInterval = true;
    } else {
      reason = "unknown configuration key";
      break;
    }
  }
  if (reason) {
    snprintf(error, errorSize, "line %zu: %s", number, reason);
  } else if (!feof(input)) {
    snprintf(error, errorSize, "Cannot read configuration: %s", strerror(errno));
  } else if (!hasDirectory || !hasInterval) {
    snprintf(error, errorSize, "directory and interval_seconds are required");
  } else {
    valid = true;
  }
  free(line);
  fclose(input);
  return valid;
}

static void updateBranchIssues(const struct ScanResult* scan) {
  for (const struct ScanProblem* problem = scan->problems; problem; problem = problem->next) {
    reportIssue(BRANCH_ISSUE, problem->path, problem->operation, strerror(problem->error));
  }
  struct ActiveIssue** slot = &issues;
  while (*slot) {
    struct ActiveIssue* issue = *slot;
    if (issue->scope != BRANCH_ISSUE || isPathInSkippedBranch(scan, issue->path)) {
      slot = &issue->next;
      continue;
    }
    bool restored = snapshotContainsPath(&scan->snapshot, issue->path);
    finishIssue(slot, restored,
                restored ? "is accessible again" : "is no longer present in the scan");
  }
}

static void logEntry(const char* action, const struct SnapshotEntry* entry) {
  logEvent(LOG_INFO, "%s %s%s", action, entry->directory ? "directory " : "", entry->path);
}

static void compareSnapshots(const struct Snapshot* previous,
                             const struct Snapshot* current,
                             bool partial) {
  size_t before = 0, after = 0, added = 0, modified = 0, deleted = 0;
  while (before < previous->count || after < current->count) {
    const struct SnapshotEntry* oldEntry =
      before < previous->count ? &previous->entries[before] : NULL;
    const struct SnapshotEntry* newEntry = after < current->count ? &current->entries[after] : NULL;
    int order = !oldEntry ? 1 : !newEntry ? -1 : strcmp(oldEntry->path, newEntry->path);
    if (order > 0) {
      logEntry("ADDED", newEntry);
      ++added;
      ++after;
    } else if (order < 0) {
      logEntry("DELETED", oldEntry);
      ++deleted;
      ++before;
    } else {
      bool permissionsChanged = oldEntry->permissions != newEntry->permissions;
      bool fileChanged =
        !newEntry->directory && (oldEntry->modified.tv_sec != newEntry->modified.tv_sec ||
                                 oldEntry->modified.tv_nsec != newEntry->modified.tv_nsec ||
                                 oldEntry->size != newEntry->size);
      if (oldEntry->directory != newEntry->directory) {
        logEntry("DELETED", oldEntry);
        logEntry("ADDED", newEntry);
        ++deleted;
        ++added;
      } else if (permissionsChanged) {
        logEvent(LOG_INFO, "MODIFIED %s%s (permissions %04o -> %04o)",
                 newEntry->directory ? "directory " : "", newEntry->path,
                 (unsigned)oldEntry->permissions, (unsigned)newEntry->permissions);
        ++modified;
      } else if (fileChanged) {
        logEntry("MODIFIED", newEntry);
        ++modified;
      }
      ++before;
      ++after;
    }
  }
  if (!partial || added || modified || deleted) {
    logEvent(LOG_INFO, "Scan %s: %zu added, %zu modified, %zu deleted",
             partial ? "partial" : "complete", added, modified, deleted);
  }
}

static void scanWatchedTree(const struct Config* config, struct Monitoring* monitor) {
  const char* directory = config->directory;
  struct ScanResult scan = {0};
  if (!readSnapshot(directory, journalPath, &scan)) {
    reportIssue(SCAN_ISSUE, directory, "collect snapshot for", strerror(errno));
  } else if (scan.rootError) {
    reportIssue(ROOT_ISSUE, directory, scan.rootOperation, strerror(scan.rootError));
  } else {
    resolveIssue(ROOT_ISSUE, directory, "is accessible again");
    updateBranchIssues(&scan);
    if (!preserveSkippedEntries(&scan, &monitor->previous)) {
      reportIssue(SCAN_ISSUE, directory, "preserve unchecked entries in", strerror(errno));
    } else {
      resolveIssue(SCAN_ISSUE, directory, "can be scanned again");
      if (monitor->hasBaseline) {
        compareSnapshots(&monitor->previous, &scan.snapshot, scan.problems != NULL);
      } else {
        logEvent(LOG_INFO, "Monitoring started: %s, %zu initial entries%s", directory,
                 scan.snapshot.count, scan.problems ? " (partial scan)" : "");
        monitor->hasBaseline = true;
      }
      freeSnapshot(&monitor->previous);
      monitor->previous = scan.snapshot;
      scan.snapshot = (struct Snapshot){0};
    }
  }
  freeScan(&scan);
}

static void resetMonitor(struct Monitoring* monitor) {
  freeSnapshot(&monitor->previous);
  monitor->hasBaseline = false;
  struct ActiveIssue** slot = &issues;
  while (*slot) {
    enum IssueScope scope = (*slot)->scope;
    if (scope == ROOT_ISSUE || scope == BRANCH_ISSUE || scope == SCAN_ISSUE) {
      finishIssue(slot, false, "is no longer monitored");
    } else {
      slot = &(*slot)->next;
    }
  }
}

static void tryOpenConfiguredJournal(const char* configPath) {
  if (!openConfiguredJournal(configPath)) {
    reportIssue(REOPEN_ISSUE, configPath, "open journal next to", strerror(errno));
  } else {
    resolveIssue(REOPEN_ISSUE, configPath, "journal was opened");
  }
}

static void loadOrReloadConfig(const char* configPath,
                               struct Config* config,
                               struct Monitoring* monitor) {
  struct Config next;
  char error[PATH_MAX + 128];
  bool hadConfig = monitor->hasConfig;
  if (!loadConfig(configPath, &next, error, sizeof error)) {
    reportIssue(CONFIG_ISSUE, configPath,
                hadConfig ? "SIGHUP: configuration unchanged for" : "load configuration", error);
    return;
  }
  resolveIssue(CONFIG_ISSUE, configPath, hadConfig ? "was reloaded" : "was loaded");
  bool directoryChanged = !hadConfig || strcmp(config->directory, next.directory) != 0;
  if (hadConfig && directoryChanged) {
    resetMonitor(monitor);
  }
  *config = next;
  monitor->hasConfig = true;
  logEvent(LOG_INFO, "%s directory %s, interval %d s",
           hadConfig ? "SIGHUP: reloaded" : "Configuration loaded:", config->directory,
           config->intervalSeconds);
  if (directoryChanged) {
    scanWatchedTree(config, monitor);
  }
}

static void reloadConfigAndJournal(const char* configPath,
                                   struct Config* config,
                                   struct Monitoring* monitor) {
  tryOpenConfiguredJournal(configPath);
  loadOrReloadConfig(configPath, config, monitor);
}

static bool detachFromTerminal(void) {
  if (setsid() < 0 || chdir("/") < 0) {
    return false;
  }
  int fd = open("/dev/null", O_RDWR);
  if (fd < 0) {
    return false;
  }
  bool ok =
    dup2(fd, STDIN_FILENO) >= 0 && dup2(fd, STDOUT_FILENO) >= 0 && dup2(fd, STDERR_FILENO) >= 0;
  int error = errno;
  if (fd > STDERR_FILENO) {
    close(fd);
  }
  errno = error;
  return ok;
}

static int runDaemon(bool foreground,
                     const sigset_t* signals,
                     const char* configPath,
                     struct Config* config,
                     struct Monitoring* monitor) {
  if (!foreground) {
    pid_t pid = fork();
    if (pid < 0) {
      perror("fork");
      return EXIT_FAILURE;
    }
    if (pid > 0) {
      printf("%ld\n", (long)pid);
      return EXIT_SUCCESS;
    }
  }

  // открываем запись в системный лог
  openlog("lab3-daemon", LOG_PID, LOG_DAEMON);
  int journalError = openConfiguredJournal(configPath) ? 0 : errno;
  char configError[PATH_MAX + 128];
  monitor->hasConfig = loadConfig(configPath, config, configError, sizeof configError);
  runStarted = time(NULL);
  if (monitor->hasConfig) {
    logEvent(LOG_NOTICE, "=== RUN START pid=%ld: directory %s, interval %d s ===", (long)getpid(),
             config->directory, config->intervalSeconds);
  } else {
    logEvent(LOG_NOTICE, "=== RUN START pid=%ld: waiting for config %s ===", (long)getpid(),
             configPath);
  }
  runHasLog = true;
  if (journalError) {
    reportIssue(REOPEN_ISSUE, configPath, "open journal next to", strerror(journalError));
  }
  if (!foreground && !detachFromTerminal()) {
    reportIssue(RUNTIME_ISSUE, "daemon", "detach", strerror(errno));
    logEvent(LOG_NOTICE, "=== RUN END pid=%ld: startup failed ===", (long)getpid());
    return EXIT_FAILURE;
  }
  if (monitor->hasConfig) {
    scanWatchedTree(config, monitor);
  } else {
    reportIssue(CONFIG_ISSUE, configPath, "load configuration", configError);
  }

  for (;;) {
    int interval = monitor->hasConfig ? config->intervalSeconds : CONFIG_RETRY_SECONDS;
    struct timespec delay = {interval, 0};
    int receivedSignal = sigtimedwait(signals, NULL, &delay);
    if (receivedSignal == SIGTERM) {
      logEvent(LOG_NOTICE, "=== RUN END pid=%ld: SIGTERM: stopped ===", (long)getpid());
      return EXIT_SUCCESS;
    }
    if (receivedSignal == SIGHUP) {
      reloadConfigAndJournal(configPath, config, monitor);
    } else if (receivedSignal < 0 && errno == EAGAIN) {
      if (!journal) {
        tryOpenConfiguredJournal(configPath);
      }
      if (monitor->hasConfig) {
        scanWatchedTree(config, monitor);
      } else {
        loadOrReloadConfig(configPath, config, monitor);
      }
    } else if (receivedSignal < 0 && errno != EINTR) {
      reportIssue(RUNTIME_ISSUE, "daemon", "wait for signals", strerror(errno));
      logEvent(LOG_NOTICE, "=== RUN END pid=%ld: signal wait failed ===", (long)getpid());
      return EXIT_FAILURE;
    }
  }
}

static void printUsage(const char* program, FILE* stream) {
  fprintf(stream,
          "Usage: %s [--foreground] [CONFIG]\n"
          "       %s -h | --help\n",
          program, program);
}

static void printDetailedHelp(const char* program) {
  printUsage(program, stdout);
  puts("\nRecursively monitor a directory for changes to files and subdirectories.\n"
       "\nOptions:\n"
       "  --foreground   Stay in the foreground. By default the daemon runs in\n"
       "                 the background and prints its PID.\n"
       "  -h             Show brief usage.\n"
       "  --help         Show this detailed help.\n"
       "\nConfiguration:\n"
       "  CONFIG defaults to ./daemon.conf. Set directory to the directory to\n"
       "  watch and interval_seconds to a positive number of seconds.\n"
       "  Before the first valid configuration, the daemon retries every 5 seconds.\n"
       "  Relative directory paths are resolved from the config file's directory.\n"
       "  If the watched directory is unavailable, the daemon retries each interval.\n"
       "  The daemon writes daemon.log next to the config file.\n"
       "\nSignals:\n"
       "  SIGHUP         Reload the configuration and reopen daemon.log.\n"
       "  SIGTERM        Log a shutdown message and stop.");
  printf("\nExamples:\n  %s --foreground ./daemon.conf\n  %s /path/to/daemon.conf\n", program,
         program);
}

static bool absoluteConfigPath(const char* requested, char* path) {
  if (!*requested) {
    errno = ENOENT;
    return false;
  }
  if (realpath(requested, path)) {
    return true;
  }

  int length;
  if (*requested == '/') {
    length = snprintf(path, PATH_MAX, "%s", requested);
  } else {
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) {
      return false;
    }
    const char* separator = strcmp(cwd, "/") == 0 ? "" : "/";
    length = snprintf(path, PATH_MAX, "%s%s%s", cwd, separator, requested);
  }
  if (length < 0 || length >= PATH_MAX) {
    errno = ENAMETOOLONG;
    return false;
  }
  return true;
}

int main(int argc, char** argv) {
  if (argc == 2 && strcmp(argv[1], "-h") == 0) {
    printUsage(argv[0], stdout);
    return EXIT_SUCCESS;
  }
  if (argc == 2 && strcmp(argv[1], "--help") == 0) {
    printDetailedHelp(argv[0]);
    return EXIT_SUCCESS;
  }
  bool foreground = argc > 1 && strcmp(argv[1], "--foreground") == 0;
  int argument = foreground ? 2 : 1;
  if (argc > argument + 1 || (argc > argument && argv[argument][0] == '-')) {
    printUsage(argv[0], stderr);
    return EXIT_FAILURE;
  }
  const char* requested = argc > argument ? argv[argument] : "daemon.conf";
  char configPath[PATH_MAX];
  if (!absoluteConfigPath(requested, configPath)) {
    fprintf(stderr, "%s: %s\n", requested, strerror(errno));
    return EXIT_FAILURE;
  }

  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGHUP);
  sigaddset(&signals, SIGTERM);
  if (sigprocmask(SIG_BLOCK, &signals, NULL) < 0) {
    perror("sigprocmask");
    return EXIT_FAILURE;
  }
  umask(027);
  struct Config config = {0};
  struct Monitoring monitor = {0};
  int result = runDaemon(foreground, &signals, configPath, &config, &monitor);
  freeSnapshot(&monitor.previous);
  while (issues) {
    removeIssue(&issues);
  }
  if (journal) {
    fclose(journal);
  }
  closelog();
  return result;
}
