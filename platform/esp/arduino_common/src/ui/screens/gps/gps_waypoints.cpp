#include "ui/screens/gps/gps_waypoints.h"

#include "platform/ui/device_runtime.h"
#include "platform/ui/gps_runtime.h"
#include "sys/clock.h"
#include "ui/page/page_profile.h"
#include "ui/screens/gps/gps_modal.h"
#include "ui/screens/gps/gps_page_components.h"
#include "ui/screens/gps/gps_page_lifetime.h"
#include "ui/screens/gps/gps_page_map.h"
#include "ui/screens/gps/gps_page_styles.h"
#include "ui/screens/gps/gps_state.h"
#include "ui/ui_common.h"
#include "ui/widgets/ime/ime_widget.h"
#include "ui/widgets/map/map_tiles.h"

#include <SD.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <vector>

namespace
{
using gps::ui::lifetime::is_alive;
using GPSData = platform::ui::gps::GpsState;

constexpr const char* kWaypointDir = "/waypoints";
constexpr const char* kWaypointFile = "/waypoints/waypoints.gpx";
constexpr const char* kWaypointTmpFile = "/waypoints/waypoints.tmp";
constexpr std::size_t kMaxWaypointNameLen = 48;
constexpr uint32_t kBreadcrumbColor = 0x19A974;
constexpr uint32_t kWaypointDotColor = 0xFFF3BF;
constexpr uint32_t kWaypointDotBorder = 0x1F6F4A;

lv_obj_t* s_waypoint_textarea = nullptr;
lv_obj_t* s_waypoint_error_label = nullptr;
std::unique_ptr<::ui::widgets::ImeWidget> s_waypoint_ime;

bool ensure_dir(const char* path)
{
    if (SD.exists(path))
    {
        return true;
    }
    return SD.mkdir(path);
}

std::string trim_copy(const std::string& value)
{
    std::size_t start = 0;
    while (start < value.size() && std::isspace(static_cast<unsigned char>(value[start])) != 0)
    {
        ++start;
    }

    std::size_t end = value.size();
    while (end > start && std::isspace(static_cast<unsigned char>(value[end - 1])) != 0)
    {
        --end;
    }

    return value.substr(start, end - start);
}

bool read_text_file(const char* path, std::string& out)
{
    out.clear();
    if (!path || path[0] == '\0')
    {
        return false;
    }

    File file = SD.open(path, FILE_READ);
    if (!file)
    {
        return false;
    }

    while (file.available())
    {
        out.push_back(static_cast<char>(file.read()));
    }
    file.close();
    return true;
}

std::string xml_escape(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (char ch : value)
    {
        switch (ch)
        {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&apos;";
            break;
        default:
            out.push_back(ch);
            break;
        }
    }
    return out;
}

void replace_all(std::string& value, const char* from, const char* to)
{
    if (!from || !to || from[0] == '\0')
    {
        return;
    }

    const std::size_t from_len = std::strlen(from);
    const std::size_t to_len = std::strlen(to);
    std::size_t pos = 0;
    while ((pos = value.find(from, pos)) != std::string::npos)
    {
        value.replace(pos, from_len, to);
        pos += to_len;
    }
}

std::string xml_unescape(std::string value)
{
    replace_all(value, "&lt;", "<");
    replace_all(value, "&gt;", ">");
    replace_all(value, "&quot;", "\"");
    replace_all(value, "&apos;", "\'");
    replace_all(value, "&amp;", "&");
    return value;
}

bool parse_double_token(const std::string& token, double& out)
{
    char* end = nullptr;
    out = std::strtod(token.c_str(), &end);
    return end != token.c_str();
}

bool parse_attr_double(const std::string& text, const char* key, double& out)
{
    std::string token = std::string(key) + "=\"";
    const std::size_t start = text.find(token);
    if (start == std::string::npos)
    {
        return false;
    }
    const std::size_t value_start = start + token.size();
    const std::size_t value_end = text.find('"', value_start);
    if (value_end == std::string::npos || value_end <= value_start)
    {
        return false;
    }
    return parse_double_token(text.substr(value_start, value_end - value_start), out);
}

bool parse_tag_text(const std::string& block, const char* tag, std::string& out)
{
    out.clear();
    const std::string open = std::string("<") + tag + ">";
    const std::string close = std::string("</") + tag + ">";
    const std::size_t start = block.find(open);
    if (start == std::string::npos)
    {
        return false;
    }
    const std::size_t value_start = start + open.size();
    const std::size_t value_end = block.find(close, value_start);
    if (value_end == std::string::npos || value_end < value_start)
    {
        return false;
    }
    out = xml_unescape(block.substr(value_start, value_end - value_start));
    return true;
}

std::string iso_time_utc(std::time_t t)
{
    if (t <= 0)
    {
        return {};
    }

    struct tm tm_utc
    {
    };
    char buf[32] = {0};
    if (!gmtime_r(&t, &tm_utc))
    {
        return {};
    }
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm_utc);
    return std::string(buf);
}

