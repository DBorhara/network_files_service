#include <stddef.h>
#define _POSIX_C_SOURCE 200909L

#include "nfsd.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int write_all(int fd, const void *data, size_t len) {
  const char *buffer = data;
  size_t total = 0;

  while (total < len) {
    ssize_t w = write(fd, buffer + total, len - total);
    if (w == -1 && errno == EINTR) {
      continue;
    }
    if (w <= 0) {
      return -1;
    }
    total += (size_t)w;
  }
  return 0;
}

static int send_ok(Client *client) {
  return write_all(client->socket_fd, "OK|", 3);
}
static int send_error(Client *client, int code) {
  char resp[16];
  int n = snprintf(resp, sizeof(resp), "ER|%02d|", code);
  if (n < 0 || (size_t)n >= sizeof(resp)) {
    return -1;
  }
  return write_all(client->socket_fd, resp, (size_t)n);
}
static int send_text(Client *client, const void *data, size_t len) {
  char header[64];
  int n = snprintf(header, sizeof(header), "TX|%zu|", len);
  if (n < 0 || (size_t)n >= sizeof(header)) {
    return -1;
  }
  if (write_all(client->socket_fd, header, (size_t)n) == -1) {
    return -1;
  }
  if (write_all(client->socket_fd, data, len) == -1) {
    return -1;
  }
  return write_all(client->socket_fd, "|", 1);
}

static OpenFile *find_open_file(Client *client, int fd) {
  for (OpenFile *file = client->open_files; file != NULL; file = file->next) {
    if (file->client_fd == fd) {
      return file;
    }
  }
  return NULL;
}

// TODO: Helper file for paths, OPEN, CLOSE
static char *make_path(const char *directory, const char *file_name) {
  size_t dir_len = strlen(directory);
  size_t name_len = strlen(file_name);

  if (dir_len > SIZE_MAX - 2 || name_len > SIZE_MAX - dir_len - 2) {
    return NULL;
  }
  // +2  for / and \0
  size_t len = dir_len + name_len + 2;

  char *path = malloc(len);

  if (path == NULL) {
    return NULL;
  }
  snprintf(path, len, "%s/%s", directory, file_name);
  return path;
}

int file_open(Client *client, const char *directory, char mode, int fd,
              const char *name, size_t name_len) {
  // Error for reusing open descriptor
  if (find_open_file(client, fd) != NULL) {
    return send_error(client, 1);
  }

  char *file_name = malloc(name_len + 1);
  if (file_name == NULL) {
    return send_error(client, 10);
  }
  memcpy(file_name, name, name_len);
  file_name[name_len] = '\0';

  // Checking for conflicting access within client
  for (OpenFile *file = client->open_files; file != NULL; file = file->next) {
    if (strcmp(file->filename, file_name) == 0) {
      if (file->mode == 'W' || mode == 'W') {
        int code = (file->mode == 'W') ? 14 : 13;
        free(file_name);
        return send_error(client, code);
      }
    }
  }
  char *path = make_path(directory, file_name);
  if (path == NULL) {
    free(file_name);
    return send_error(client, 10);
  }
  OpenFile *file = malloc(sizeof(*file));
  if (file == NULL) {
    free(path);
    free(file_name);
    return send_error(client, 10);
  }
  int flags = (mode == 'R') ? O_RDONLY : (O_WRONLY | O_CREAT | O_TRUNC);

  int os_fd = open(path, flags, 0600);

  free(path);
  if (os_fd == -1) {
    int code = (errno == ENOENT) ? 11 : 10;
    free(file);
    free(file_name);
    return send_error(client, code);
  }
  file->client_fd = fd;
  file->os_fd = os_fd;
  file->mode = mode;
  file->filename = file_name;

  file->next = client->open_files;
  client->open_files = file;

  return send_ok(client);
}

