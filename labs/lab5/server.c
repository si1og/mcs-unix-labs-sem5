#define _POSIX_C_SOURCE 200809L

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_ADDRESS "127.0.0.1"
#define DEFAULT_PORT 5555
#define MAX_CLIENTS 64
#define NICK_SIZE 32
#define TIMESTAMP_SIZE 9
#define INPUT_SIZE 2048
#define OUTPUT_SIZE 16384
#define CHAT_COMMANDS "/nick NAME, /msg NAME[,NAME...] TEXT or /all TEXT"

struct Client {
  int fd;
  char nick[NICK_SIZE];
  char input[INPUT_SIZE];
  size_t inputLength;
  char output[OUTPUT_SIZE];
  size_t outputStart;
  size_t outputLength;
  bool inputClosed;
};

static volatile sig_atomic_t stopping = 0;

static bool temporarilyUnavailable(void) {
  return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
}

static bool setNonblocking(int fd) {
  int flags = fcntl(fd, F_GETFL); // читаем текущие флаги
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0; // записываем фалги с non-block
}

// передаём локальный ipv4 и порт
static int openListener(const char* address, unsigned short port) {
  struct sockaddr_in local = {
    .sin_family = AF_INET,
    .sin_port = htons(port) // переводим порт в набор байтов
  };
  if (inet_pton(AF_INET, address, &local.sin_addr) != 1) {
    errno = EINVAL;
    return -1;
  }

  int fd = socket(AF_INET, SOCK_STREAM, 0); // создаём сокет

  if (fd < 0) {
    return -1;
  }

  // проверяем, что дискриптор помещается
  int reuse = 1;
  if (fd >= FD_SETSIZE) {
    close(fd);
    errno = EMFILE;
    return -1;
  }

// делаем сокет наблокирующим
// + в неопр условиях (перезагрузили хз) выбираем локальный адрес и порт
// + приыязывем сокет к ip
// + переврдим сокет в режим listen
  if (!setNonblocking(fd) ||
      setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse) < 0 ||
      bind(fd, (const struct sockaddr*)&local, sizeof local) < 0 ||
      listen(fd, SOMAXCONN) < 0) {
    int error = errno;
    close(fd);
    errno = error;
    return -1;
  }
  return fd;
}

static void closeClient(struct Client* client) {
  close(client->fd);
  client->fd = -1;
}

static void formatTimestamp(char timestamp[TIMESTAMP_SIZE]) {
  time_t now = time(NULL);
  struct tm localTime;
  if (now == (time_t)-1 || !localtime_r(&now, &localTime) ||
      !strftime(timestamp, TIMESTAMP_SIZE, "%H:%M:%S", &localTime)) {
    strcpy(timestamp, "--:--:--");
  }
}

static void queueText(struct Client* client, const char* text) {
  size_t length = strlen(text);
  if (length > sizeof client->output - client->outputLength) {
    syslog(LOG_WARNING, "Client %d disconnected because its output queue is full", client->fd);
    closeClient(client);
    return;
  }
  if (length > sizeof client->output - client->outputStart - client->outputLength) {
    memmove(client->output, client->output + client->outputStart, client->outputLength);
    client->outputStart = 0;
  }
  memcpy(client->output + client->outputStart + client->outputLength, text, length);
  client->outputLength += length;
}

static void notifyDepartures(struct Client clients[]) {
  bool announced;
  do {
    announced = false;
    for (size_t i = 0; i < MAX_CLIENTS; ++i) {
      struct Client* departed = &clients[i];
      if (departed->fd >= 0 || !departed->nick[0]) {
        continue;
      }

      char timestamp[TIMESTAMP_SIZE];
      formatTimestamp(timestamp);
      char notice[TIMESTAMP_SIZE + NICK_SIZE + 32];
      snprintf(notice, sizeof notice, "[%s] [system] %s left the chat\n",
               timestamp, departed->nick);
      departed->nick[0] = '\0';
      announced = true;
      for (size_t j = 0; j < MAX_CLIENTS; ++j) {
        if (clients[j].fd >= 0 && !clients[j].inputClosed) {
          queueText(&clients[j], notice);
        }
      }
    }
    // Очередь получателя может переполниться и закрыть ещё одно соединение.
  } while (announced);
}

