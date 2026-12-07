#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdint.h>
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

struct file_entry {
    char *path;
    struct timespec modified;
    off_t size;
};

struct snapshot {
    struct file_entry *files;
    size_t count;
    size_t capacity;
};

static char journal_path[PATH_MAX];
static FILE *journal;
static struct snapshot *collecting;

static bool open_journal(void)
{
    FILE *next = fopen(journal_path, "a");
    if (!next)
        return false;
    if (journal)
        fclose(journal);
    journal = next;
    return true;
}

/* Rotate on the first log entry of a new local day. */
static bool rotate_journal(time_t now)
{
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

    char old_path[PATH_MAX + 3], new_path[PATH_MAX + 3];
    for (int archive = 3; archive > 1; --archive) {
        snprintf(old_path, sizeof old_path, "%s.%d", journal_path, archive - 1);
        snprintf(new_path, sizeof new_path, "%s.%d", journal_path, archive);
        if (rename(old_path, new_path) < 0 && errno != ENOENT)
            return false;
    }
    snprintf(new_path, sizeof new_path, "%s.1", journal_path);
    if (rename(journal_path, new_path) < 0)
        return false;
    if (open_journal())
        return true;

    int error = errno;
    if (rename(new_path, journal_path) < 0)
        syslog(LOG_ERR, "Cannot restore journal after rotation: %s", strerror(errno));
    errno = error;
    return false;
}

