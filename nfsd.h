#ifndef NFSD_H
#define NFSD_H

#include <stddef.h>

// Struct Defintions
typedef struct OpenFile {
  int client_fd;
  int os_fd;
  char mode;
  char *filename;
  struct OpenFile *next;
} OpenFile;

typedef struct Client {
  int socket_fd;
  OpenFile *open_files;
} Client;

// Function Prototypes
int parse_messages(char *buffer, size_t *length, Client *client,
                   const char *directory);

int file_open(Client *client, const char *directory, char mode, int fd,
              const char *name, size_t name_len);

int file_close(Client *client, int fd);
int file_read(Client *client, int fd, size_t count);
int file_write(Client *client, int fd, const char *data, size_t len);
int file_list(Client *client, const char *directory);

void clean_up_files(Client *client);

#endif
