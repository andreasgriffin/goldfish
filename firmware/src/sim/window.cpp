// The simulator's window, turned with the app's screen. In its own file: Xlib's
// macros (None, Status, ...) stay out of the rest.
#include <lvgl.h>
#include <X11/Xlib.h>

// LVGL's X11 driver follows a window that changes size but can't change it
// itself, and keeps its window to itself: this is the start of its
// x11_disp_data_t (lv_x11_display.c, LVGL 9.2.2).
struct X11Start {
    _x11_user_hdr_t hdr;
    Window window;
};

void sim_window_resize(lv_display_t *d) {
    X11Start *xd = (X11Start *)lv_display_get_driver_data(d);
    XResizeWindow(xd->hdr.display, xd->window, lv_display_get_horizontal_resolution(d),
                  lv_display_get_vertical_resolution(d));
}
