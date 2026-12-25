#include "plat/plat.h"
#include "os/os.h"
#include "x11/x11.h"

plat_result plat_open(plat **out, const plat_config *cfg)
{
    if (!out || *out || !cfg) return (plat_result){.code = PLAT_INVALID};
    char display[OS_PATH_MAX];
    switch (cfg->backend) {
    case PLAT_AUTO: case PLAT_X11: {
        os_err error = os_env_get("DISPLAY", display, sizeof display);
        if (error == OS_OK && display[0]) return x11_open(out, cfg, display);
        if (error == OS_E_RANGE) return (plat_result){PLAT_CAPACITY, PLAT_X11, 0};
        if (cfg->backend == PLAT_X11) return (plat_result){PLAT_NO_DISPLAY, PLAT_X11, 0};
        os_err wl = os_env_get("WAYLAND_DISPLAY", display, sizeof display);
        if (wl != OS_E_RANGE && (wl != OS_OK || !display[0]))
            wl = os_env_get("WAYLAND_SOCKET", display, sizeof display);
        if (wl == OS_E_RANGE || (wl == OS_OK && display[0]))
            return (plat_result){PLAT_UNSUPPORTED, PLAT_WAYLAND, 0};
        return (plat_result){.code = PLAT_NO_DISPLAY};
    }
    case PLAT_WAYLAND:
        return (plat_result){PLAT_UNSUPPORTED, PLAT_WAYLAND, 0};
    }
    return (plat_result){.code = PLAT_INVALID};
}