std::string default_waypoint_name(std::time_t utc_seconds)
{
    if (utc_seconds <= 0)
    {
        utc_seconds = static_cast<std::time_t>(sys::epoch_seconds_now());
    }

    const std::time_t local = ui_apply_timezone_offset(utc_seconds);
    struct tm tm_local
    {
    };
    char buf[32] = {0};
    if (local > 0 && gmtime_r(&local, &tm_local))
    {
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm_local);
        return std::string(buf);
    }
    return std::string("Waypoint");
}

bool parse_waypoints_gpx(const std::string& text, std::vector<GPSPageState::Waypoint>& out_waypoints)
{
    out_waypoints.clear();
    std::size_t pos = 0;
    while ((pos = text.find("<wpt", pos)) != std::string::npos)
    {
        const std::size_t block_start = text.find('>', pos);
        if (block_start == std::string::npos)
        {
            break;
        }
        const std::size_t block_end = text.find("</wpt>", block_start + 1);
        if (block_end == std::string::npos)
        {
            break;
        }

        const std::string head = text.substr(pos, block_start - pos + 1);
        const std::string body = text.substr(block_start + 1, block_end - block_start - 1);

        GPSPageState::Waypoint waypoint{};
        if (!parse_attr_double(head, "lat", waypoint.lat) ||
            !parse_attr_double(head, "lon", waypoint.lng))
        {
            pos = block_end + std::strlen("</wpt>");
            continue;
        }

        std::string parsed_name;
        if (parse_tag_text(body, "name", parsed_name))
        {
            waypoint.name = trim_copy(parsed_name);
        }

        std::string parsed_time;
        if (parse_tag_text(body, "time", parsed_time))
        {
            waypoint.time_iso = trim_copy(parsed_time);
        }

        out_waypoints.push_back(std::move(waypoint));
        pos = block_end + std::strlen("</wpt>");
    }

    return true;
}

