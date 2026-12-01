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
  Client client = {.socket_fd = client_fd, .open_files = NULL};
  printf("Client connected.\n");
  // Buffer for read/write
  size_t capacity = 1024;
  size_t used = 0;
  char *buffer = malloc(capacity);
  if (buffer == NULL) {
    perror("malloc");
    close(client_fd);
    close(serv_fd);
    return EXIT_FAILURE;
  }
  int status = EXIT_SUCCESS;
  int reached_eof = 0;
  while (1) {
    // Grow buffer if full
    if (used == capacity) {
      if (capacity > SIZE_MAX / 2) {
        fprintf(stderr, "Buffer overflow\n");
        status = EXIT_FAILURE;
        break;
      }
      size_t new_capacity = capacity * 2;
      char *new_buffer = realloc(buffer, new_capacity);
      if (new_buffer == NULL) {
        perror("realloc");
        status = EXIT_FAILURE;
        break;
      }
      buffer = new_buffer;
      capacity = new_capacity;
    }
    // read bytes from client
    ssize_t bytes_received = read(client_fd, buffer + used, capacity - used);
    if (bytes_received == -1) {
      if (errno == EINTR) {
        continue;
      }
      perror("read");
      status = EXIT_FAILURE;
      break;
    }
    if (bytes_received == 0) {
      printf("Client disconnected\n");
      reached_eof = 1;
      break;
    }

    // increment how many by number of bytes read
    used += (size_t)bytes_received;
    // Process complete messages and updates used to number of remaning bytes
    if (parse_messages(buffer, &used, &client, directory) == -1) {
      status = EXIT_FAILURE;
      break;
    }
  }
  if (reached_eof && used > 0) {
    fprintf(stderr, "Incomplete messages at end of file\n");
    status = EXIT_FAILURE;
  }
  // Clean Up
  clean_up_files(&client);
  free(buffer);
  close(client_fd);
  close(serv_fd);

  return status;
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

int parse_messages(char *buffer, size_t *length, Client *client,
                   const char *directory) {
  size_t offset = 0;

  while (*length - offset >= 3) {
    const char *msg = buffer + offset;
    size_t available = *length - offset;
    size_t position = 3;

    // OPEN: OP|mode|fd|filename|
    if (memcmp(msg, "OP|", 3) == 0) {
      if (available < 5) {
        break;
      }

      char mode = msg[3];

      if ((mode != 'R' && mode != 'W') || msg[4] != '|') {
        fprintf(stderr, "Invalid OPEN mode\n");
        return -1;
      }

      position = 5;

      size_t fd;

      int result = parse_number_field(msg, available, &position, &fd);

      if (result == 0) {
        break;
      }

      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid OPEN descriptor\n");
        return -1;
      }

      const char *filename = msg + position;

      const char *end = memchr(filename, '|', available - position);

      if (end == NULL) {
        break;
      }

      size_t filename_length = (size_t)(end - filename);

      if (filename_length == 0 ||
          memchr(filename, '/', filename_length) != NULL ||
          memchr(filename, '\0', filename_length) != NULL) {
        fprintf(stderr, "Invalid filename\n");
        return -1;
      }

      if (file_open(client, directory, mode, (int)fd, filename,
                    filename_length) == -1) {
        return -1;
      }

      position = (size_t)(end - msg) + 1;
    }

    // CLOSE: CL|fd|
    else if (memcmp(msg, "CL|", 3) == 0) {
      size_t fd;

      int result = parse_number_field(msg, available, &position, &fd);

      if (result == 0) {
        break;
      }

      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid CLOSE descriptor\n");
        return -1;
      }

      if (file_close(client, (int)fd) == -1) {
        return -1;
      }
    }

    // READ: RE|fd|count|
    else if (memcmp(msg, "RE|", 3) == 0) {
      size_t fd;
      size_t count;

      int result = parse_number_field(msg, available, &position, &fd);

      if (result == 0) {
        break;
      }

      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid READ descriptor\n");
        return -1;
      }

      result = parse_number_field(msg, available, &position, &count);

      if (result == 0) {
        break;
      }

      if (result == -1) {
        fprintf(stderr, "Invalid READ length\n");
        return -1;
      }

      if (file_read(client, (int)fd, count) == -1) {
        return -1;
      }
    }

    // WRITE: WR|fd|length|data|
    else if (memcmp(msg, "WR|", 3) == 0) {
      size_t fd;
      size_t data_length;

      int result = parse_number_field(msg, available, &position, &fd);

      if (result == 0) {
        break;
      }

      if (result == -1 || fd > INT_MAX) {
        fprintf(stderr, "Invalid WRITE descriptor\n");
        return -1;
      }

      result = parse_number_field(msg, available, &position, &data_length);

      if (result == 0) {
        break;
      }

      if (result == -1) {
        fprintf(stderr, "Invalid WRITE length\n");
        return -1;
      }

      // Wait for data and the final delimiter.
      if (data_length >= available - position) {
        break;
      }

      if (msg[position + data_length] != '|') {
        fprintf(stderr, "Invalid WRITE terminator\n");
        return -1;
      }

      if (file_write(client, (int)fd, msg + position, data_length) == -1) {
        return -1;
      }

      position += data_length + 1;
    }

    // LIST: LI|
    else if (memcmp(msg, "LI|", 3) == 0) {
      if (file_list(client, directory) == -1) {
        return -1;
      }
    }

    else {
      fprintf(stderr, "Unsupported message type\n");
      return -1;
    }

    offset += position;
  }

  // Preserve incomplete messages.
  memmove(buffer, buffer + offset, *length - offset);
  *length -= offset;

  return 0;
}
