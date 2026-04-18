#pragma once

#include "lvgl.h"

bool gps_waypoint_reload_from_sd(bool show_fail_toast);
void gps_waypoint_open_list_modal();
void gps_waypoint_begin_save_current();
void gps_waypoint_draw_event(lv_event_t* e);
void gps_waypoint_cleanup();
