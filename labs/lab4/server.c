#define _XOPEN_SOURCE 700
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <syslog.h>
#include <unistd.h>

#define DEFAULT_PORT 8080
#define DEFAULT_ROOT "build/www"
#define REQUEST_LIMIT 8192
#define CLIENT_TIMEOUT 10

static volatile sig_atomic_t listenerFd = -1;

static bool sendAll(int clientFd, const void* data, size_t size) {
  const char* position = data;
  while (size > 0) {
    ssize_t sent = send(clientFd, position, size, 0);
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    if (sent <= 0) {
      syslog(LOG_WARNING, "send: %s", strerror(sent < 0 ? errno : EIO));
      return false;
    }
    position += sent;
    size -= (size_t)sent;
  }
  return true;
}

static bool sendHeader(int clientFd, int status, const char* reason,
                       const char* contentType, off_t size) {
  const char* allow = status == 405 ? "Allow: GET, HEAD\r\n" : ""; // добавили HEAD
  char header[512];
  int length = snprintf(header, sizeof header,
                        "HTTP/1.1 %d %s\r\nContent-Type: %s\r\n"
                        "Content-Length: %jd\r\n%sConnection: close\r\n\r\n",
                        status, reason, contentType, (intmax_t)size, allow);
  return length > 0 && (size_t)length < sizeof header &&
         sendAll(clientFd, header, (size_t)length);
}

static void sendError(int clientFd, int status, const char* reason,
                      const char* detail, bool headOnly) {
  syslog(status >= 500 ? LOG_ERR : LOG_WARNING, "%d %s: %s", status, reason, detail);
  char body[128];
  int length = snprintf(body, sizeof body, "%d %s\n", status, reason);
  if (length > 0 && (size_t)length < sizeof body &&
      sendHeader(clientFd, status, reason, "text/plain; charset=utf-8", length) && !headOnly) {
    sendAll(clientFd, body, (size_t)length);
  }
}

static bool readRequest(int clientFd, char request[REQUEST_LIMIT + 1], bool* headOnly) {
  size_t used = 0;
  while (used < REQUEST_LIMIT) {
    ssize_t count = recv(clientFd, request + used, REQUEST_LIMIT - used, 0);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        sendError(clientFd, 408, "Request Timeout", "waiting for request headers", *headOnly);
      } else {
        syslog(LOG_WARNING, "recv: %s", strerror(errno));
      }
      return false;
    }
    if (count == 0) {
      if (used > 0) {
        sendError(clientFd, 400, "Bad Request", "incomplete request headers", *headOnly);
      }
      return false;
    }
    used += (size_t)count;
    request[used] = '\0';

    // добавили такой флаг
    *headOnly = strncmp(request, "HEAD ", 5) == 0;
    char* end = strstr(request, "\r\n\r\n");
    if (end) {
      *strstr(request, "\r\n") = '\0';
      return true;
    }
    if (memchr(request, '\0', used)) {
      sendError(clientFd, 400, "Bad Request", "NUL in request headers", *headOnly);
      return false;
    }
  }
  sendError(clientFd, 431, "Request Header Fields Too Large", "request exceeds header limit",
            *headOnly);
  return false;
}

static int hexDigit(unsigned char c) {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return -1;
}

static bool decodePath(char* path) {
  char* output = path;
  for (const char* input = path; *input && *input != '?'; ++input) {
    unsigned char c = (unsigned char)*input;
    if (c == '%') {
      if (!input[1] || !input[2]) {
        return false;
      }
      int high = hexDigit((unsigned char)input[1]);
      int low = hexDigit((unsigned char)input[2]);
      if (high < 0 || low < 0) {
        return false;
      }
      c = (unsigned char)(high * 16 + low);
      input += 2;
    }
    if (c < ' ' || c == 127) {
      return false;
    }
    *output++ = (char)c;
  }
  *output = '\0';
  return true;
}

// чтобы не пошли гулять по фс
static bool staysWithinRoot(const char* path) {
  size_t depth = 0;
  while (*path) {
    path += strspn(path, "/");
    size_t length = strcspn(path, "/");
    if (length == 2 && path[0] == '.' && path[1] == '.') {
      if (depth == 0) {
        return false;
      }
      --depth;
    } else if (length > 1 || (length == 1 && path[0] != '.')) {
      ++depth;
    }
    path += length;
  }
  return true;
}

