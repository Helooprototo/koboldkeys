#include <ini.h>

struct configuration{
  const char** events;
  int event_count;
  char* layout;
  char* socket_path;
  int unlink_socket;
};


int get_config(struct configuration* out,char* override);
int free_config(struct configuration config);
