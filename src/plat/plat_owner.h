#ifndef PLAT_OWNER_H
#define PLAT_OWNER_H

#include "os/os.h"
#include "plat/plat_native.h"
#include "ipc/ipc.h"

enum { PLAT_ORDINARY_CAP = 256 }; /* G: signed credits, matching the donor. */
typedef struct {
    plat_window_cmd cmd;
    /* An activation's two strings, or a title in the first. */
    char token[IPC_ACTIVATION_CAP], startup_id[IPC_ACTIVATION_CAP];
} plat_command;

typedef struct {
    const char *display, *title;
    uint32_t width, height;
} plat_startup;

typedef void (*plat_dispatch)(plat *, const plat_startup *);

plat_result plat_start(plat **out, const plat_startup *cfg, plat_dispatch dispatch);
const os_wake *plat_owner_wake(const plat *p);
void plat_owner_set_socket(plat *p, int fd);
void plat_owner_disconnect(plat *p);
void plat_owner_started(plat *p, plat_result result, const plat_native_target *target);
bool plat_owner_stopping(plat *p);
bool plat_owner_leased(plat *p);
bool plat_owner_space(plat *p);
bool plat_owner_command(plat *p, plat_command *out);
void plat_owner_command_done(plat *p, plat_window_op op);
void plat_owner_event(plat *p, plat_event event);

static inline plat_result plat_x11_result(plat_code code, int native_error)
{
    return (plat_result){code, PLAT_X11, native_error};
}
#endif