bool write_waypoints_gpx(const std::vector<GPSPageState::Waypoint>& waypoints)
{
    if (!platform::ui::device::sd_ready())
    {
        return false;
    }

    if (!ensure_dir(kWaypointDir))
    {
        return false;
    }

    if (SD.exists(kWaypointTmpFile))
    {
        SD.remove(kWaypointTmpFile);
    }

    File file = SD.open(kWaypointTmpFile, FILE_WRITE);
    if (!file)
    {
        return false;
    }

    file.println("<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
    file.println("<gpx version=\"1.1\" creator=\"Trail-Mate\" xmlns=\"http://www.topografix.com/GPX/1/1\">");
    file.println("  <metadata>");
    file.println("    <name>Trail-Mate Waypoints</name>");
    file.println("  </metadata>");

    for (const auto& waypoint : waypoints)
    {
        file.printf("  <wpt lat=\"%.7f\" lon=\"%.7f\">\n", waypoint.lat, waypoint.lng);
        if (!waypoint.name.empty())
        {
            const std::string escaped_name = xml_escape(waypoint.name);
            file.printf("    <name>%s</name>\n", escaped_name.c_str());
        }

        std::string time_iso = waypoint.time_iso;
        if (time_iso.empty() && waypoint.timestamp != 0)
        {
            time_iso = iso_time_utc(static_cast<std::time_t>(waypoint.timestamp));
        }
        if (!time_iso.empty())
        {
            file.printf("    <time>%s</time>\n", time_iso.c_str());
        }
        file.println("    <sym>Waypoint</sym>");
        file.println("  </wpt>");
    }

    file.println("</gpx>");
    file.flush();
    file.close();

    if (SD.exists(kWaypointFile))
    {
        SD.remove(kWaypointFile);
    }
    return SD.rename(kWaypointTmpFile, kWaypointFile);
}

bool selected_waypoint_valid()
{
    return g_gps_state.selected_waypoint_index >= 0 &&
           static_cast<std::size_t>(g_gps_state.selected_waypoint_index) < g_gps_state.waypoints.size();
}

void invalidate_map_if_ready()
{
    if (g_gps_state.map)
    {
        lv_obj_invalidate(g_gps_state.map);
    }
}

void clear_waypoint_overlay_if_invalid()
{
    if (!selected_waypoint_valid())
    {
        g_gps_state.selected_waypoint_index = -1;
        g_gps_state.waypoint_overlay_active = false;
    }
}

void focus_waypoint(std::size_t index)
{
    if (index >= g_gps_state.waypoints.size())
    {
        return;
    }

    const auto& waypoint = g_gps_state.waypoints[index];
    g_gps_state.selected_waypoint_index = static_cast<int>(index);
    g_gps_state.waypoint_overlay_active = true;
    g_gps_state.pan_x = 0;
    g_gps_state.pan_y = 0;
    g_gps_state.follow_position = false;
    g_gps_state.lat = waypoint.lat;
    g_gps_state.lng = waypoint.lng;

    reset_title_status_cache();
    update_title_and_status();
    update_resolution_display();
    update_map_tiles(false);
    invalidate_map_if_ready();
}

void close_waypoint_list_modal()
{
    if (!modal_is_open(g_gps_state.waypoint_list_modal))
    {
        return;
    }
    modal_close(g_gps_state.waypoint_list_modal);
    bind_navigation_inputs_to_group(app_g);
}

void close_waypoint_rename_modal(bool clear_pending)
{
    s_waypoint_ime.reset();
    s_waypoint_textarea = nullptr;
    s_waypoint_error_label = nullptr;
    if (modal_is_open(g_gps_state.waypoint_rename_modal))
    {
        modal_close(g_gps_state.waypoint_rename_modal);
    }
    if (clear_pending)
    {
        g_gps_state.pending_waypoint_name.clear();
        g_gps_state.pending_waypoint_lat = 0.0;
        g_gps_state.pending_waypoint_lng = 0.0;
        g_gps_state.pending_waypoint_timestamp = 0;
    }
}

bool event_is_submit(lv_event_t* e)
{
    const lv_event_code_t code = lv_event_get_code(e);
    if (code == LV_EVENT_CLICKED)
    {
        return true;
    }
    if (code == LV_EVENT_KEY)
    {
        return static_cast<lv_key_t>(lv_event_get_key(e)) == LV_KEY_ENTER;
    }
    return false;
}

void set_rename_error(const char* text)
{
    if (s_waypoint_error_label)
    {
        lv_label_set_text(s_waypoint_error_label, text ? text : "");
    }
}

void on_waypoint_list_bg_clicked(lv_event_t* e)
{
    if (!e || lv_event_get_code(e) != LV_EVENT_CLICKED)
    {
        return;
    }
    if (lv_event_get_target_obj(e) != g_gps_state.waypoint_list_modal.bg)
    {
        return;
    }
    close_waypoint_list_modal();
}

void on_waypoint_rename_bg_clicked(lv_event_t* e)
{
    if (!e || lv_event_get_code(e) != LV_EVENT_CLICKED)
    {
        return;
    }
    if (lv_event_get_target_obj(e) != g_gps_state.waypoint_rename_modal.bg)
    {
        return;
    }
    close_waypoint_rename_modal(true);
}

void on_waypoint_selected(lv_event_t* e)
{
    if (!is_alive())
    {
        return;
    }
    const lv_event_code_t code = lv_event_get_code(e);
    if (code != LV_EVENT_CLICKED && code != LV_EVENT_KEY)
    {
        return;
    }
    if (code == LV_EVENT_KEY &&
        static_cast<lv_key_t>(lv_event_get_key(e)) != LV_KEY_ENTER)
    {
        return;
    }

    const std::uintptr_t index = reinterpret_cast<std::uintptr_t>(lv_event_get_user_data(e));
    if (index >= g_gps_state.waypoints.size())
    {
        return;
    }

    focus_waypoint(static_cast<std::size_t>(index));
    close_waypoint_list_modal();
}

void on_waypoint_list_close(lv_event_t* e)
{
    if (!event_is_submit(e))
    {
        return;
    }
    close_waypoint_list_modal();
}

void save_pending_waypoint()
{
    gps_waypoint_reload_from_sd(false);
    std::vector<GPSPageState::Waypoint> waypoints = g_gps_state.waypoints;

    GPSPageState::Waypoint waypoint{};
    waypoint.name = g_gps_state.pending_waypoint_name;
    waypoint.lat = g_gps_state.pending_waypoint_lat;
    waypoint.lng = g_gps_state.pending_waypoint_lng;
    waypoint.timestamp = g_gps_state.pending_waypoint_timestamp;
    waypoint.time_iso = iso_time_utc(static_cast<std::time_t>(waypoint.timestamp));
    waypoints.push_back(std::move(waypoint));

    if (!write_waypoints_gpx(waypoints))
    {
        set_rename_error("Save failed");
        return;
    }

    g_gps_state.waypoints = std::move(waypoints);
    close_waypoint_rename_modal(true);
    show_toast("Waypoint saved", 1400);
}

void on_waypoint_save(lv_event_t* e)
{
    if (!event_is_submit(e) || !s_waypoint_textarea)
    {
        return;
    }

    std::string name = trim_copy(lv_textarea_get_text(s_waypoint_textarea));
    if (name.empty())
    {
        set_rename_error("Enter a name");
        return;
    }

    if (name.size() >= kMaxWaypointNameLen)
    {
        name.resize(kMaxWaypointNameLen - 1);
    }

    g_gps_state.pending_waypoint_name = std::move(name);
    save_pending_waypoint();
}

void on_waypoint_cancel(lv_event_t* e)
{
    if (!event_is_submit(e))
    {
        return;
    }
    close_waypoint_rename_modal(true);
}

void on_waypoint_textarea_key(lv_event_t* e)
{
    if (!e || lv_event_get_code(e) != LV_EVENT_KEY)
    {
        return;
    }
    if (static_cast<lv_key_t>(lv_event_get_key(e)) == LV_KEY_ENTER)
    {
        on_waypoint_save(e);
    }
}

void build_waypoint_list_modal()
{
    auto& modal = g_gps_state.waypoint_list_modal;
    const bool touch_layout = modal_uses_touch_layout();
    lv_obj_t* list_parent = modal.win;

    if (touch_layout)
    {
        gps::ui::styles::apply_zoom_popup_win(modal.win);
        lv_obj_t* title_bar = modal_create_touch_title_bar(modal.win, "Waypoints");
        const lv_coord_t title_height = title_bar != nullptr ? lv_obj_get_height(title_bar) : modal_resolve_title_height();
        list_parent = modal_create_touch_content_area(modal.win, title_height);
        if (list_parent == nullptr)
        {
            return;
        }
        lv_obj_set_style_pad_row(list_parent, 10, 0);
    }
    else
    {
        lv_obj_t* title = lv_label_create(modal.win);
        lv_label_set_text(title, "Waypoints");
        gps::ui::styles::apply_control_button_label(title);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 8);
    }

    lv_obj_t* list = lv_list_create(list_parent);
    if (touch_layout)
    {
        lv_obj_set_width(list, LV_PCT(100));
        lv_obj_set_height(list, 0);
        lv_obj_set_flex_grow(list, 1);
        lv_obj_set_style_pad_left(list, 0, LV_PART_MAIN);
        lv_obj_set_style_pad_right(list, 0, LV_PART_MAIN);
    }
    else
    {
        lv_obj_set_size(list, LV_PCT(100), 108);
        lv_obj_align(list, LV_ALIGN_TOP_MID, 0, 28);
    }
    gps::ui::styles::apply_tracker_modal_list(list);

    lv_obj_t* close_btn = nullptr;
    if (touch_layout)
    {
        close_btn = modal_create_touch_action_button(list_parent, "Close", nullptr, nullptr, LV_PCT(100));
    }
    else
    {
        close_btn = lv_btn_create(modal.win);
        lv_obj_set_size(close_btn, 100, 24);
        lv_obj_align(close_btn, LV_ALIGN_BOTTOM_MID, 0, -4);
        gps::ui::styles::apply_control_button(close_btn);
        lv_obj_t* close_label = lv_label_create(close_btn);
        lv_label_set_text(close_label, "Close");
        gps::ui::styles::apply_control_button_label(close_label);
        lv_obj_center(close_label);
    }
    lv_obj_add_event_cb(close_btn, on_waypoint_list_close, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(close_btn, on_waypoint_list_close, LV_EVENT_KEY, nullptr);

    lv_group_remove_all_objs(modal.group);
    lv_obj_t* first_btn = nullptr;

    if (g_gps_state.waypoints.empty())
    {
        lv_obj_t* label = lv_label_create(list);
        lv_label_set_text(label, "No waypoints yet");
        gps::ui::styles::apply_control_button_label(label);
        if (touch_layout)
        {
            lv_obj_set_width(label, LV_PCT(100));
            lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
        }
        lv_group_add_obj(modal.group, close_btn);
        set_default_group(modal.group);
        bind_navigation_inputs_to_group(modal.group);
        lv_group_focus_obj(close_btn);
        return;
    }

    const lv_coord_t row_height = touch_layout ? 60 : 26;
    const lv_coord_t row_pad_ver = touch_layout ? 10 : 2;
    const lv_coord_t row_pad_hor = touch_layout ? 12 : 6;
    for (std::size_t index = 0; index < g_gps_state.waypoints.size(); ++index)
    {
        const auto& waypoint = g_gps_state.waypoints[index];
        const char* label_text = waypoint.name.empty() ? "Waypoint" : waypoint.name.c_str();
        lv_obj_t* btn = lv_list_add_btn(list, LV_SYMBOL_GPS, label_text);
        lv_obj_set_width(btn, LV_PCT(100));
        lv_obj_set_height(btn, row_height);
        lv_obj_set_style_pad_ver(btn, row_pad_ver, LV_PART_MAIN);
        lv_obj_set_style_pad_hor(btn, row_pad_hor, LV_PART_MAIN);
        gps::ui::styles::apply_control_button(btn);
        const uint32_t child_count = lv_obj_get_child_cnt(btn);
        for (uint32_t child_index = 0; child_index < child_count; ++child_index)
        {
            lv_obj_t* child = lv_obj_get_child(btn, child_index);
            if (child && lv_obj_check_type(child, &lv_label_class))
            {
                gps::ui::styles::apply_control_button_label(child);
                if (touch_layout && child_index == child_count - 1)
                {
                    lv_label_set_long_mode(child, LV_LABEL_LONG_SCROLL_CIRCULAR);
                }
            }
        }
        lv_obj_add_event_cb(btn, on_waypoint_selected, LV_EVENT_CLICKED, reinterpret_cast<void*>(index));
        lv_obj_add_event_cb(btn, on_waypoint_selected, LV_EVENT_KEY, reinterpret_cast<void*>(index));
        lv_group_add_obj(modal.group, btn);
        if (first_btn == nullptr)
        {
            first_btn = btn;
        }
    }

    lv_group_add_obj(modal.group, close_btn);
    set_default_group(modal.group);
    bind_navigation_inputs_to_group(modal.group);
    lv_group_focus_obj(first_btn ? first_btn : close_btn);
}

void build_waypoint_rename_modal()
{
    auto& modal = g_gps_state.waypoint_rename_modal;
    const bool touch_layout = modal_uses_touch_layout();
    lv_obj_t* content_parent = modal.win;

    if (touch_layout)
    {
        gps::ui::styles::apply_zoom_popup_win(modal.win);
        lv_obj_t* title_bar = modal_create_touch_title_bar(modal.win, "Save Waypoint");
        const lv_coord_t title_height = title_bar != nullptr ? lv_obj_get_height(title_bar) : modal_resolve_title_height();
        content_parent = modal_create_touch_content_area(modal.win, title_height);
        if (content_parent == nullptr)
        {
            return;
        }
        lv_obj_set_style_pad_row(content_parent, 10, 0);
    }
    else
    {
        lv_obj_t* title = lv_label_create(modal.win);
        lv_label_set_text(title, "Save Waypoint");
        gps::ui::styles::apply_control_button_label(title);
        lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 6);
    }

    lv_obj_t* hint = lv_label_create(content_parent);
    lv_label_set_text(hint, "Rename the saved point");
    gps::ui::styles::apply_control_button_label(hint);
    lv_obj_set_width(hint, LV_PCT(100));
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    if (!touch_layout)
    {
        lv_obj_align(hint, LV_ALIGN_TOP_MID, 0, 28);
    }

    s_waypoint_textarea = lv_textarea_create(content_parent);
    lv_textarea_set_one_line(s_waypoint_textarea, true);
    lv_textarea_set_max_length(s_waypoint_textarea, static_cast<uint16_t>(kMaxWaypointNameLen - 1));
    lv_textarea_set_text(s_waypoint_textarea, g_gps_state.pending_waypoint_name.c_str());
    lv_textarea_set_cursor_pos(s_waypoint_textarea, LV_TEXTAREA_CURSOR_LAST);
    lv_obj_set_width(s_waypoint_textarea, LV_PCT(100));
    if (!touch_layout)
    {
        lv_obj_align(s_waypoint_textarea, LV_ALIGN_TOP_MID, 0, 56);
    }
    lv_obj_add_event_cb(s_waypoint_textarea, on_waypoint_textarea_key, LV_EVENT_KEY, nullptr);

    s_waypoint_error_label = lv_label_create(content_parent);
    lv_label_set_text(s_waypoint_error_label, "");
    lv_obj_set_width(s_waypoint_error_label, LV_PCT(100));
    lv_obj_set_style_text_align(s_waypoint_error_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(s_waypoint_error_label, lv_color_hex(0xB94A2C), 0);
    if (!touch_layout)
    {
        lv_obj_align(s_waypoint_error_label, LV_ALIGN_TOP_MID, 0, 90);
    }

    lv_obj_t* button_row = touch_layout ? content_parent : lv_obj_create(modal.win);
    if (!touch_layout)
    {
        lv_obj_set_size(button_row, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_align(button_row, LV_ALIGN_BOTTOM_MID, 0, -6);
        lv_obj_set_flex_flow(button_row, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(button_row, LV_FLEX_ALIGN_SPACE_EVENLY,
                              LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_all(button_row, 0, LV_PART_MAIN);
        lv_obj_set_style_bg_opa(button_row, LV_OPA_TRANSP, LV_PART_MAIN);
        lv_obj_set_style_border_width(button_row, 0, LV_PART_MAIN);
        lv_obj_clear_flag(button_row, LV_OBJ_FLAG_SCROLLABLE);
    }

    lv_obj_t* save_btn = touch_layout
                             ? modal_create_touch_action_button(button_row, "Save", nullptr, nullptr, LV_PCT(100))
                             : lv_btn_create(button_row);
    if (!touch_layout)
    {
        lv_obj_set_size(save_btn,
                        ::ui::page_profile::resolve_control_button_min_width(),
                        ::ui::page_profile::resolve_control_button_height());
        gps::ui::styles::apply_control_button(save_btn);
        lv_obj_t* save_label = lv_label_create(save_btn);
        lv_label_set_text(save_label, "Save");
        gps::ui::styles::apply_control_button_label(save_label);
        lv_obj_center(save_label);
    }
    lv_obj_add_event_cb(save_btn, on_waypoint_save, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(save_btn, on_waypoint_save, LV_EVENT_KEY, nullptr);

    lv_obj_t* cancel_btn = touch_layout
                               ? modal_create_touch_action_button(button_row, "Cancel", nullptr, nullptr, LV_PCT(100))
                               : lv_btn_create(button_row);
    if (!touch_layout)
    {
        lv_obj_set_size(cancel_btn,
                        ::ui::page_profile::resolve_control_button_min_width(),
                        ::ui::page_profile::resolve_control_button_height());
        gps::ui::styles::apply_control_button(cancel_btn);
        lv_obj_t* cancel_label = lv_label_create(cancel_btn);
        lv_label_set_text(cancel_label, "Cancel");
        gps::ui::styles::apply_control_button_label(cancel_label);
        lv_obj_center(cancel_label);
    }
    lv_obj_add_event_cb(cancel_btn, on_waypoint_cancel, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(cancel_btn, on_waypoint_cancel, LV_EVENT_KEY, nullptr);

    lv_group_remove_all_objs(modal.group);
    lv_group_add_obj(modal.group, s_waypoint_textarea);
    lv_group_add_obj(modal.group, save_btn);
    lv_group_add_obj(modal.group, cancel_btn);
    set_default_group(modal.group);
    bind_navigation_inputs_to_group(modal.group);
    lv_group_focus_obj(s_waypoint_textarea);

    if (touch_layout)
    {
        s_waypoint_ime.reset(new ::ui::widgets::ImeWidget());
        s_waypoint_ime->init(modal.win, s_waypoint_textarea);
        s_waypoint_ime->setMode(::ui::widgets::ImeWidget::Mode::EN);
    }
}

} // namespace

bool gps_waypoint_reload_from_sd(bool show_fail_toast)
{
    if (!platform::ui::device::sd_ready())
    {
        g_gps_state.waypoints.clear();
        clear_waypoint_overlay_if_invalid();
        if (show_fail_toast)
        {
            show_toast("No SD Card", 1200);
        }
        return false;
    }

    if (!SD.exists(kWaypointFile))
    {
        g_gps_state.waypoints.clear();
        clear_waypoint_overlay_if_invalid();
        return true;
    }

    std::string text;
    if (!read_text_file(kWaypointFile, text))
    {
        g_gps_state.waypoints.clear();
        clear_waypoint_overlay_if_invalid();
        if (show_fail_toast)
        {
            show_toast("Waypoint load failed", 1500);
        }
        return false;
    }

    std::vector<GPSPageState::Waypoint> loaded;
    if (!parse_waypoints_gpx(text, loaded))
    {
        if (show_fail_toast)
        {
            show_toast("Waypoint parse failed", 1500);
        }
        return false;
    }

    g_gps_state.waypoints = std::move(loaded);
    clear_waypoint_overlay_if_invalid();
    return true;
}

void gps_waypoint_open_list_modal()
{
    if (!is_alive())
    {
        return;
    }
    if (!platform::ui::device::sd_ready())
    {
        show_toast("No SD Card", 1200);
        return;
    }

    close_waypoint_rename_modal(false);
    gps_waypoint_reload_from_sd(true);

    if (!modal_open(g_gps_state.waypoint_list_modal, lv_screen_active(), app_g))
    {
        return;
    }

    if (g_gps_state.waypoint_list_modal.bg)
    {
        lv_obj_add_event_cb(g_gps_state.waypoint_list_modal.bg, on_waypoint_list_bg_clicked, LV_EVENT_CLICKED, nullptr);
    }

    const bool touch_layout = modal_uses_touch_layout();
    modal_set_requested_size(g_gps_state.waypoint_list_modal, touch_layout ? 520 : 300, touch_layout ? 620 : 220);
    build_waypoint_list_modal();
}

void gps_waypoint_begin_save_current()
{
    if (!is_alive())
    {
        return;
    }
    if (!platform::ui::device::sd_ready())
    {
        show_toast("No SD Card", 1200);
        return;
    }

    const GPSData gps_data = platform::ui::gps::get_data();
    if (!gps_data.valid)
    {
        show_toast("No GPS fix", 1500);
        return;
    }

    close_waypoint_list_modal();

    g_gps_state.pending_waypoint_lat = gps_data.lat;
    g_gps_state.pending_waypoint_lng = gps_data.lng;
    g_gps_state.pending_waypoint_timestamp = sys::epoch_seconds_now();
    g_gps_state.pending_waypoint_name =
        default_waypoint_name(static_cast<std::time_t>(g_gps_state.pending_waypoint_timestamp));

    if (!modal_open(g_gps_state.waypoint_rename_modal, lv_screen_active(), app_g))
    {
        return;
    }

    if (g_gps_state.waypoint_rename_modal.bg)
    {
        lv_obj_add_event_cb(g_gps_state.waypoint_rename_modal.bg, on_waypoint_rename_bg_clicked, LV_EVENT_CLICKED, nullptr);
    }

    const bool touch_layout = modal_uses_touch_layout();
    modal_set_requested_size(g_gps_state.waypoint_rename_modal, touch_layout ? 520 : 320, touch_layout ? 360 : 180);
    build_waypoint_rename_modal();
}

void gps_waypoint_draw_event(lv_event_t* e)
{
    if (!is_alive() || !e || lv_event_get_code(e) != LV_EVENT_DRAW_POST)
    {
        return;
    }
    if (!g_gps_state.waypoint_overlay_active || !selected_waypoint_valid())
    {
        return;
    }

    lv_layer_t* layer = lv_event_get_layer(e);
    if (!layer)
    {
        return;
    }

    const auto& waypoint = g_gps_state.waypoints[static_cast<std::size_t>(g_gps_state.selected_waypoint_index)];

    double waypoint_map_lat = 0.0;
    double waypoint_map_lng = 0.0;
    gps_map_transform(waypoint.lat, waypoint.lng, waypoint_map_lat, waypoint_map_lng);

    int waypoint_x = 0;
    int waypoint_y = 0;
    if (!gps_screen_pos(g_gps_state.tile_ctx, waypoint_map_lat, waypoint_map_lng, waypoint_x, waypoint_y))
    {
        return;
    }

    const GPSData gps_data = platform::ui::gps::get_data();
    if (gps_data.valid)
    {
        double gps_map_lat = 0.0;
        double gps_map_lng = 0.0;
        gps_map_transform(gps_data.lat, gps_data.lng, gps_map_lat, gps_map_lng);

        int gps_x = 0;
        int gps_y = 0;
        if (gps_screen_pos(g_gps_state.tile_ctx, gps_map_lat, gps_map_lng, gps_x, gps_y))
        {
            lv_draw_line_dsc_t line_dsc;
            lv_draw_line_dsc_init(&line_dsc);
            line_dsc.color = lv_color_hex(kBreadcrumbColor);
            line_dsc.opa = LV_OPA_80;
            line_dsc.width = 3;
            line_dsc.round_start = 1;
            line_dsc.round_end = 1;
            line_dsc.p1.x = static_cast<lv_value_precise_t>(gps_x);
            line_dsc.p1.y = static_cast<lv_value_precise_t>(gps_y);
            line_dsc.p2.x = static_cast<lv_value_precise_t>(waypoint_x);
            line_dsc.p2.y = static_cast<lv_value_precise_t>(waypoint_y);
            lv_draw_line(layer, &line_dsc);
        }
    }

    lv_draw_rect_dsc_t dot_dsc;
    lv_draw_rect_dsc_init(&dot_dsc);
    dot_dsc.bg_color = lv_color_hex(kWaypointDotColor);
    dot_dsc.bg_opa = LV_OPA_COVER;
    dot_dsc.border_color = lv_color_hex(kWaypointDotBorder);
    dot_dsc.border_width = 2;
    dot_dsc.radius = LV_RADIUS_CIRCLE;

    lv_area_t area{};
    area.x1 = waypoint_x - 5;
    area.y1 = waypoint_y - 5;
    area.x2 = waypoint_x + 5;
    area.y2 = waypoint_y + 5;
    lv_draw_rect(layer, &dot_dsc, &area);
}

void gps_waypoint_cleanup()
{
    close_waypoint_list_modal();
    close_waypoint_rename_modal(true);
    g_gps_state.waypoint_overlay_active = false;
    g_gps_state.selected_waypoint_index = -1;
    g_gps_state.waypoints.clear();
}