// перевёл на realpath
static char* resolvePath(const char* absoluteRoot, const char* path) {
  if (!staysWithinRoot(path)) {
    errno = EACCES;
    return NULL;
  }

  size_t rootLength = strlen(absoluteRoot);
  size_t size = rootLength + strlen(path) + 1;
  char* candidate = malloc(size);
  if (!candidate) {
    return NULL;
  }
  snprintf(candidate, size, "%s%s", rootLength == 1 ? "" : absoluteRoot, path);
  char* resolved = realpath(candidate, NULL);
  int error = errno;
  free(candidate);
  if (!resolved) {
    errno = error;
    return NULL;
  }
  if (strncmp(resolved, absoluteRoot, rootLength) != 0 ||
      (rootLength > 1 && resolved[rootLength] != '\0' && resolved[rootLength] != '/')) {
    free(resolved);
    errno = EACCES;
    return NULL;
  }
  return resolved;
}

static const char* contentType(const char* path) {
  const char* extension = strrchr(path, '.');
  if (!extension) {
    return "application/octet-stream";
  }
  if (strcmp(extension, ".html") == 0) {
    return "text/html; charset=utf-8";
  }
  if (strcmp(extension, ".txt") == 0) {
    return "text/plain; charset=utf-8";
  }
  if (strcmp(extension, ".jpg") == 0 || strcmp(extension, ".jpeg") == 0) {
    return "image/jpeg";
  }
  if (strcmp(extension, ".png") == 0) {
    return "image/png";
  }
  return "application/octet-stream";
}

static int openFile(int rootFd, char* path) {
  char* state;
  char* name = strtok_r(path, "/", &state);
  if (!name) {
    errno = ENOENT;
    return -1;
  }

  int directoryFd = rootFd;
  for (;;) {
    char* next = strtok_r(NULL, "/", &state);
    int fd = -1;
    if (strcmp(name, "..") == 0 || strcmp(name, ".") == 0) {
      errno = EACCES;
    } else {
      int flags = O_RDONLY | O_NOFOLLOW | O_NONBLOCK;
      fd = openat(directoryFd, name, next ? flags | O_DIRECTORY : flags);
    }
    int error = errno;
    if (directoryFd != rootFd) {
      close(directoryFd);
    }
    if (fd < 0 || !next) {
      errno = error;
      return fd;
    }
    directoryFd = fd;
    name = next;
  }
}

static void sendFile(int clientFd, int fd, const char* type, bool headOnly) {
  struct stat file;
  if (fstat(fd, &file) < 0) {
    sendError(clientFd, 500, "Internal Server Error", strerror(errno), headOnly);
    return;
  }
  if (!S_ISREG(file.st_mode)) {
    sendError(clientFd, 403, "Forbidden", "requested object is not a regular file", headOnly);
    return;
  }
  if (!sendHeader(clientFd, 200, "OK", type, file.st_size) || headOnly) {
    return;
  }

  char buffer[16384];
  off_t remaining = file.st_size;
  while (remaining > 0) {
    size_t size = remaining < (off_t)sizeof buffer ? (size_t)remaining : sizeof buffer;
    ssize_t count = read(fd, buffer, size);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      syslog(LOG_ERR, "read file: %s", count < 0 ? strerror(errno) : "file was truncated");
      return;
    }
    if (!sendAll(clientFd, buffer, (size_t)count)) {
      return;
    }
    remaining -= count;
  }
}

