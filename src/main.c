#include "config.h"
#include "protocol.h"
#include "socket.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon.h>

#define MAX_CLIENTS 256
#define MAX_THREADS 256
#define ICP_MESSAGE_RELOAD 2
#define ICP_MESSAGE_QUIT 1
int is_running = 1;

struct thread_data {
  const char *device;
  int *clients;
  int *client_count;
  int running;
  struct xkb_state *state;
  pthread_mutex_t *lock;
};

struct thread {
  pthread_t thread;
  struct thread_data data;
};

struct overrides {
  char *config_path;
  struct socket_overrides socket_overrides;
};

struct xkb_data {
  struct xkb_context *context;
  struct xkb_state *state;
  struct xkb_rule_names names;
  struct xkb_keymap *keymap;
};

int parse_args(struct overrides *out, int argc, char **argv) {
  out->config_path = NULL;
  out->socket_overrides.path = NULL;
  out->socket_overrides.unlink_custom_path = 0;
  for (int i = 0; i < argc; i++) {
    if ((strcmp(argv[i], "-c") == 0 || strcmp(argv[i], "--config") == 0) &&
        i < argc + 1) {
      out->config_path = strdup(argv[i + 1]);
    } else if ((strcmp(argv[i], "-s") == 0 ||
                strcmp(argv[i], "--socket") == 0) &&
               i < argc + 1) {
      out->socket_overrides.path = strdup(argv[i + 1]);
    } else if ((strcmp(argv[i], "--unlink-custom-socket-path") == 0) &&
               i < argc + 1) {
      out->socket_overrides.unlink_custom_path = 1;
    } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      printf("USAGE: koboldkeysd [args]\n");
      printf("\n");
      printf("\n");
      printf("ARGS:\n");
      printf("-s --socket [path] | Override the path where koboldkeysd creates "
             "its socket, will also have to be set for any used frontend\n");
      printf("-c --config [path] | Override the path to koboldkeysd conf.ini, "
             "default $XDG_CONFIG_HOME/koboldkeys/conf.ini or "
             "~/.config/koboldkeys/conf.ini\n");
      printf("--unlink-custom-socket-path | Unlink an existing file at the "
             "given path of the socket, by default koboldkeysd only unlinks a "
             "file at the default socket path\n");
      return -1;
    }
  }
  return 0;
}

void free_overrides(struct overrides *overrides) {
  free(overrides->socket_overrides.path);
  free(overrides->config_path);
}

char *keycode_to_keysym(int code, struct xkb_state *state) {
  xkb_keycode_t keycode = code + 8;
  char key_name[64];
  xkb_keysym_t keysym = xkb_state_key_get_one_sym(state, keycode);
  xkb_keysym_get_name(keysym, key_name, sizeof(key_name));
  return strdup(key_name);
}

void *read_loop(void *c) {
  struct thread_data *data = (struct thread_data *)c;

  const char *device = data->device;
  printf("Thread initialized with device: %s\n", device);
  int input_device = open(device, O_RDONLY);
  if(input_device == -1){
    perror("Couldnt open device file");
    return 0;
  }
  struct input_event ev;
  struct pollfd pfds;
  pfds.fd = input_device;
  pfds.events = POLLIN;
  while (data->running) {
    int ready = poll(&pfds, 1, 1);
    if (ready <= 0) {
      continue;
    }
    read(input_device, &ev, sizeof(ev));
    struct timeval time;
    gettimeofday(&time, NULL);
    printf("Sending input events to sockets at time: %lu\n", time.tv_usec);
    fflush(stdout);
    struct koboldkeysd_message msg;
    memset(&msg,0,sizeof(msg)); //valgrind sometimes complained that parts of this struct were uninitialized, so just make sure its all 0
    msg.event = ev;
    msg.control = 0;
    strncpy(msg.device, device, 64);
    xkb_keysym_t ks = xkb_state_key_get_one_sym(data->state, ev.code + 8);
    xkb_keysym_get_name(ks, msg.xkb_keysym, 64);
    for (int i = 0; i < *data->client_count; i++) {
      int sent = send(data->clients[i], &msg, sizeof(msg), MSG_NOSIGNAL);
      if (sent < 0) { // Sending failed, message couldnt even arrive, should
                      // probably stop sending to this client
        pthread_mutex_lock(data->lock);
        *data->client_count -= 1;
        data->clients[i] =
            data->clients[*data->client_count]; // Move last element into the
                                                // spot of previous element
        printf("Removing client: %d\n",i);
        printf("New client count: %d\n",*data->client_count);
        pthread_mutex_unlock(data->lock);
        perror("Error sending");
      }
    }
  }
  return 0;
}

void sigint(int sig) {
  is_running = 0;
  return;
}

int create_xkb(struct xkb_data *out, char *layout) {
  out->context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  printf("Initializing xkb with layout: %s\n",layout);
  struct xkb_rule_names names = {NULL, NULL, layout, NULL, NULL};
  out->names = names;
  out->keymap = xkb_keymap_new_from_names2(out->context, &out->names,
                                           XKB_KEYMAP_FORMAT_TEXT_V2,
                                           XKB_KEYMAP_COMPILE_NO_FLAGS);
  out->state = xkb_state_new(out->keymap);
  return 0;
}

