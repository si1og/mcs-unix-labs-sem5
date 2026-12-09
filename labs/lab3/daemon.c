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

struct config {
    char directory[PATH_MAX];
    int interval_seconds;
};

enum issue_scope {
    ROOT_ISSUE,
    BRANCH_ISSUE,
    SCAN_ISSUE,
    CONFIG_ISSUE,
    REOPEN_ISSUE,
    RUNTIME_ISSUE
};

struct active_issue {
    enum issue_scope scope;
    char *path;
    const char *operation;
    char *reason;
    size_t number;
    struct active_issue *next;
};

struct system_problem {
    int error;
    size_t number;
};

struct monitoring {
    struct snapshot previous;
    bool has_baseline;
};

static char journal_path[PATH_MAX];
static FILE *journal;
static time_t run_started;
static bool run_has_log;
static bool journal_needs_header;
static int rotation_step;
static size_t last_issue_number;
static struct active_issue *issues;

static bool open_journal(void)
{
    FILE *next = fopen(journal_path, "a");
    if (!next)
        return false;
    if (journal) {
        struct stat old, new;
        if (fstat(fileno(journal), &old) < 0 || fstat(fileno(next), &new) < 0 ||
            old.st_dev != new.st_dev || old.st_ino != new.st_ino)
            journal_needs_header = true;
        fclose(journal);
    }
    journal = next;
    return true;
}

/* Rotate on the first log entry of a new local day. */
static bool rotate_journal(time_t now)
{
    if (rotation_step == 0) {
        struct stat st;
        struct tm current, previous;
        if (fstat(fileno(journal), &st) < 0)
            return false;
        if (st.st_size == 0)
            return true;
        if (!localtime_r(&now, &current) || !localtime_r(&st.st_mtime, &previous))
            return false;
        if (current.tm_year == previous.tm_year && current.tm_yday == previous.tm_yday)
            return true;
        rotation_step = 3;
    }

    char old_path[PATH_MAX + 3], new_path[PATH_MAX + 3];
    for (; rotation_step > 1; --rotation_step) {
        snprintf(old_path, sizeof old_path, "%s.%c", journal_path, '0' + rotation_step - 1);
        snprintf(new_path, sizeof new_path, "%s.%c", journal_path, '0' + rotation_step);
        if (rename(old_path, new_path) < 0 && errno != ENOENT)
            return false;
    }
    snprintf(new_path, sizeof new_path, "%s.1", journal_path);
    if (rename(journal_path, new_path) < 0)
        return false;
    if (open_journal()) {
        rotation_step = 0;
        return true;
    }

    int error = errno;
    if (rename(new_path, journal_path) < 0)
        return false;
    errno = error;
    return false;
}

/* Journal failures must be reported without writing to the same journal. */
static void update_system_problem(struct system_problem *problem, const char *operation, int error)
{
    if (problem->error == error)
        return;
    if (!error) {
        syslog(LOG_NOTICE, "RESOLVED #%zu: %s", problem->number, operation);
    } else {
        if (!problem->error)
            problem->number = ++last_issue_number;
        syslog(LOG_ERR, "ERROR #%zu: %s: %s", problem->number, operation, strerror(error));
    }
    problem->error = error;
}

static void timestamp(time_t value, char *stamp, size_t size)
{
    struct tm local_time;
    if (!localtime_r(&value, &local_time) ||
        !strftime(stamp, size, "%Y-%m-%d %H:%M:%S", &local_time))
        snprintf(stamp, size, "unknown time");
}

