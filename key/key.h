#ifndef _KEY_H_
#define _KEY_H_

#include "common.h"

enum device_level_control { DEVICE_LIGHT, DEVICE_VOLUME };
bool device_level_valid(enum device_level_control control, const char *level);
int device_level_set(enum device_level_control control, const char *level);
const char *device_level_get(enum device_level_control control);

int init_keys(void);
void deinit_keys(void);


#endif
