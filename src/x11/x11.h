#ifndef X11_X11_H
#define X11_X11_H

#include "plat/plat.h"

plat_result x11_open(plat **out, const plat_config *cfg, const char *display);

#endif
