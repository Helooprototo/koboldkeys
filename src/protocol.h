#include <linux/input.h>
#include <xkbcommon/xkbcommon.h>

#define KOBOLDKEYSD_CONTROL_QUIT -1

struct koboldkeysd_message{
  int control;
  struct input_event event;
  char xkb_keysym[64];
  char device[64];
};