static void handleClient(int clientFd, int rootFd, const char* absoluteRoot) {
  const struct timeval timeout = {.tv_sec = CLIENT_TIMEOUT};
  if (setsockopt(clientFd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) < 0 ||
      setsockopt(clientFd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) < 0) {
    sendError(clientFd, 500, "Internal Server Error", strerror(errno), false);
    return;
  }
  char request[REQUEST_LIMIT + 1];
  // сам флаг
  bool headOnly = false;
  if (!readRequest(clientFd, request, &headOnly)) {
    return;
  }

  char* separator = strchr(request, ' ');
  if (!separator) {
    sendError(clientFd, 400, "Bad Request", "missing request target", headOnly);
    return;
  }
  *separator = '\0';
  char* path = separator + 1;
  char* version = strchr(path, ' ');
  if (!version || *path != '/') {
    sendError(clientFd, 400, "Bad Request", "invalid request line", headOnly);
    return;
  }
  *version++ = '\0';
  if (strcmp(version, "HTTP/1.0") != 0 && strcmp(version, "HTTP/1.1") != 0) {
    sendError(clientFd, 400, "Bad Request", "expected HTTP/1.0 or HTTP/1.1", headOnly);
    return;
  }
  if (!headOnly && strcmp(request, "GET") != 0) {
    sendError(clientFd, 405, "Method Not Allowed", "only GET and HEAD are supported", false);
    return;
  }
  if (!decodePath(path)) {
    sendError(clientFd, 400, "Bad Request", "invalid URL encoding", headOnly);
    return;
  }
  char* resolved = resolvePath(absoluteRoot, path);
  char index[] = "index.html";
  const char* type = NULL;
  int fd = -1;
  if (resolved) {
    char* relativePath = resolved + strlen(absoluteRoot);
    if (*relativePath == '\0') {
      relativePath = index;
    }
    type = contentType(relativePath);
    fd = openFile(rootFd, relativePath);
  }
  if (fd >= 0) {
    // + сюда head
    sendFile(clientFd, fd, type, headOnly);
    close(fd);
  } else if (errno == EACCES || errno == EPERM || errno == ELOOP) {
    sendError(clientFd, 403, "Forbidden", strerror(errno), headOnly);
  } else if (errno == ENOENT || errno == ENOTDIR || errno == ENAMETOOLONG) {
    sendError(clientFd, 404, "Not Found", strerror(errno), headOnly);
  } else {
    sendError(clientFd, 500, "Internal Server Error", strerror(errno), headOnly);
  }
  free(resolved);
}

static int openListener(unsigned short port) {
  // исп. адреса ipv4
  // + стримим сокет
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    return -1;
  }
  const struct sockaddr_in address = {
    .sin_family = AF_INET, // ipv4
    .sin_port = htons(port), // кладём порт
    .sin_addr.s_addr = htonl(INADDR_LOOPBACK) // наш ip
  };
  int reuse = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0 ||
      bind(fd, (const struct sockaddr*)&address, sizeof address) < 0 ||
      listen(fd, SOMAXCONN) < 0) {
    int error = errno;
    close(fd);
    errno = error;
    return -1;
  }
  return fd;
}

static void stopServer(int signalNumber) {
  (void)signalNumber;
  int error = errno;
  if (listenerFd >= 0) {
    // A closed listener also wakes a parent blocked in accept().
    int fd = listenerFd;
    listenerFd = -1;
    close(fd);
  }
  errno = error;
}

static bool installSignals(void) {
  struct sigaction ignore = {.sa_handler = SIG_IGN};
  struct sigaction stop = {.sa_handler = stopServer};
  sigemptyset(&ignore.sa_mask);
  sigemptyset(&stop.sa_mask);
  sigaddset(&stop.sa_mask, SIGINT);
  sigaddset(&stop.sa_mask, SIGTERM);
  return sigaction(SIGPIPE, &ignore, NULL) == 0 &&
         sigaction(SIGCHLD, &ignore, NULL) == 0 &&
         sigaction(SIGINT, &stop, NULL) == 0 &&
         sigaction(SIGTERM, &stop, NULL) == 0;
}

static void serveClients(int rootFd, const char* absoluteRoot) {
  while (listenerFd >= 0) {
    int clientFd = accept(listenerFd, NULL, NULL);
    if (clientFd < 0) {
      if (listenerFd >= 0 && errno != EINTR) {
        syslog(LOG_ERR, "accept: %s", strerror(errno));
        sleep(1);
      }
      continue;
    }

    pid_t child = fork();
    if (child == 0) {
      stopServer(0);
      struct sigaction terminate = {.sa_handler = SIG_DFL};
      sigemptyset(&terminate.sa_mask);
      sigaction(SIGINT, &terminate, NULL);
      sigaction(SIGTERM, &terminate, NULL);
      handleClient(clientFd, rootFd, absoluteRoot);
      close(clientFd);
      close(rootFd);
      _exit(EXIT_SUCCESS);
    }
    if (child < 0) {
      syslog(LOG_ERR, "fork: %s", strerror(errno));
    }
    close(clientFd);
  }
}

