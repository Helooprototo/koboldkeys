#include <linux/input.h>
#include <xkbcommon/xkbcommon.h>

struct koboldkeysd_message{
  int control;
  struct input_event event;
  char xkb_keysym[64];
  char device[64];
};
