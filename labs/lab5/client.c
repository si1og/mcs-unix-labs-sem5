#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

static int connectToServer(const char* host, const char* port) {
  const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
  struct addrinfo* addresses;
  int status = getaddrinfo(host, port, &hints, &addresses);
  if (status != 0) {
    fprintf(stderr, "%s:%s: %s\n", host, port, gai_strerror(status));
    return -1;
  }

  int fd = -1;
  int error = ECONNREFUSED;
  for (const struct addrinfo* address = addresses; address; address = address->ai_next) {
    fd = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
    if (fd >= 0 && connect(fd, address->ai_addr, address->ai_addrlen) == 0) {
      break;
    }
    error = errno;
    if (fd >= 0) {
      close(fd);
      fd = -1;
    }
  }
  freeaddrinfo(addresses);
  if (fd < 0) {
    errno = error;
    perror("connect");
  }
  return fd;
}

static bool writeAll(int fd, const char* buffer, size_t length) {
  while (length > 0) {
    ssize_t count = write(fd, buffer, length);
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      if (count == 0) {
        errno = EIO;
      }
      return false;
    }
    buffer += count;
    length -= (size_t)count;
  }
  return true;
}

static bool relayChat(int socketFd) {
  struct pollfd descriptors[] = {
    {.fd = socketFd, .events = POLLIN},
    {.fd = STDIN_FILENO, .events = POLLIN}
  };
  char buffer[4096];
  for (;;) {
    if (poll(descriptors, sizeof descriptors / sizeof *descriptors, -1) < 0) {
      if (errno == EINTR) {
        continue;
      }
      perror("poll");
      return false;
    }
    if (descriptors[0].revents) {
      ssize_t count = read(socketFd, buffer, sizeof buffer);
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        perror("read from server");
        return false;
      }
      if (count == 0) {
        return true;
      }
      if (!writeAll(STDOUT_FILENO, buffer, (size_t)count)) {
        perror("write to terminal");
        return false;
      }
    }
    if (descriptors[1].revents) {
      ssize_t count = read(STDIN_FILENO, buffer, sizeof buffer);
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        perror("read from terminal");
        return false;
      }
      if (count == 0) {
        shutdown(socketFd, SHUT_WR);
        descriptors[1].fd = -1;
      } else if (!writeAll(socketFd, buffer, (size_t)count)) {
        perror("write to server");
        return false;
      }
    }
  }
}

int main(int argc, char* argv[]) {
  if (argc != 1 && argc != 3) {
    fprintf(stderr, "Usage: %s [host port]\n", argv[0]);
    return EXIT_FAILURE;
  }
  if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    perror("ignore SIGPIPE");
    return EXIT_FAILURE;
  }
  const char* host = argc == 3 ? argv[1] : "127.0.0.1";
  const char* port = argc == 3 ? argv[2] : "5555";
  int socketFd = connectToServer(host, port);
  if (socketFd < 0) {
    return EXIT_FAILURE;
  }
  bool success = relayChat(socketFd);
  close(socketFd);
  return success ? EXIT_SUCCESS : EXIT_FAILURE;
}