static void log_event(int priority, const char *format, ...)
{
    va_list args;
    if (priority <= LOG_NOTICE) {
        va_start(args, format);
        vsyslog(priority, format, args);
        va_end(args);
    }

    static struct system_problem rotation_problem, write_problem;
    time_t now = time(NULL);
    char stamp[32];
    timestamp(now, stamp, sizeof stamp);
    int rotation_error = rotate_journal(now) ? 0 : (errno ? errno : EIO);
    update_system_problem(&rotation_problem, "rotate journal", rotation_error);

    clearerr(journal);
    if (journal_needs_header && run_has_log) {
        char started[32];
        timestamp(run_started, started, sizeof started);
        fprintf(journal, "%s === RUN CONTINUED pid=%ld started=%s ===\n",
                stamp, (long)getpid(), started);
    }
    fprintf(journal, "%s ", stamp);
    va_start(args, format);
    vfprintf(journal, format, args);
    va_end(args);
    fputc('\n', journal);
    int write_error = fflush(journal) == EOF || ferror(journal) ? (errno ? errno : EIO) : 0;
    update_system_problem(&write_problem, "write journal", write_error);
    if (!write_error) {
        journal_needs_header = false;
        run_has_log = true;
    }
}

static struct active_issue **issue_slot(enum issue_scope scope, const char *path)
{
    struct active_issue **slot = &issues;
    while (*slot && ((*slot)->scope != scope || strcmp((*slot)->path, path) != 0))
        slot = &(*slot)->next;
    return slot;
}

static void report_issue(enum issue_scope scope, const char *path,
                         const char *operation, const char *reason)
{
    static struct system_problem memory_problem;
    struct active_issue **slot = issue_slot(scope, path);
    struct active_issue *issue = *slot;
    if (issue && strcmp(issue->operation, operation) == 0 && strcmp(issue->reason, reason) == 0)
        return;

    char *copy = strdup(reason);
    if (!copy) {
        update_system_problem(&memory_problem, "track active errors", ENOMEM);
        return;
    }
    bool changed = issue != NULL;
    if (!issue) {
        char *key = strdup(path);
        issue = malloc(sizeof *issue);
        if (!issue || !key) {
            free(key);
            free(issue);
            free(copy);
            update_system_problem(&memory_problem, "track active errors", ENOMEM);
            return;
        }
        *issue = (struct active_issue){.scope = scope, .path = key, .number = ++last_issue_number};
        *slot = issue;
    }
    free(issue->reason);
    issue->reason = copy;
    issue->operation = operation;
    log_event(LOG_ERR, "ERROR #%zu%s: %s %s: %s", issue->number, changed ? " changed" : "",
              operation, path, issue->reason);
    update_system_problem(&memory_problem, "track active errors", 0);
}

static void remove_issue(struct active_issue **slot)
{
    struct active_issue *issue = *slot;
    *slot = issue->next;
    free(issue->reason);
    free(issue->path);
    free(issue);
}

static void finish_issue(struct active_issue **slot, bool restored, const char *reason)
{
    struct active_issue *issue = *slot;
    log_event(LOG_NOTICE, "%s #%zu: %s %s", restored ? "RESOLVED" : "CLOSED",
              issue->number, issue->path, reason);
    remove_issue(slot);
}

static void resolve_issue(enum issue_scope scope, const char *path, const char *reason)
{
    struct active_issue **slot = issue_slot(scope, path);
    if (*slot)
        finish_issue(slot, true, reason);
}

// для чтения конфига
static char *trim(char *str)
{
    while (isspace((unsigned char)*str))
        ++str;
    char *end = str + strlen(str);
    while (end > str && isspace((unsigned char)end[-1]))
        --end;
    *end = '\0';
    return str;
}