static void writeClient(struct Client* client) {
  ssize_t count = send(client->fd, client->output + client->outputStart, client->outputLength, 0);
  if (count < 0) {
    if (!temporarilyUnavailable()) {
      syslog(LOG_WARNING, "send to client %d: %s", client->fd, strerror(errno));
      closeClient(client);
    }
    return;
  }
  client->outputStart += (size_t)count;
  client->outputLength -= (size_t)count;
  if (client->outputLength == 0) {
    client->outputStart = 0;
    if (client->inputClosed) {
      closeClient(client);
    }
  }
}

static struct Client* findClient(struct Client clients[], const char* nick) {
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    if (clients[i].fd >= 0 && !clients[i].inputClosed && strcmp(clients[i].nick, nick) == 0) {
      return &clients[i];
    }
  }
  return NULL;
}

static bool validNick(const char* nick) {
  size_t length = strlen(nick);
  if (length == 0 || length >= NICK_SIZE) {
    return false;
  }
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)nick[i];
    if (!isalnum(c) && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

static void setNick(struct Client clients[], struct Client* client, const char* nick) {
  if (!validNick(nick)) {
    queueText(client, "ERR nickname must be 1-31 letters, digits, underscores or hyphens\n");
    return;
  }
  struct Client* owner = findClient(clients, nick);
  if (owner && owner != client) {
    queueText(client, "ERR nickname already in use\n");
    return;
  }
  strcpy(client->nick, nick);
  char response[NICK_SIZE + 12];
  snprintf(response, sizeof response, "OK nick %s\n", nick);
  queueText(client, response);
}

static char* splitWord(char* text) {
  char* next = strchr(text, ' ');
  if (!next) {
    return text + strlen(text);
  }
  *next++ = '\0';
  return next + strspn(next, " ");
}

static bool collectRecipients(struct Client clients[], char* name, bool recipients[]) {
  for (;;) {
    char* comma = strchr(name, ',');
    if (comma) {
      *comma = '\0';
    }
    struct Client* recipient = *name ? findClient(clients, name) : NULL;
    if (!recipient) {
      return false;
    }
    recipients[recipient - clients] = true;
    if (!comma) {
      return true;
    }
    name = comma + 1;
  }
}

static void handleLine(struct Client clients[], struct Client* client, char* line, size_t length) {
  for (size_t i = 0; i < length; ++i) {
    unsigned char c = (unsigned char)line[i];
    if ((c < ' ' && c != '\t') || c == 127) {
      queueText(client, "ERR invalid character in line\n");
      return;
    }
  }

  char* arguments = splitWord(line);
  if (strcmp(line, "/nick") == 0) {
    setNick(clients, client, arguments);
    return;
  }
  bool broadcast = strcmp(line, "/all") == 0;
  if (!broadcast && strcmp(line, "/msg") != 0) {
    queueText(client, "ERR use " CHAT_COMMANDS "\n");
    return;
  }
  if (!client->nick[0]) {
    queueText(client, "ERR set a nickname with /nick first\n");
    return;
  }

  char* message = broadcast ? arguments : splitWord(arguments);
  if (!*message) {
    queueText(client, "ERR message text is required\n");
    return;
  }
  bool recipients[MAX_CLIENTS] = {false};
  if (!broadcast && !collectRecipients(clients, arguments, recipients)) {
    queueText(client, "ERR recipient is not connected\n");
    return;
  }

  char timestamp[TIMESTAMP_SIZE];
  formatTimestamp(timestamp);
  char text[INPUT_SIZE + TIMESTAMP_SIZE + NICK_SIZE + 32];
  snprintf(text, sizeof text, "[%s] [%s] %s: %s\n", timestamp,
           broadcast ? "all" : "private", client->nick, message);
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    if ((broadcast || recipients[i]) && clients[i].fd >= 0 && !clients[i].inputClosed) {
      queueText(&clients[i], text);
    }
  }
}