int parse_message(ssize_t n, char msg[256]) {

  if (n > 0) {
    printf("Recieved message: %s with bytes: %lu \n", msg, n);
    if (strcmp(msg, "exit") == 0) {
      printf("Exiting from icp message\n");
      return ICP_MESSAGE_QUIT;
    } else if (strcmp(msg, "reload") == 0) {
      printf("Reloading config from icp message\n");
      return ICP_MESSAGE_RELOAD;
    }
  }
  return 0;
}

int get_incoming_messages(int client_count, int *clients, ssize_t *out_n,
                          char *msg_out, ssize_t msg_size) {

  struct pollfd pfds;
  for (int i = 0; i < client_count; i++) {
    pfds.fd = clients[i];
    pfds.events = POLLIN;
    int incoming = poll(&pfds, 1, 1);
    if (incoming > 0) {
      *out_n = recv(clients[i], msg_out, msg_size, 0);
    }
  }
  return 0;
}
int free_config(struct configuration config) {
  for (int i = 0; i < config.event_count; i++) {
    free((void *)config.events[i]);
  }
  free((void *)config.events);
  free((void *)config.layout);
  return 0;
}
int free_xkb(struct xkb_data xkb) {
  xkb_state_unref(xkb.state);
  xkb_keymap_unref(xkb.keymap);
  xkb_context_unref(xkb.context);
  return 0;
}

int create_threads(struct thread *threads, int event_count, const char **events,
                   int *clients, int *client_count, struct xkb_data xkb,
                   pthread_mutex_t *lock) {
  for (int i = 0; i < event_count; i++) {
    threads[i].data.device = events[i];
    threads[i].data.clients = clients;
    threads[i].data.client_count = client_count;
    threads[i].data.running = 1;
    threads[i].data.state = xkb.state;
    threads[i].data.lock = lock;
    pthread_create(&threads[i].thread, NULL, read_loop,
                   (void *)&threads[i].data);
  }
  return 0;
}
int join_threads(int event_count, struct thread threads[MAX_THREADS - 1]) {

  for (int i = 0; i < event_count; i++) {
    threads[i].data.running = 0;
    pthread_join(threads[i].thread, NULL);
  }
  return 0;
}

int disconnect_client(int client) {
  struct koboldkeysd_message msg;
  memset(&msg, 0, sizeof(msg));
  msg.control = KOBOLDKEYSD_CONTROL_QUIT;
  send(client, &msg, sizeof(msg), MSG_NOSIGNAL);
  return 0;
}

int disconnect_all_clients(int client_count, int *clients) {
  for (int i = 0; i < client_count; i++) {
    disconnect_client(clients[i]);
  }
  return 0;
}

int main(int argc, char **argv) {
  struct input_event ev;
  struct configuration config;
  struct overrides overrides;
  printf("Hello, world!\n");
  signal(SIGINT, sigint);
  signal(SIGTERM, sigint);
  if (parse_args(&overrides, argc, argv) < 0) {
    return 1;
  }
  if (get_config(&config, overrides.config_path)) {
    printf("Error fetching config\n");
    return 1;
  }
  int len;
  int sock_fd;
  struct sockaddr_un sock;
  if (create_socket(&sock, &sock_fd, overrides.socket_overrides) < 0) {
    perror("Error creating socket");
    return 1;
  }
  if (listen(sock_fd, 2) < 0) {
    perror("Error listening");
    return 1;
  }
  socklen_t addrlen = sizeof(sock);
  struct thread threads[MAX_THREADS - 1];
  int clients[MAX_CLIENTS - 1];
  int client_count = 0;
  struct xkb_data xkb;
  create_xkb(&xkb, config.layout);
  printf("Using %d input devices\n", config.event_count);
  pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
  create_threads(threads, config.event_count, config.events, clients,
                 &client_count, xkb, &lock);
  while (is_running == 1) {
    ssize_t n = 0;
    char msg[256];
    memset(msg, 0, sizeof(msg));
    pthread_mutex_lock(&lock);
    get_incoming_messages(client_count, clients, &n, msg, sizeof(msg));
    switch (parse_message(n, msg)) {
    case ICP_MESSAGE_QUIT:
      is_running = 0;
      break;
    case ICP_MESSAGE_RELOAD:
      join_threads(config.event_count, threads);
      struct configuration new_config;
      if(get_config(&new_config, overrides.config_path)){
        printf("Error reloading config, falling back to previous config\n");
      }else{
        free_config(config);
        memcpy(&config,&new_config,sizeof(struct configuration)); // No need to free the new_config here, as the pointers that require freeing now live in config
        free_xkb(xkb);
        create_xkb(&xkb, config.layout);
      }
      create_threads(threads, config.event_count, config.events, clients,
                     &client_count, xkb, &lock);
      break;
    }
    if (client_count < MAX_CLIENTS - 1) {
      clients[client_count] =
          accept(sock_fd, (struct sockaddr *)&sock, &addrlen);
      if (clients[client_count] !=
          -1) { //"accept" didnt return an error, client added
        printf("New client added\n");
        client_count++;
        printf("Total client count: %d\n", client_count);
        pthread_mutex_unlock(&lock);
      } else {
        pthread_mutex_unlock(&lock);
        sleep(
            1); // Dont stress out the cpu if we dont have a pending connection
      }
    }
    pthread_mutex_unlock(&lock);
  }

  printf("Joining threads\n");
  join_threads(config.event_count, threads);
  disconnect_all_clients(client_count, clients);
  printf("Cleaning\n");
  free_config(config);
  free_xkb(xkb);
  unlink(sock.sun_path);
  free_overrides(&overrides);
  return 0;
}