static bool load_config(const char *path, struct config *config, char *error, size_t error_size)
{
    FILE *input = fopen(path, "r");
    if (!input) {
        snprintf(error, error_size, "%s: %s", path, strerror(errno));
        return false;
    }

    char *line = NULL;
    size_t capacity = 0;
    size_t number = 0;
    bool has_directory = false;
    bool has_interval = false;
    // валидность конфига
    bool valid = false;
    // причина, по которой ломается конфиг
    const char *reason = NULL;

    while (getline(&line, &capacity, input) >= 0) {
        ++number;
        char *key = trim(line);
        // скипаем комменты
        if (*key == '\0' || *key == '#')
            continue;
        char *value = strchr(key, '=');
        if (!value) {
            reason = "expected key=value";
            break;
        }
        // читаем ключ-значние
        *value++ = '\0';
        key = trim(key);
        value = trim(value);
        if (strcmp(key, "directory") == 0) {
            if (has_directory || *value == '\0') {
                reason = "expected one nonempty directory value";
                break;
            }
            int length;
            if (*value == '/')
                length = snprintf(config->directory, sizeof config->directory, "%s", value);
            else {
                while (value[0] == '.' && value[1] == '/')
                    value += 2;
                length = snprintf(config->directory, sizeof config->directory, "%.*s/%s",
                                  (int)(strrchr(path, '/') - path), path, value);
            }
            if (length < 0 || (size_t)length >= sizeof config->directory) {
                reason = "directory path is too long";
                break;
            }
            has_directory = true;
        } else if (strcmp(key, "interval_seconds") == 0) {
            char *end;
            errno = 0;
            long interval = strtol(value, &end, 10);
            if (has_interval || errno || end == value || *end != '\0' ||
                interval < 1 || interval > INT_MAX) {
                reason = "expected one positive integer interval_seconds";
                break;
            }
            config->interval_seconds = (int)interval;
            has_interval = true;
        } else {
            reason = "unknown configuration key";
            break;
        }
    }
    if (reason)
        snprintf(error, error_size, "%s:%zu: %s", path, number, reason);
    else if (!feof(input))
        snprintf(error, error_size, "Cannot read %s: %s", path, strerror(errno));
    else if (!has_directory || !has_interval)
        snprintf(error, error_size, "%s: directory and interval_seconds are required", path);
    else
        valid = true;
    free(line);
    fclose(input);
    return valid;
}

static void update_branch_issues(const struct scan_result *scan)
{
    for (const struct scan_problem *problem = scan->problems; problem; problem = problem->next)
        report_issue(BRANCH_ISSUE, problem->path, problem->operation, strerror(problem->error));
    struct active_issue **slot = &issues;
    while (*slot) {
        struct active_issue *issue = *slot;
        if (issue->scope != BRANCH_ISSUE || scan_skipped_path(scan, issue->path)) {
            slot = &issue->next;
            continue;
        }
        bool restored = snapshot_contains(&scan->snapshot, issue->path);
        finish_issue(slot, restored, restored ? "is accessible again" : "is no longer present in the scan");
    }
}

static void log_entry(const char *action, const struct snapshot_entry *entry)
{
    log_event(LOG_INFO, "%s %s%s", action, entry->directory ? "directory " : "", entry->path);
}

static void compare_snapshots(const struct snapshot *previous, const struct snapshot *current,
                              bool partial)
{
    size_t before = 0, after = 0, added = 0, modified = 0, deleted = 0;
    while (before < previous->count || after < current->count) {
        const struct snapshot_entry *old = before < previous->count ? &previous->entries[before] : NULL;
        const struct snapshot_entry *new = after < current->count ? &current->entries[after] : NULL;
        int order = !old ? 1 : !new ? -1 : strcmp(old->path, new->path);
        if (order > 0) {
            log_entry("ADDED", new);
            ++added;
            ++after;
        } else if (order < 0) {
            log_entry("DELETED", old);
            ++deleted;
            ++before;
        } else {
            bool permissions_changed = old->permissions != new->permissions;
            bool file_changed = !new->directory &&
                (old->modified.tv_sec != new->modified.tv_sec ||
                 old->modified.tv_nsec != new->modified.tv_nsec || old->size != new->size);
            if (old->directory != new->directory) {
                log_entry("DELETED", old);
                log_entry("ADDED", new);
                ++deleted;
                ++added;
            } else if (permissions_changed) {
                log_event(LOG_INFO, "MODIFIED %s%s (permissions %04o -> %04o)",
                          new->directory ? "directory " : "", new->path,
                          (unsigned)old->permissions, (unsigned)new->permissions);
                ++modified;
            } else if (file_changed) {
                log_entry("MODIFIED", new);
                ++modified;
            }
            ++before;
            ++after;
        }
    }
    if (!partial || added || modified || deleted)
        log_event(LOG_INFO, "Scan %s: %zu added, %zu modified, %zu deleted",
                  partial ? "partial" : "complete", added, modified, deleted);
}

