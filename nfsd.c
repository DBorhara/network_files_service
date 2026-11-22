#define _POSIX_C_SOURCE 200809L

#include "nfsd.h"
#include <errno.h>
#include <limits.h>
#include <netdb.h> //getaddrinfo(), struct addrinfo
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h> // socket(), bind()
#include <unistd.h>     // close()

static int parse_number_field(const char *msg, size_t available,
                              size_t *position, size_t *number);
// argc - 3
// argv[0] - "./nfsd" , argv[1] - port # "15000" , arg[2] - directory "files",
// argv[3] - NULL
int main(int argc, char *argv[]) {
  if (argc != 3) {
    fprintf(stderr, "Socket requires only 2 args: port and directory");
    exit(EXIT_FAILURE);
  }

  errno = 0;
  // Convert str to long "15000" -> 15000
  char *end; // pointer to where conversion stops from str to long
  long port = strtol(argv[1], &end, 10);
  char *directory = argv[2];

  if (errno == ERANGE || end == argv[1] || *end != '\0' || port < 1 ||
      port > 65535) {
    fprintf(stderr, "Invalid port number\n");
    exit(EXIT_FAILURE);
  }

  // hints tells getaddrinfo what kind of address we want
  struct addrinfo hints = {0};

  hints.ai_flags = AI_PASSIVE;     // 1-Get address for listening server
  hints.ai_family = AF_UNSPEC;     // 0-Accept IPv4 or IPv6
  hints.ai_socktype = SOCK_STREAM; // 1-Use TCP stream socket

  // linked list of hints for getaddrinfo to populate
  struct addrinfo *list;

  // populates local service address(NULL) list with our address requirements
  // from hints
  int result = getaddrinfo(NULL, argv[1], &hints, &list);

  if (result != 0) {
    fprintf(stderr, "getaddrinfo: %s\n",
            gai_strerror(result)); // gai_strerror converts getaddrinfo error
                                   // code to human readable string
    exit(EXIT_FAILURE);
  }

  // Initialize server file descriptor
  int serv_fd = -1;

  // Loop through and create a socket for the first valid socket in the list
  for (struct addrinfo *info = list; info != NULL; info = info->ai_next) {
    serv_fd = socket(info->ai_family, info->ai_socktype, info->ai_protocol);
    if (serv_fd == -1) {
      continue;
    }

    // Successful bind
    if (bind(serv_fd, info->ai_addr, info->ai_addrlen) == 0) {
      break;
    }
    close(serv_fd);
    serv_fd = -1;
  }

  freeaddrinfo(list);

  if (serv_fd == -1) {
    fprintf(stderr, "Unable to bind socket\n");
    exit(EXIT_FAILURE);
  }

  // Listen on port
  if (listen(serv_fd, 5) == -1) {
    perror("listen");
    close(serv_fd);
    exit(EXIT_FAILURE);
  }

  printf("Listening on port: %ld\n", port);
  printf("Directory: %s\n", directory);

  // Wait for client connection
  int client_fd = accept(serv_fd, NULL, NULL);

  if (client_fd == -1) {
    perror("accept");
    close(serv_fd);
    exit(EXIT_FAILURE);
  }

  printf("Client connected.\n");
  char buffer[1024]; // Buffer for read/write
  size_t used = 0;   // stores number of processed bytes from buffer
  while (1) {
    // read bytes from client
    ssize_t bytes_received =
        read(client_fd, buffer + used, sizeof(buffer) - used);
    if (bytes_received == -1) {
      if (errno == EINTR) {
        continue;
      }
      perror("read");
      break;
    }
    if (bytes_received == 0) {
      printf("Client disconnected\n");
      break;
    }

    // increment how many by number of bytes read
    used += (size_t)bytes_received;
    // Process complete messages and updates used to number of remaning bytes
    if (parse_messages(buffer, &used) == -1) {
      break;
    }
  }
  if (used > 0) {
    fprintf(stderr, "Connection terminated with incomplete data\n");
  }
  close(client_fd);
  close(serv_fd);
  return EXIT_SUCCESS;
}