static void readClient(struct Client clients[], struct Client* client) {
  ssize_t count = recv(client->fd, client->input + client->inputLength,
                       sizeof client->input - client->inputLength, 0);
  if (count < 0) {
    if (!temporarilyUnavailable()) {
      syslog(LOG_WARNING, "recv from client %d: %s", client->fd, strerror(errno));
      closeClient(client);
    }
    return;
  }
  if (count == 0) {
    client->inputClosed = true;
    if (client->outputLength == 0) {
      closeClient(client);
    }
    return;
  }

  char* line = client->input;
  char* end = line + client->inputLength + (size_t)count;
  while (line < end) {
    char* newline = memchr(line, '\n', (size_t)(end - line));
    if (!newline) {
      break;
    }
    char* lineEnd = newline;
    if (lineEnd > line && lineEnd[-1] == '\r') {
      --lineEnd;
    }
    *lineEnd = '\0';
    handleLine(clients, client, line, (size_t)(lineEnd - line));
    if (client->fd < 0) {
      return;
    }
    line = newline + 1;
  }
  client->inputLength = (size_t)(end - line);
  if (client->inputLength == sizeof client->input) {
    syslog(LOG_WARNING, "Client %d disconnected because its input line is too long", client->fd);
    closeClient(client);
    return;
  }
  memmove(client->input, line, client->inputLength);
}

static bool acceptClient(int listener, struct Client clients[]) {
  int fd = accept(listener, NULL, NULL);
  if (fd < 0) {
    if (temporarilyUnavailable() || errno == ECONNABORTED) {
      return true;
    }
    syslog(LOG_ERR, "accept: %s", strerror(errno));
    return false;
  }
  if (fd >= FD_SETSIZE || !setNonblocking(fd)) {
    syslog(LOG_WARNING, "Cannot use client socket %d", fd);
    close(fd);
    return true;
  }
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    struct Client* client = &clients[i];
    if (client->fd < 0) {
      client->fd = fd;
      client->nick[0] = '\0';
      client->inputLength = 0;
      client->outputStart = 0;
      client->outputLength = 0;
      client->inputClosed = false;
      queueText(client, "Chat ready. Use " CHAT_COMMANDS "\n");
      return true;
    }
  }
  syslog(LOG_WARNING, "Client limit reached");
  close(fd);
  return true;
}

static void stopServer(int signalNumber) {
  (void)signalNumber;
  stopping = 1;
}

static bool installSignals(sigset_t* waitMask) {
  sigset_t stopMask;
  sigemptyset(&stopMask);
  sigaddset(&stopMask, SIGINT);
  sigaddset(&stopMask, SIGTERM);
  struct sigaction stop = {.sa_handler = stopServer};
  struct sigaction ignore = {.sa_handler = SIG_IGN};
  sigemptyset(&stop.sa_mask);
  sigemptyset(&ignore.sa_mask);
  if (sigprocmask(SIG_BLOCK, &stopMask, waitMask) < 0 ||
      sigaction(SIGINT, &stop, NULL) < 0 || sigaction(SIGTERM, &stop, NULL) < 0 ||
      sigaction(SIGPIPE, &ignore, NULL) < 0) {
    return false;
  }
  sigdelset(waitMask, SIGINT);
  sigdelset(waitMask, SIGTERM);
  return true;
}

// здесь прохидмися по клиентам
static int serveClients(int listener, const sigset_t* waitMask) {
  static struct Client clients[MAX_CLIENTS];

  // инициализируем с дескриптером -1
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    clients[i].fd = -1;
  }

  int result = EXIT_SUCCESS;

  while (!stopping) {
    fd_set readers, writers;
    FD_ZERO(&readers);
    FD_ZERO(&writers);
    FD_SET(listener, &readers);
    int highestFd = listener;
    for (size_t i = 0; i < MAX_CLIENTS; ++i) {
      const struct Client* client = &clients[i];
      if (client->fd < 0) {
        continue;
      }

      // трекаем события от клиентов
      if (!client->inputClosed) {
        FD_SET(client->fd, &readers);
      }
      if (client->outputLength > 0) {
        FD_SET(client->fd, &writers);
      }
      if (client->fd > highestFd) {
        highestFd = client->fd;
      }
    }

    // - highestFd - верхняя граница проерки для pselect
    // - на readers ждлём подкоючения или отправки сообщения
    // - writers - сокеты клиентов, на которых есть, что отправить
    // 1) NULL - особые события
    // 2) NULL - ожидание без тайм-аута
    if (pselect(highestFd + 1, &readers, &writers, NULL, NULL, waitMask) < 0) {
        //                                                        ↑ - разрешаем события во время wait (SIGINT, SIGTERM)
      if (errno == EINTR) {
        continue;
      }

      syslog(LOG_ERR, "pselect: %s", strerror(errno));
      result = EXIT_FAILURE;
      break;
    }

    for (size_t i = 0; i < MAX_CLIENTS; ++i) {
      struct Client* client = &clients[i];

      if (client->fd >= 0 && FD_ISSET(client->fd, &writers)) {
        writeClient(client);
      }

      if (client->fd >= 0 && FD_ISSET(client->fd, &readers)) {
        readClient(clients, client);
      }
    }

    notifyDepartures(clients);
    if (FD_ISSET(listener, &readers) && !acceptClient(listener, clients)) {
      result = EXIT_FAILURE;
      break;
    }
  }
  for (size_t i = 0; i < MAX_CLIENTS; ++i) {
    if (clients[i].fd >= 0) {
      closeClient(&clients[i]);
    }
  }
  return result;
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