static void check_files(const struct config *config, struct monitoring *monitor)
{
    const char *directory = config->directory;
    struct scan_result scan = {0};
    if (!read_snapshot(directory, journal_path, &scan)) {
        report_issue(SCAN_ISSUE, directory, "collect snapshot for", strerror(errno));
    } else if (scan.root_error) {
        report_issue(ROOT_ISSUE, directory, scan.root_operation, strerror(scan.root_error));
    } else {
        resolve_issue(ROOT_ISSUE, directory, "is accessible again");
        update_branch_issues(&scan);
        if (!preserve_skipped_entries(&scan, &monitor->previous)) {
            report_issue(SCAN_ISSUE, directory, "preserve unchecked entries in", strerror(errno));
        } else {
            resolve_issue(SCAN_ISSUE, directory, "can be scanned again");
            if (monitor->has_baseline)
                compare_snapshots(&monitor->previous, &scan.snapshot, scan.problems != NULL);
            else {
                log_event(LOG_INFO, "Monitoring started: %s, %zu initial entries%s", directory,
                          scan.snapshot.count, scan.problems ? " (partial scan)" : "");
                monitor->has_baseline = true;
            }
            free_snapshot(&monitor->previous);
            monitor->previous = scan.snapshot;
            scan.snapshot = (struct snapshot){0};
        }
    }
    free_scan(&scan);
}

static void reset_monitor(struct monitoring *monitor)
{
    free_snapshot(&monitor->previous);
    monitor->has_baseline = false;
    struct active_issue **slot = &issues;
    while (*slot) {
        enum issue_scope scope = (*slot)->scope;
        if (scope == ROOT_ISSUE || scope == BRANCH_ISSUE || scope == SCAN_ISSUE)
            finish_issue(slot, false, "is no longer monitored");
        else
            slot = &(*slot)->next;
    }
}

static void reload(const char *config_path, struct config *config, struct monitoring *monitor)
{
    if (!open_journal())
        report_issue(REOPEN_ISSUE, journal_path, "reopen journal", strerror(errno));
    else
        resolve_issue(REOPEN_ISSUE, journal_path, "was reopened");
    struct config next;
    char error[PATH_MAX + 128];
    if (!load_config(config_path, &next, error, sizeof error)) {
        report_issue(CONFIG_ISSUE, config_path, "SIGHUP: configuration unchanged for", error);
        return;
    }
    resolve_issue(CONFIG_ISSUE, config_path, "was reloaded");
    bool directory_changed = strcmp(config->directory, next.directory) != 0;
    if (directory_changed)
        reset_monitor(monitor);
    *config = next;
    log_event(LOG_INFO, "SIGHUP: reloaded directory %s, interval %d s",
              config->directory, config->interval_seconds);
    if (directory_changed)
        check_files(config, monitor);
}

static bool detach(void)
{
    if (setsid() < 0 || chdir("/") < 0)
        return false;
    int fd = open("/dev/null", O_RDWR);
    if (fd < 0)
        return false;
    bool ok = dup2(fd, STDIN_FILENO) >= 0 && dup2(fd, STDOUT_FILENO) >= 0 &&
              dup2(fd, STDERR_FILENO) >= 0;
    int error = errno;
    if (fd > STDERR_FILENO)
        close(fd);
    errno = error;
    return ok;
}

static int run_daemon(bool foreground, const sigset_t *signals, const char *config_path,
                      struct config *config, struct monitoring *monitor)
{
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
    run_started = time(NULL);
    log_event(LOG_NOTICE, "=== RUN START pid=%ld: directory %s, interval %d s ===",
              (long)getpid(), config->directory, config->interval_seconds);
    if (!foreground && !detach()) {
        report_issue(RUNTIME_ISSUE, "daemon", "detach", strerror(errno));
        log_event(LOG_NOTICE, "=== RUN END pid=%ld: startup failed ===", (long)getpid());
        return EXIT_FAILURE;
    }
    check_files(config, monitor);