static int parse_number_field(const char *msg, size_t available,
                              size_t *position, size_t *number) {
  const char *start = msg + *position;

  const char *end = memchr(start, '|', available - *position);

  if (end == NULL) {
    return 0;
  }
  if (end == start) {
    return -1;
  }
  size_t value = 0;

  for (const char *p = start; p < end; p++) {
    if (*p < '0' || *p > '9') {
      return -1;
    }

    size_t digit = (size_t)(*p - '0');
    if (value > (SIZE_MAX - digit) / 10) {
      return -1;
    }
    // ASCII Conversion, one at a time
    value = value * 10 + digit;
  }
  *position = (size_t)(end - msg) + 1;
  *number = value;

  return 1;
}

// buffer: bytes received, length: number of valid bytes in buffer
// First iteration is checking "LI|"
int parse_messages(char *buffer, size_t *length) {
  size_t offset = 0;              // Track position in buffer
  while (*length - offset >= 3) { // check  if enough space in buffer
    const char *msg = buffer + offset;
    size_t available = *length - offset;
    size_t position = 3;
    // TODO: Implment list logic
    if (memcmp(msg, "LI|", 3) == 0) { // LIST LI |
      printf("Parsed LIST request\n");
    } else if (memcmp(msg, "CL|", 3) == 0) { // CLOSE CL |
      size_t fd;

      int result = parse_number_field(msg, available, &position, &fd);

      if (result == 0) {
        break;
      }
      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid CLOSE request\n");
        return -1;
      }
      printf("Parse CLOSE request: fd=%zu\n", fd);
    } else if (memcmp(msg, "RE|", 3) == 0) { // READ RE | fd | byte count
      size_t fd;
      size_t count;

      // Parse number for fd
      int result = parse_number_field(msg, available, &position, &fd);
      if (result == 0) {
        break;
      }
      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid READ file descriptor\n");
        return -1;
      }
      // Parse number for byte count
      result = parse_number_field(msg, available, &position, &count);
      if (result == 0) {
        break;
      }
      if (result == -1) {
        fprintf(stderr, "Invalid READ byte length\n");
        return -1;
      }
      printf("Parsed READ request: fd=%zu || count=%zu\n", fd, count);

      // OP | R | 1 | foo |
      // 01 2 3 4 5 6 789 10
    } else if (memcmp(msg, "OP|", 3) == 0) {
      // Make sure mode+delimiter exists
      if (available < 5) {
        break;
      }

      // Check for valid mode + delimiter
      char mode = msg[3];
      char mode_delimiter = msg[4];
      if ((mode != 'R' && mode != 'W') || mode_delimiter != '|') {
        fprintf(stderr, "Not a valid OPEN mode\n");
        return -1;
      }

      // Parse fd and move past delimite
      size_t fd;
      position = 5;
      int result = parse_number_field(msg, available, &position, &fd);
      if (result == 0) {
        break;
      }
      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid OPEN file descriptor\n");
        return -1;
      }

      // Get first byte of file_name
      const char *file_name = msg + position;
      // Get final delimiter
      const char *end = memchr(file_name, '|', available - position);
      if (end == NULL) {
        break;
      }
      // Calulate filename's length
      size_t file_name_len = (size_t)(end - file_name);

      if (file_name_len == 0 || memchr(file_name, '/', file_name_len) != NULL ||
          memchr(file_name, '\0', file_name_len) != NULL) {
        fprintf(stderr, "Not a valid filename\n");
        return -1;
      }
      printf("Parse OPEN: mode=%c fd=%zu file_name-%.*s\n", mode, fd,
             (int)file_name_len, file_name);

      // Go past final delimiter
      position = (size_t)(end - msg) + 1;
    }

    else {
      fprintf(stderr, "Unsupported message type\n");
      return -1;
    }

    offset += position; // Move up to next unread byte after "|"
  }
  // Use memove to move reamining bytes up in the buffer and preserve those
  // bytes for next read() call
  memmove(buffer, buffer + offset, *length - offset);
  *length -= offset;
  return 0;
}