int file_close(Client *client, int fd) {
  OpenFile **current = &client->open_files;
  while (*current != NULL) {
    if ((*current)->client_fd == fd) {
      break;
    }
    current = &(*current)->next;
  }
  if (*current == NULL) {
    return send_error(client, 12);
  }
  OpenFile *file = *current;

  *current = file->next;

  int result = close(file->os_fd);
  free(file->filename);
  free(file);

  if (result == -1) {
    return send_error(client, 10);
  }

  return send_ok(client);
}

int file_write(Client *client, int fd, const char *data, size_t len) {
  OpenFile *file = find_open_file(client, fd);
  if (file == NULL) {
    return send_error(client, 12);
  }
  if (file->mode != 'W') {
    return send_error(client, 13);
  }
  if (write_all(file->os_fd, data, len) == -1) {
    return send_error(client, 10);
  }
  return send_ok(client);
}

int file_read(Client *client, int fd, size_t count) {
  OpenFile *file = find_open_file(client, fd);
  if (file == NULL) {
    return send_error(client, 12);
  }
  if (file->mode != 'R') {
    return send_error(client, 14);
  }

  char *data = malloc(count == 0 ? 1 : count);
  if (data == NULL) {
    return send_error(client, 10);
  }
  ssize_t bytes_read;

  do {
    bytes_read = read(file->os_fd, data, count);
  } while (bytes_read == -1 && errno == EINTR);
  if (bytes_read == -1) {
    free(data);
    return send_error(client, 10);
  }

  int result = send_text(client, data, (size_t)bytes_read);

  free(data);
  return result;
}

static char file_status(Client *client, const char *name) {
  char status = '-';

  for (OpenFile *file = client->open_files; file != NULL; file = file->next) {
    if (strcmp(file->filename, name) == 0) {
      if (file->mode == 'W') {
        status = 'w';
      }
      status = 'r';
    }
  }
  return status;
}

static int append_line(char **buffer, size_t *length, size_t *capacity,
                       char status, const char *name) {
  size_t name_length = strlen(name);

  if (*length > SIZE_MAX - 3 || name_length > SIZE_MAX - *length - 3) {
    return -1;
  }

  size_t needed = *length + name_length + 3;

  if (needed > *capacity) {
    size_t new_capacity = *capacity;

    while (new_capacity < needed) {
      if (new_capacity > SIZE_MAX / 2) {
        new_capacity = needed;
        break;
      }

      new_capacity *= 2;
    }

    char *new_buffer = realloc(*buffer, new_capacity);

    if (new_buffer == NULL) {
      return -1;
    }

    *buffer = new_buffer;
    *capacity = new_capacity;
  }

  (*buffer)[(*length)++] = status;
  (*buffer)[(*length)++] = ' ';

  memcpy(*buffer + *length, name, name_length);
  *length += name_length;

  (*buffer)[(*length)++] = '\n';

  return 0;
}

int file_list(Client *client, const char *directory) {
  DIR *dir = opendir(directory);

  if (dir == NULL) {
    return send_error(client, 10);
  }

  size_t capacity = 256;
  size_t length = 0;

  char *body = malloc(capacity);

  if (body == NULL) {
    closedir(dir);
    return send_error(client, 10);
  }

  struct dirent *entry;

  while ((entry = readdir(dir)) != NULL) {
    // Skip the current and parent directory entries.
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }

    char *path = make_path(directory, entry->d_name);

    if (path == NULL) {
      free(body);
      closedir(dir);
      return send_error(client, 10);
    }

    // Include regular files only, not subdirectories.
    struct stat info;

    int regular = (stat(path, &info) == 0 && S_ISREG(info.st_mode));

    free(path);

    if (!regular) {
      continue;
    }

    char status = file_status(client, entry->d_name);

    if (append_line(&body, &length, &capacity, status, entry->d_name) == -1) {
      free(body);
      closedir(dir);
      return send_error(client, 10);
    }
  }

  closedir(dir);

  int result = send_text(client, body, length);

  free(body);

  return result;
}

void clean_up_files(Client *client) {
  OpenFile *file = client->open_files;

  while (file != NULL) {
    OpenFile *next = file->next;

    close(file->os_fd);
    free(file->filename);
    free(file);

    file = next;
  }

  client->open_files = NULL;
}