static pid_t startDaemon(void) {
  int readyPipe[2];
  if (pipe(readyPipe) < 0) {
    return -1;
  }
  pid_t pid = fork();
  if (pid < 0) {
    int error = errno;
    close(readyPipe[0]);
    close(readyPipe[1]);
    errno = error;
    return -1;
  }
  if (pid > 0) {
    close(readyPipe[1]);
    char ready;
    ssize_t count;
    do {
      count = read(readyPipe[0], &ready, 1);
    } while (count < 0 && errno == EINTR);
    int error = errno;
    close(readyPipe[0]);
    if (count != 1) {
      errno = count < 0 ? error : EIO;
      return -1;
    }
    return pid;
  }

  close(readyPipe[0]);
  if (!detachFromTerminal() || write(readyPipe[1], "1", 1) != 1) {
    syslog(LOG_ERR, "start daemon: %s", strerror(errno));
    _exit(EXIT_FAILURE);
  }
  close(readyPipe[1]);
  return 0;
}

static void usage(FILE* output, const char* program) {
  fprintf(output, "Usage: %s [-f] [-b IPv4-address] [-p port]\n"
                  "  -f  Run in the foreground\n"
                  "  -b  Listen address (default: %s)\n"
                  "  -p  Listen port (default: %d)\n"
                  "  -h  Show this help\n", program, DEFAULT_ADDRESS, DEFAULT_PORT);
}

int main(int argc, char* argv[]) {
  const char* address = DEFAULT_ADDRESS;
  unsigned short port = DEFAULT_PORT;
  bool foreground = false;
  int option;
  while ((option = getopt(argc, argv, "fb:p:h")) != -1) {
    switch (option) {
      case 'f':
        foreground = true;
        break;
      case 'b':
        address = optarg;
        break;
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
      case 'h':
        usage(stdout, argv[0]);
        return EXIT_SUCCESS;
      default:
        usage(stderr, argv[0]);
        return EXIT_FAILURE;
    }
  }
  if (optind != argc) {
    usage(stderr, argv[0]);
    return EXIT_FAILURE;
  }

  openlog("lab5-chat", LOG_PID, LOG_DAEMON);
  int listener = openListener(address, port);
  if (listener < 0) {
    int error = errno;
    syslog(LOG_ERR, "open listener %s:%u: %s", address, (unsigned)port, strerror(error));
    fprintf(stderr, "Cannot listen on %s:%u: %s\n", address, (unsigned)port, strerror(error));
    return EXIT_FAILURE;
  }
  sigset_t waitMask;
  if (!installSignals(&waitMask)) {
    syslog(LOG_ERR, "set up signals: %s", strerror(errno));
    perror("set up signals");
    close(listener);
    return EXIT_FAILURE;
  }
  if (!foreground) {
    pid_t pid = startDaemon();
    if (pid != 0) {
      if (pid < 0) {
        syslog(LOG_ERR, "start daemon: %s", strerror(errno));
        perror("start daemon");
      } else {
        printf("%ld\n", (long)pid);
      }
      close(listener);
      return pid < 0 ? EXIT_FAILURE : EXIT_SUCCESS;
    }
  } else {
    fprintf(stderr, "Listening on %s:%u\n", address, (unsigned)port);
  }
  syslog(LOG_NOTICE, "Listening on %s:%u", address, (unsigned)port);
  int result = serveClients(listener, &waitMask);
  close(listener);
  syslog(LOG_NOTICE, "Chat stopped");
  closelog();
  return result;
}
