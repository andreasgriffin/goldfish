#pragma once
#include <lvgl.h>

// Set up the touch controller and register it as an LVGL pointer.
// Returns nullptr on persistent setup failure or if input registration fails.
lv_indev_t *touch_init();
// The picture is turned (platform_landscape): report touches the same way.
void touch_landscape(bool on);
