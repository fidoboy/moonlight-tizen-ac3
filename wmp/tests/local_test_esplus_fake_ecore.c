#include <stdint.h>
#include <stddef.h>
#ifdef FAKE_ECORE_CORE
int ecore_init(void) { return 1; }
int ecore_shutdown(void) { return 0; }
void *ecore_main_loop_thread_safe_call_sync(void *(*callback)(void *), void *data)
{
    return callback ? callback(data) : NULL;
}
#endif
#ifdef FAKE_ECORE_WL2
static int display_token;
static int window_token;
int ecore_wl2_init(void) { return 1; }
int ecore_wl2_shutdown(void) { return 0; }
void *ecore_wl2_display_connect(const char *name) { (void)name; return &display_token; }
void ecore_wl2_display_disconnect(void *display) { (void)display; }
void *ecore_wl2_window_new(void *display, void *parent,
                           int x, int y, int width, int height)
{
    (void)parent;
    if (!display || x < 0 || y < 0 || width <= 0 || height <= 0) return NULL;
    return &window_token;
}
void ecore_wl2_window_show(void *window) { (void)window; }
void ecore_wl2_window_lower(void *window) { (void)window; }
void ecore_wl2_window_activate(void *window) { (void)window; }
void ecore_wl2_window_alpha_set(void *window, unsigned char alpha)
{ (void)window; (void)alpha; }
void ecore_wl2_window_free(void *window) { (void)window; }
void ecore_wl2_display_flush(void *display) { (void)display; }
void ecore_wl2_display_screen_size_get(void *display, int *width, int *height)
{
    (void)display;
    if (width) *width = 1920;
    if (height) *height = 1080;
}
void ecore_wl2_display_sync(void *display) { (void)display; }
#endif