static bool detachFromTerminal(void) {
  if (setsid() < 0 || chdir("/") < 0) {
    return false;
  }
  int fd = open("/dev/null", O_RDWR);
  if (fd < 0) {
    return false;
  }
  bool success = dup2(fd, STDIN_FILENO) >= 0 && dup2(fd, STDOUT_FILENO) >= 0 &&
                 dup2(fd, STDERR_FILENO) >= 0;
  int error = errno;
  if (fd > STDERR_FILENO) {
    close(fd);
  }
  errno = error;
  return success;
}

static void usage(FILE* output, const char* program) {
  fprintf(output, "Usage: %s [-f] [-p port] [-r document-root]\n"
                  "  -f  Run in the foreground\n"
                  "  -p  Loopback TCP port (default: %d)\n"
                  "  -r  Directory with static files (default: %s)\n"
                  "  -h  Show this help\n", program, DEFAULT_PORT, DEFAULT_ROOT);
}

int main(int argc, char* argv[]) {
  const char* root = DEFAULT_ROOT;
  unsigned short port = DEFAULT_PORT;
  bool foreground = false;
  int option;
  while ((option = getopt(argc, argv, "fhp:r:")) != -1) {
    switch (option) {
      case 'f':
        foreground = true;
        break;
      case 'h':
        usage(stdout, argv[0]);
        return EXIT_SUCCESS;
      case 'p': {
        char* end;
        long value = strtol(optarg, &end, 10);
        if (end == optarg || *end || value < 1 || value > 65535) {
          fprintf(stderr, "Invalid port: %s\n", optarg);
          return EXIT_FAILURE;
        }
        port = (unsigned short)value;
        break;
      }
      case 'r':
        root = optarg;
        break;
      default:
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
  }
  if (optind != argc) {
    usage(stderr, argv[0]);
    return EXIT_FAILURE;
  }

  openlog("lab4-web", LOG_PID, LOG_DAEMON);

  // через realpath
  char absoluteRoot[PATH_MAX];
  if (!realpath(root, absoluteRoot)) {
    int error = errno;
    syslog(LOG_ERR, "resolve document root %s: %s", root, strerror(error));
    fprintf(stderr, "%s: %s\n", root, strerror(error));
    return EXIT_FAILURE;
  }
  int rootFd = open(absoluteRoot, O_RDONLY | O_DIRECTORY);
  if (rootFd < 0) {
    int error = errno;
    syslog(LOG_ERR, "open document root %s: %s", absoluteRoot, strerror(error));
    fprintf(stderr, "%s: %s\n", absoluteRoot, strerror(error));
    return EXIT_FAILURE;
  }
  // открываем лиснер и соот сокет
  listenerFd = openListener(port);
  if (listenerFd < 0 || !installSignals()) {
    syslog(LOG_ERR, "initialize server: %s", strerror(errno));
    perror("initialize server");
    close(rootFd);
    return EXIT_FAILURE;
  }
  if (!foreground) {
    pid_t pid = fork();
    if (pid < 0) {
      syslog(LOG_ERR, "fork daemon: %s", strerror(errno));
      perror("fork daemon");
      close(rootFd);
      return EXIT_FAILURE;
    }
    if (pid > 0) {
      printf("%ld\n", (long)pid);
      close(rootFd);
      return EXIT_SUCCESS;
    }
    if (!detachFromTerminal()) {
      syslog(LOG_ERR, "detach daemon: %s", strerror(errno));
      close(rootFd);
      return EXIT_FAILURE;
    }
  }

  syslog(LOG_NOTICE, "listening on 127.0.0.1:%u", (unsigned)port);
  serveClients(rootFd, absoluteRoot);
  syslog(LOG_NOTICE, "server stopped");
  close(rootFd);
  closelog();
  return EXIT_SUCCESS;
}
