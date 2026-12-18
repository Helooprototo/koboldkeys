#include <sys/un.h>

int create_socket(struct sockaddr_un *sock, int *fd, char *socket_path,
                  int unlink_socket);