    for (;;) {
        struct timespec delay = {config->interval_seconds, 0};
        int signal = sigtimedwait(signals, NULL, &delay);
        if (signal == SIGTERM) {
            log_event(LOG_NOTICE, "=== RUN END pid=%ld: SIGTERM: stopped ===", (long)getpid());
            return EXIT_SUCCESS;
        }
        if (signal == SIGHUP)
            reload(config_path, config, monitor);
        else if (signal < 0 && errno == EAGAIN)
            check_files(config, monitor);
        else if (signal < 0 && errno != EINTR) {
            report_issue(RUNTIME_ISSUE, "daemon", "wait for signals", strerror(errno));
            log_event(LOG_NOTICE, "=== RUN END pid=%ld: signal wait failed ===", (long)getpid());
            return EXIT_FAILURE;
        }
    }
}

static void usage(const char *program, FILE *stream)
{
    fprintf(stream, "Usage: %s [--foreground] [CONFIG]\n"
                    "       %s -h | --help\n", program, program);
}

static void detailed_help(const char *program)
{
    usage(program, stdout);
    puts("\nRecursively monitor a directory for changes to files and subdirectories.\n"
         "\nOptions:\n"
         "  --foreground   Stay in the foreground. By default the daemon runs in\n"
         "                 the background and prints its PID.\n"
         "  -h             Show brief usage.\n"
         "  --help         Show this detailed help.\n"
         "\nConfiguration:\n"
         "  CONFIG defaults to ./daemon.conf. Set directory to the directory to\n"
         "  watch and interval_seconds to a positive number of seconds.\n"
         "  Relative directory paths are resolved from the config file's directory.\n"
         "  If the watched directory is unavailable, the daemon retries each interval.\n"
         "  The daemon writes daemon.log next to the config file.\n"
         "\nSignals:\n"
         "  SIGHUP         Reload the configuration and reopen daemon.log.\n"
         "  SIGTERM        Log a shutdown message and stop.");
    printf("\nExamples:\n  %s --foreground ./daemon.conf\n  %s /path/to/daemon.conf\n",
           program, program);
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "-h") == 0) {
        usage(argv[0], stdout);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && strcmp(argv[1], "--help") == 0) {
        detailed_help(argv[0]);
        return EXIT_SUCCESS;
    }
    bool foreground = argc > 1 && strcmp(argv[1], "--foreground") == 0;
    int argument = foreground ? 2 : 1;
    if (argc > argument + 1 || (argc > argument && argv[argument][0] == '-')) {
        usage(argv[0], stderr);
        return EXIT_FAILURE;
    }
    const char *requested = argc > argument ? argv[argument] : "daemon.conf";
    char config_path[PATH_MAX], error[PATH_MAX + 128];
    if (!realpath(requested, config_path)) {
        fprintf(stderr, "%s: %s\n", requested, strerror(errno));
        return EXIT_FAILURE;
    }
    int length = snprintf(journal_path, sizeof journal_path, "%.*s/daemon.log",
                          (int)(strrchr(config_path, '/') - config_path), config_path);
    if (length < 0 || (size_t)length >= sizeof journal_path) {
        fprintf(stderr, "Journal path is too long\n");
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
    struct config config;
    if (!load_config(config_path, &config, error, sizeof error)) {
        fprintf(stderr, "%s\n", error);
        return EXIT_FAILURE;
    }
    umask(027);
    if (!open_journal()) {
        fprintf(stderr, "Cannot open %s: %s\n", journal_path, strerror(errno));
        return EXIT_FAILURE;
    }

    struct monitoring monitor = {0};
    int result = run_daemon(foreground, &signals, config_path, &config, &monitor);
    free_snapshot(&monitor.previous);
    while (issues)
        remove_issue(&issues);
    fclose(journal);
    closelog();
    return result;
}
