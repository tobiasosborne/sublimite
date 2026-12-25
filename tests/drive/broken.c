/* A window that commits one memory error or one undefined operation at its first key press, or goes
 * LINGER seconds before its process ends. tests/drive/selftest.py uses it to show that a real sanitizer
 * report is caught, and that a slow end is an end. */
#include <limits.h>
#include <stdlib.h>
#include <time.h>
#include <xcb/xcb.h>

int main(int argc, char **argv)
{
    (void)argv;
    xcb_connection_t *x = xcb_connect(NULL, NULL);
    xcb_screen_t *screen = xcb_setup_roots_iterator(xcb_get_setup(x)).data;
    xcb_window_t window = xcb_generate_id(x);
    uint32_t values[] = {screen->white_pixel, XCB_EVENT_MASK_KEY_PRESS};
    xcb_create_window(x, XCB_COPY_FROM_PARENT, window, screen->root, 0, 0, 400, 300, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, values);
    xcb_map_window(x, window);
    xcb_flush(x);
    for (xcb_generic_event_t *e; (e = xcb_wait_for_event(x)); free(e))
        if ((e->response_type & 0x7f) == XCB_KEY_PRESS) break;
#ifdef LINGER
    xcb_disconnect(x);
    _Exit(nanosleep(&(struct timespec){.tv_sec = LINGER}, NULL));     /* without the leak report */
#elif defined(OVERFLOW)
    char *bytes = malloc((size_t)argc);
    return bytes[argc + 1];
#else
    return INT_MAX + argc;
#endif
}