static void log_event(int priority, const char *format, ...)
{
    time_t now = time(NULL);
    struct tm local_time;
    char stamp[32] = "unknown time";
    if (!rotate_journal(now))
        syslog(LOG_ERR, "Cannot rotate journal: %s", strerror(errno));
    if (localtime_r(&now, &local_time))
        strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &local_time);

    va_list args;
    if (priority <= LOG_NOTICE) {
        va_start(args, format);
        vsyslog(priority, format, args);
        va_end(args);
    }
    fprintf(journal, "%s ", stamp);
    va_start(args, format);
    vfprintf(journal, format, args);
    va_end(args);
    fputc('\n', journal);
    if (fflush(journal) == EOF)
        syslog(LOG_ERR, "Cannot write journal: %s", strerror(errno));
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
    bool valid = false;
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
            char candidate[PATH_MAX];
            int length;
            if (*value == '/')
                length = snprintf(candidate, sizeof candidate, "%s", value);
            else
                length = snprintf(candidate, sizeof candidate, "%.*s/%s",
                                  (int)(strrchr(path, '/') - path), path, value);
            struct stat st;
            if (length < 0 || (size_t)length >= sizeof candidate ||
                !realpath(candidate, config->directory) ||
                stat(config->directory, &st) < 0 || !S_ISDIR(st.st_mode)) {
                reason = "directory must be an existing directory";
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

static void free_snapshot(struct snapshot *snapshot)
{
    for (size_t i = 0; i < snapshot->count; ++i)
        free(snapshot->files[i].path);
    free(snapshot->files);
    *snapshot = (struct snapshot){0};
}

static bool is_journal_file(const char *path)
{
    size_t length = strlen(journal_path);
    if (strncmp(path, journal_path, length) != 0)
        return false;
    const char *suffix = path + length;
    return *suffix == '\0' ||
           (suffix[0] == '.' && suffix[1] >= '1' && suffix[1] <= '3' && suffix[2] == '\0');
}

/* nftw does not pass user data. collecting points to the active scan. */
static int collect_file(const char *path, const struct stat *st, int type, struct FTW *info)
{
    (void)info;
    if (type == FTW_DNR || type == FTW_NS) {
        errno = type == FTW_DNR ? EACCES : EIO;
        return 1;
    }
    if (type != FTW_F || !S_ISREG(st->st_mode) || is_journal_file(path))
        return 0;

    if (collecting->count == collecting->capacity) {
        size_t capacity = collecting->capacity ? collecting->capacity * 2 : 64;
        if (capacity < collecting->capacity ||
            capacity > SIZE_MAX / sizeof *collecting->files) {
            errno = ENOMEM;
            return 1;
        }
        struct file_entry *files = realloc(collecting->files, capacity * sizeof *files);
        if (!files)
            return 1;
        collecting->files = files;
        collecting->capacity = capacity;
    }
    char *copy = strdup(path);
    if (!copy)
        return 1;
    collecting->files[collecting->count++] = (struct file_entry){copy, st->st_mtim, st->st_size};
    return 0;
}

static int by_path(const void *left, const void *right)
{
    const struct file_entry *first = left;
    const struct file_entry *second = right;
    return strcmp(first->path, second->path);
}

static bool read_snapshot(const char *directory, struct snapshot *snapshot)
{
    collecting = snapshot;
    int status = nftw(directory, collect_file, 16, FTW_PHYS);
    collecting = NULL;
    if (status != 0) {
        int error = errno;
        free_snapshot(snapshot);
        errno = error;
        return false;
    }
    if (snapshot->count > 1)
        qsort(snapshot->files, snapshot->count, sizeof *snapshot->files, by_path);
    return true;
}

static void check_files(const struct config *config, struct snapshot *previous)
{
    struct snapshot current = {0};
    if (!read_snapshot(config->directory, &current)) {
        log_event(LOG_ERR, "Scan failed for %s: %s", config->directory, strerror(errno));
        return;
    }

    size_t before = 0, after = 0, added = 0, modified = 0, deleted = 0;
    while (before < previous->count || after < current.count) {
        const struct file_entry *old = before < previous->count ? &previous->files[before] : NULL;
        const struct file_entry *new = after < current.count ? &current.files[after] : NULL;
        int order = !old ? 1 : !new ? -1 : strcmp(old->path, new->path);
        if (order > 0) {
            log_event(LOG_INFO, "ADDED %s", new->path);
            ++added;
            ++after;
        } else if (order < 0) {
            log_event(LOG_INFO, "DELETED %s", old->path);
            ++deleted;
            ++before;
        } else {
            if (old->modified.tv_sec != new->modified.tv_sec ||
                old->modified.tv_nsec != new->modified.tv_nsec || old->size != new->size) {
                log_event(LOG_INFO, "MODIFIED %s", new->path);
                ++modified;
            }
            ++before;
            ++after;
        }
    }
    log_event(LOG_INFO, "Scan complete: %zu added, %zu modified, %zu deleted",
              added, modified, deleted);
    free_snapshot(previous);
    *previous = current;
}

static void reload(const char *config_path, struct config *config, struct snapshot *previous)
{
    if (!open_journal())
        log_event(LOG_ERR, "Cannot reopen journal: %s", strerror(errno));
    struct config next;
    char error[PATH_MAX + 128];
    if (!load_config(config_path, &next, error, sizeof error)) {
        log_event(LOG_ERR, "SIGHUP: configuration unchanged: %s", error);
        return;
    }
    if (strcmp(config->directory, next.directory) != 0) {
        struct snapshot fresh = {0};
        if (!read_snapshot(next.directory, &fresh)) {
            log_event(LOG_ERR, "SIGHUP: configuration unchanged; scan failed for %s: %s",
                      next.directory, strerror(errno));
            return;
        }
        free_snapshot(previous);
        *previous = fresh;
    }
    *config = next;
    log_event(LOG_INFO, "SIGHUP: reloaded directory %s, interval %d s",
              config->directory, config->interval_seconds);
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
                      struct config *config, struct snapshot *previous)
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

    openlog("lab3-daemon", LOG_PID, LOG_DAEMON);
    if (!foreground && !detach()) {
        log_event(LOG_ERR, "Cannot detach: %s", strerror(errno));
        return EXIT_FAILURE;
    }
    log_event(LOG_NOTICE, "Started PID %ld: directory %s, interval %d s, %zu initial files",
              (long)getpid(), config->directory, config->interval_seconds, previous->count);

    for (;;) {
        struct timespec delay = {config->interval_seconds, 0};
        int signal = sigtimedwait(signals, NULL, &delay);
        if (signal == SIGTERM) {
            log_event(LOG_NOTICE, "SIGTERM: stopped");
            return EXIT_SUCCESS;
        }
        if (signal == SIGHUP)
            reload(config_path, config, previous);
        else if (signal < 0 && errno == EAGAIN)
            check_files(config, previous);
        else if (signal < 0 && errno != EINTR) {
            log_event(LOG_ERR, "Signal wait failed: %s", strerror(errno));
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
    puts("\nRecursively monitor a directory for added, modified, and deleted files.\n"
         "\nOptions:\n"
         "  --foreground   Stay in the foreground. By default the daemon runs in\n"
         "                 the background and prints its PID.\n"
         "  -h             Show brief usage.\n"
         "  --help         Show this detailed help.\n"
         "\nConfiguration:\n"
         "  CONFIG defaults to ./daemon.conf. Set directory to the directory to\n"
         "  watch and interval_seconds to a positive number of seconds.\n"
         "  Relative directory paths are resolved from the config file's directory.\n"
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
    struct snapshot previous = {0};
    if (!read_snapshot(config.directory, &previous)) {
        fprintf(stderr, "Initial scan failed for %s: %s\n", config.directory, strerror(errno));
        return EXIT_FAILURE;
    }
    umask(027);
    if (!open_journal()) {
        fprintf(stderr, "Cannot open %s: %s\n", journal_path, strerror(errno));
        free_snapshot(&previous);
        return EXIT_FAILURE;
    }

    int result = run_daemon(foreground, &signals, config_path, &config, &previous);
    free_snapshot(&previous);
    fclose(journal);
    closelog();
    return result;
}
