// The side panels beside the PC's picture (landscape x < OUT_X and x >= OUT_X + OUT_W: 160 pixels each, which the
// picture, always 4:3, never covers), as on a PC's case: buttons on the left, lights on the right. The settings
// panel turns them off (g_side_on: the margins black, touches there the touchpad's).
//   power     held SIDE_HOLD_MS: the PC off, as by its switch (g_pc_off: held, its picture gone, no sound); a tap
//             turns it on again (a cold start). It goes off too when the OS powers it off (APM: tiny386's shutdown
//             port, pc->shutdown_state 8). Stopped from the web page (g_pc_stopped), a tap restarts the Tab5.
//             (Without the side panels a tap anywhere turns an off PC on.)
//   reset     held SIDE_HOLD_MS: a cold start (as the settings panel's Reset PC); a ring fills around the icon
//   pause     a tap: paused (the picture dimmed and still, no sound), a tap again: on
//   setup     a tap: the settings panel
//   lights    power (green on, amber paused, dim green off), disk (amber: the PC's disk used lately; dim when not),
//             cpu (a bar of 10: the share of core 1's time the PC kept it busy, not halted, over the last quarter of a
//             second: g_busy_cyc), the battery (grey; red at 15% or less)
//   CD tray   on the right, below the lights: the CD-ROM drive (cd_drive.h), its disc's name; a tap opens the dialog
//             choosing another (an .iso at the card's root) or none (settings_ui.h's MODAL_CD)
//   camera    on the right, below the CD tray: a retro camera in a window; a tap saves the PC's picture in
//             /sdcard/screenshots (screenshot.h): the camera's flash lights, then its light shows green (saved) or red
//             (failed) for a while
// The right panel's four windows line up with the left's keys: lights, CD tray, camera, battery.
// From Nov 15 to Jan 6 (the local date; only once the clock was set: clock_valid) the panels are dressed for the
// holidays: snow on the keys and windows, a garland along the top, presents and a snowman at the bottom, the lights
// as baubles, a Santa hat on the camera, the hold ring in candy-cane stripes. Pictures made by tools/holiday
// (holiday_art.h), on top of everything, drawn once like the rest. The keys a little smaller (104 px, rows 164 px
// apart, from y 118) and the windows lower (132 px) for room at the top and bottom. Serial "holiday 1|0|auto".
// Each panel is an LVGL display of its own (SIDE_W x SCR_H, anti-aliased), drawn where something changed and put on
// the panel by the PPA (settings_ui.h's ppa_blit), only while the settings panel is closed. Drawn at once when
// something changed (lv_refr_now), not by LVGL's timers: nothing here moves by itself, and LVGL run every 10 ms
// while the settings panel was closed made a game's timed run 10% slower in one build. The touches are taken
// here (touch.h), not through LVGL: a button's look follows them.
#pragma once

#include "holiday_art.h"
static constexpr int SIDE_W = OUT_X, SIDE_HOLD_MS = 1000;
static constexpr int64_t SIDE_DISK_MS = 120;   // the disk light stays on this long after the disk was used
enum { SB_POWER, SB_RESET, SB_PAUSE, SB_SETUP, SB_N, SB_TRAY = SB_N + 1, SB_SHOT };   // (SB_N: anywhere, panels off)
static bool g_side_holi = false;   // dressed for the holidays (the layout below a little different)
static int g_side_holi_force = -1;   // serial "holiday": 1 on, 0 off, -1 by the date
static int sb_size() { return g_side_holi ? 104 : 112; }
static int sb_y(int i) { return g_side_holi ? 118 + i * 164 : 104 + i * 170; }   // a button's centre (both panels' rows)
// The right panel's windows (lights, CD tray, camera, battery): one size, each on a row of the left panel's keys;
// what is in them placed for a 140 px window, well_dy() lower
static constexpr int WELL_X = 16, WELL_W = SIDE_W - 32;
static int well_h() { return g_side_holi ? 132 : 140; }
static int well_dy() { return (well_h() - 140) / 2; }
static int well_y(int i) { return sb_y(i) - well_h() / 2; }
static constexpr int TRAY_X = WELL_X, TRAY_W = WELL_W;   // the CD tray: the second window (well_y(1)), the camera the third
// the lights' window: POWER and DISK (their tops), the CPU bar's row; its 10 segments (x, width, gap)
static constexpr int LIGHT_POWER_Y = 27, LIGHT_DISK_Y = 63, LIGHT_CPU_Y = 99, CPU_SEGS = 10, CPU_SEG_X = 56,
                     CPU_SEG_W = 4, CPU_SEG_GAP = 2;
static constexpr int64_t SIDE_CPU_MS = 250;   // the CPU bar: measured over this long

// the case: dark grey, a dark seam toward the picture (a light one there met the picture's text); keys raised on it (a light top edge, a shadow), lights in
// recessed windows. Flat colours that RGB565 holds exactly (green steps twice as fine as red and blue: in between,
// a gradient's greys came out banded, tinted green and red; LVGL 9 doesn't dither).
static constexpr uint32_t K_CASE = 0x202428, K_EDGE = 0x080C10, K_KEY = 0x383C40, K_KEY_RIM = 0x181C20,
                          K_KEY_LIGHT = 0x404448, K_KEY_DOWN = 0x282C30, K_INK = 0xDDE2E8, K_LABEL = 0x9AA2AC,
                          K_INK_OFF = 0x575D66, K_WELL = 0x101418, K_WELL_RIM = 0x303438, K_GREEN = 0x3DDC84,
                          K_AMBER = 0xFFB300, K_RED = 0xF0524F, K_SEG_OFF = 0x262B30;

struct SideState {   // what is shown
  bool pressed[SB_N], enabled[SB_N], paused, off;
  int ring[SB_N];    // a hold's progress, percent
  int power;         // the power light: 0 off, 1 on, 2 paused
  bool disk;
  int cpu;           // the CPU bar's segments lit, 0 .. CPU_SEGS
  int batt_state, batt_level;   // BatteryPresence state, the level
  bool batt_charging;
  uint32_t cd_seq;   // the disc (g_cd_seq)
  bool cd_pressed, cd_enabled;
  bool shot_pressed, shot_enabled;
  int shot;          // SHOT_IDLE .. SHOT_FAILED (screenshot.h)
};
static SideState g_side_shown;
static bool g_side_made = false, g_side_fresh = true;   // fresh: every part set again (just made)
static lv_display_t* g_side_disp[2];
static lv_obj_t *g_sb_key[SB_N], *g_sb_icon[SB_N], *g_sb_text[SB_N], *g_sb_ring[SB_N];
static lv_obj_t *g_sl_power, *g_sl_disk, *g_sl_batt_icon, *g_sl_batt_text, *g_sl_cpu[CPU_SEGS];
static lv_obj_t *g_cd_drawer, *g_cd_label, *g_cd_name;
static lv_obj_t *g_cam, *g_cam_flash, *g_cam_light;   // the camera (all of it), its flash's window, its light
static int g_side_pressed = -1;    // the button under the finger (SB_N: anywhere, with the side panels off)
static int64_t g_side_press_at = 0;
static bool g_side_fired = false;  // the held button's action is done (until the finger lifts)
static uint32_t g_side_disk_seen = 0;
static int64_t g_side_disk_until = 0;
static int g_side_redraw = 0;      // the side panels to draw again in full (bit 0 left, 1 right)
static uint8_t g_side_bri = 0, g_side_bri_seen = 0;
static int g_stap_x, g_stap_y;     // serial "stap x y ms": a press on the side panels held ms (released then)
static int64_t g_stap_until = 0;
static void side_touch(int x, int y, int kind, int64_t now);

// ---- the LVGL displays

static void side_flush(lv_display_t* d, const lv_area_t* a, uint8_t* px) {
  if (g_side_on && !g_panel_open)
    ppa_blit(px, (d == g_side_disp[0] ? 0 : SCR_W - SIDE_W) + a->x1, a->y1, lv_area_get_width(a), lv_area_get_height(a));
  lv_display_flush_ready(d);
}

static void side_invalidate() {   // (the margins were cleared: back from the settings panel, or a status screen)
  if (g_side_made)
    for (lv_display_t* d : g_side_disp) lv_obj_invalidate(lv_display_get_screen_active(d));
  g_side_redraw = 3;
}

static lv_obj_t* side_box(lv_obj_t* parent, int x, int y, int w, int h) {   // a plain object, no theme's styles
  lv_obj_t* o = lv_obj_create(parent);
  lv_obj_remove_style_all(o);
  lv_obj_set_pos(o, x, y);
  lv_obj_set_size(o, w, h);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
  return o;
}

static lv_obj_t* side_text(lv_obj_t* parent, const lv_font_t* font, uint32_t color, int spacing) {
  lv_obj_t* l = lv_label_create(parent);
  lv_obj_remove_style_all(l);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  lv_obj_set_style_text_letter_space(l, spacing, 0);
  return l;
}

static lv_obj_t* side_well(lv_obj_t* parent, int x, int y, int w, int h) {   // a recessed window for lights
  lv_obj_t* o = side_box(parent, x, y, w, h);
  lv_obj_set_style_radius(o, 18, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(K_WELL), 0);
  lv_obj_set_style_border_width(o, 1, 0);
  lv_obj_set_style_border_color(o, lv_color_hex(K_WELL_RIM), 0);
  return o;
}

static lv_obj_t* side_led(lv_obj_t* parent, int x, int y, const char* name) {
  lv_obj_t* led = lv_led_create(parent);
  lv_obj_remove_style_all(led);
  lv_obj_set_pos(led, x, y);
  lv_obj_set_size(led, 18, 18);
  lv_obj_set_style_radius(led, LV_RADIUS_CIRCLE, 0);
  lv_obj_set_style_bg_opa(led, LV_OPA_COVER, 0);
  lv_obj_set_style_border_width(led, 1, 0);
  lv_obj_set_style_border_opa(led, LV_OPA_40, 0);
  lv_obj_set_style_shadow_width(led, 16, 0);   // the glow (lv_led scales it by the brightness)
  lv_obj_set_style_shadow_spread(led, 2, 0);
  lv_obj_set_style_shadow_opa(led, LV_OPA_COVER, 0);
  lv_obj_t* l = side_text(parent, &lv_font_montserrat_14, K_LABEL, 1);
  lv_label_set_text(l, name);
  lv_obj_set_pos(l, x + 30, y + 1);
  return led;
}

static void side_key_style(lv_obj_t* b) {   // raised, pressed in while touched
  static lv_style_t key, down;
  static bool styled = false;
  if (!styled) {
    styled = true;
    lv_style_init(&key);
    lv_style_set_radius(&key, 22);
    lv_style_set_bg_opa(&key, LV_OPA_COVER);
    lv_style_set_bg_color(&key, lv_color_hex(K_KEY));
    lv_style_set_border_width(&key, 1);   // light from above: its top edge, a shade lighter
    lv_style_set_border_side(&key, LV_BORDER_SIDE_TOP);
    lv_style_set_border_color(&key, lv_color_hex(K_KEY_LIGHT));
    lv_style_set_outline_width(&key, 1);
    lv_style_set_outline_color(&key, lv_color_hex(K_KEY_RIM));
    lv_style_set_shadow_width(&key, 18);
    lv_style_set_shadow_offset_y(&key, 6);
    lv_style_set_shadow_color(&key, lv_color_black());
    lv_style_set_shadow_opa(&key, LV_OPA_60);
    lv_style_init(&down);   // pressed in: darker, lower, its shadow and top light nearly gone
    lv_style_set_bg_color(&down, lv_color_hex(K_KEY_DOWN));
    lv_style_set_border_color(&down, lv_color_hex(K_KEY));
    lv_style_set_shadow_width(&down, 6);
    lv_style_set_shadow_offset_y(&down, 1);
    lv_style_set_translate_y(&down, 3);
  }
  lv_obj_add_style(b, &key, 0);
  lv_obj_add_style(b, &down, LV_STATE_PRESSED);
}

static void side_key(lv_obj_t* scr, int i) {
  static const char* const icons[SB_N] = {LV_SYMBOL_POWER, LV_SYMBOL_REFRESH, LV_SYMBOL_PAUSE, LV_SYMBOL_SETTINGS};
  static const char* const names[SB_N] = {"POWER", "RESET", "PAUSE", "SETUP"};
  const int size = sb_size();
  lv_obj_t* b = g_sb_key[i] = side_box(scr, (SIDE_W - size) / 2, sb_y(i) - size / 2, size, size);
  side_key_style(b);
  if (i == SB_POWER || i == SB_RESET) {   // the hold's ring, around the icon
    lv_obj_t* r = g_sb_ring[i] = lv_arc_create(b);
    lv_obj_remove_style_all(r);
    lv_obj_set_size(r, 78, 78);
    lv_obj_align(r, LV_ALIGN_CENTER, 0, -12);
    lv_obj_remove_flag(r, LV_OBJ_FLAG_CLICKABLE);
    lv_arc_set_bg_angles(r, 0, 360);
    lv_arc_set_rotation(r, 270);
    lv_arc_set_range(r, 0, 100);
    lv_arc_set_value(r, 0);
    lv_obj_set_style_arc_width(r, 5, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(r, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(r, lv_color_hex(i == SB_POWER ? K_RED : K_AMBER), LV_PART_INDICATOR);
    if (g_side_holi) lv_obj_set_style_arc_image_src(r, &holi_cane, LV_PART_INDICATOR);   // (centred on the arc's centre)
    lv_obj_add_flag(r, LV_OBJ_FLAG_HIDDEN);
  }
  lv_obj_t* ic = g_sb_icon[i] = side_text(b, &lv_font_montserrat_36, K_INK, 0);
  lv_label_set_text(ic, icons[i]);
  lv_obj_align(ic, LV_ALIGN_CENTER, 0, -12);
  lv_obj_t* t = g_sb_text[i] = side_text(b, &lv_font_montserrat_14, K_LABEL, 2);
  lv_label_set_text(t, names[i]);
  lv_obj_align(t, LV_ALIGN_BOTTOM_MID, 0, -12);
}

// The CD tray: a drive's front in a recessed bay, its drawer (a groove across it; pressed in while touched) and the
// disc's name. The whole bay is the button.
static void side_tray(lv_obj_t* scr) {
  const int dy = well_dy();
  lv_obj_t* w = side_well(scr, TRAY_X, well_y(1), TRAY_W, well_h());
  lv_obj_t* t = g_cd_label = side_text(w, &lv_font_montserrat_14, K_LABEL, 1);
  lv_label_set_text(t, "CD-ROM");
  lv_obj_align(t, LV_ALIGN_TOP_MID, 0, 16 + dy);
  lv_obj_t* drawer = g_cd_drawer = side_box(w, 9, 42 + dy, TRAY_W - 20, 30);
  lv_obj_set_style_radius(drawer, 6, 0);
  lv_obj_set_style_bg_opa(drawer, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(drawer, lv_color_hex(K_KEY), 0);
  lv_obj_set_style_border_width(drawer, 1, 0);
  lv_obj_set_style_border_side(drawer, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_color(drawer, lv_color_hex(K_KEY_LIGHT), 0);
  lv_obj_set_style_outline_width(drawer, 1, 0);
  lv_obj_set_style_outline_color(drawer, lv_color_hex(K_KEY_RIM), 0);
  lv_obj_set_style_bg_color(drawer, lv_color_hex(K_KEY_DOWN), LV_STATE_PRESSED);
  lv_obj_set_style_border_color(drawer, lv_color_hex(K_KEY), LV_STATE_PRESSED);
  lv_obj_set_style_translate_y(drawer, 2, LV_STATE_PRESSED);
  lv_obj_t* groove = side_box(drawer, 10, 13, TRAY_W - 40, 4);
  lv_obj_set_style_radius(groove, 2, 0);
  lv_obj_set_style_bg_opa(groove, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(groove, lv_color_hex(K_EDGE), 0);
  g_cd_name = side_text(w, &lv_font_montserrat_14, K_INK, 0);
  lv_obj_set_pos(g_cd_name, 6, 84 + dy);
  lv_obj_set_size(g_cd_name, TRAY_W - 14, 36);
  lv_label_set_long_mode(g_cd_name, LV_LABEL_LONG_DOT);   // (two lines, then ...)
  lv_obj_set_style_text_align(g_cd_name, LV_TEXT_ALIGN_CENTER, 0);
}

static lv_obj_t* side_shape(lv_obj_t* parent, int x, int y, int w, int h, uint32_t color, int radius) {
  lv_obj_t* o = side_box(parent, x, y, w, h);
  lv_obj_set_style_radius(o, radius, 0);
  lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
  lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
  return o;
}

// The camera: a rangefinder of the 1960s drawn in a window, no words. A chrome top plate (its shutter button, its
// viewfinder) over a black body, a big lens (chrome ring, dark glass, a glint), a flash on top; a small light on the
// body says how the last picture went. The whole window is the button; the camera sinks a little while touched.
static constexpr uint32_t K_CHROME = 0xA8B0B8, K_CHROME_DARK = 0x6A7078, K_BODY = 0x2C3136, K_BODY_RIM = 0x464C53,
                          K_GLASS = 0x1A2836, K_FROST = 0x8A939C;
static void side_camera(lv_obj_t* scr) {
  lv_obj_t* w = side_well(scr, WELL_X, well_y(2), WELL_W, well_h());
  lv_obj_t* c = g_cam = side_box(w, 0, 0, WELL_W, well_h());
  lv_obj_set_style_translate_y(c, 2, LV_STATE_PRESSED);
  const int x0 = 14, y0 = 33 + well_dy();   // the body's top left (100 x 76 with the flash above it)
  // the flash: a dark housing on the top plate, its window lit while a picture is taken
  side_shape(c, x0 + 60, y0 - 4, 34, 22, K_CHROME_DARK, 4);
  g_cam_flash = side_shape(c, x0 + 64, y0, 26, 12, K_FROST, 2);
  // the top plate (chrome), its shutter button and viewfinder
  side_shape(c, x0 + 10, y0 + 6, 16, 8, K_CHROME, 3);
  lv_obj_t* plate = side_shape(c, x0, y0 + 12, 100, 20, K_CHROME, 6);
  lv_obj_set_style_border_width(plate, 1, 0);
  lv_obj_set_style_border_side(plate, LV_BORDER_SIDE_TOP, 0);
  lv_obj_set_style_border_color(plate, lv_color_hex(0xD8DEE4), 0);
  side_shape(c, x0 + 8, y0 + 17, 16, 10, K_GLASS, 2);
  // the body (black, a chrome line where it meets the plate) and its light
  lv_obj_t* body = side_shape(c, x0, y0 + 28, 100, 48, K_BODY, 8);
  lv_obj_set_style_border_width(body, 1, 0);
  lv_obj_set_style_border_color(body, lv_color_hex(K_BODY_RIM), 0);
  side_shape(c, x0 + 2, y0 + 31, 96, 2, K_CHROME_DARK, 1);
  g_cam_light = side_shape(c, x0 + 88, y0 + 38, 6, 6, K_INK_OFF, LV_RADIUS_CIRCLE);
  // the lens, standing out of the body: a chrome ring, a darker ring, the glass and a glint
  side_shape(c, x0 + 26, y0 + 18, 48, 48, K_CHROME, LV_RADIUS_CIRCLE);
  side_shape(c, x0 + 30, y0 + 22, 40, 40, K_CHROME_DARK, LV_RADIUS_CIRCLE);
  side_shape(c, x0 + 34, y0 + 26, 32, 32, K_BODY, LV_RADIUS_CIRCLE);
  side_shape(c, x0 + 39, y0 + 31, 22, 22, K_GLASS, LV_RADIUS_CIRCLE);
  side_shape(c, x0 + 43, y0 + 34, 6, 6, 0x8FA6BC, LV_RADIUS_CIRCLE);
}

static bool side_holiday_now() {   // Nov 15 .. Jan 6, local date (serial "holiday" overrides)
  if (g_side_holi_force >= 0) return g_side_holi_force;
  if (!clock_valid()) return false;
  const time_t t = time(nullptr);
  struct tm l;
  localtime_r(&t, &l);
  const int md = (l.tm_mon + 1) * 100 + l.tm_mday;
  return md >= 1115 || md <= 106;
}

// The panels' objects made (again: at the start, and when the holidays begin or end), for g_side_holi
static void side_build() {
  g_sb_ring[SB_POWER] = g_sb_ring[SB_RESET] = nullptr;
  for (int k = 0; k < 2; ++k) {
    lv_obj_t* scr = lv_display_get_screen_active(g_side_disp[k]);
    lv_obj_clean(scr);
    lv_obj_remove_style_all(scr);
    lv_obj_remove_flag(scr, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(scr, lv_color_hex(K_CASE), 0);
    lv_obj_t* edge = side_box(scr, k ? 0 : SIDE_W - 6, 0, 6, SCR_H);   // toward the picture: room for its text
    lv_obj_set_style_bg_opa(edge, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(edge, lv_color_hex(K_EDGE), 0);
    if (k == 0) {
      for (int i = 0; i < SB_N; ++i) side_key(scr, i);
    } else {
      lv_obj_t* w = side_well(scr, WELL_X, well_y(0), WELL_W, well_h());
      g_sl_power = side_led(w, 18, LIGHT_POWER_Y + well_dy(), "POWER");
      g_sl_disk = side_led(w, 18, LIGHT_DISK_Y + well_dy(), "DISK");
      lv_obj_t* cl = side_text(w, &lv_font_montserrat_14, K_LABEL, 1);
      lv_label_set_text(cl, "CPU");
      lv_obj_set_pos(cl, 18, LIGHT_CPU_Y + 1 + well_dy());
      for (int i = 0; i < CPU_SEGS; ++i) {
        lv_obj_t* g = g_sl_cpu[i] = side_box(w, CPU_SEG_X + i * (CPU_SEG_W + CPU_SEG_GAP), LIGHT_CPU_Y + 2 + well_dy(),
                                             CPU_SEG_W, 14);
        lv_obj_set_style_radius(g, 1, 0);
        lv_obj_set_style_bg_opa(g, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(g, lv_color_hex(K_SEG_OFF), 0);
      }
      side_tray(scr);
      side_camera(scr);
      lv_obj_t* bw = side_well(scr, WELL_X, well_y(3), WELL_W, well_h());
      g_sl_batt_icon = side_text(bw, &lv_font_montserrat_36, K_LABEL, 0);
      lv_obj_align(g_sl_batt_icon, LV_ALIGN_CENTER, 0, -18);
      g_sl_batt_text = side_text(bw, &lv_font_montserrat_20, K_LABEL, 1);
      lv_obj_align(g_sl_batt_text, LV_ALIGN_CENTER, 0, 30);
    }
    if (g_side_holi)   // the decorations, over everything
      for (const HoliPiece& h : holi_pieces) {
        if (h.panel != k) continue;
        lv_obj_t* im = lv_image_create(scr);
        lv_obj_remove_style_all(im);
        lv_image_set_src(im, h.img);
        int y = h.y;   // (the baubles' caps over POWER and DISK: 15 px above them, wherever they are)
        if (h.img == &holi_img9 || h.img == &holi_img10)
          y = well_y(0) + well_dy() + (h.img == &holi_img9 ? LIGHT_POWER_Y : LIGHT_DISK_Y) - 15;
        lv_obj_set_pos(im, h.x, y);
        lv_obj_remove_flag(im, LV_OBJ_FLAG_CLICKABLE);
      }
  }
  g_side_fresh = true;   // (side_show sets every part again)
  g_side_redraw = 3;
}

static void side_setup() {   // after ui_setup (lv_init, the settings panel's display: the default one again after)
  for (int k = 0; k < 2; ++k) {
    lv_display_t* d = g_side_disp[k] = lv_display_create(SIDE_W, SCR_H);
    lv_display_set_color_format(d, LV_COLOR_FORMAT_RGB565);
    lv_display_set_flush_cb(d, side_flush);
    const size_t buf = SIDE_W * 120 * 2;
    lv_display_set_buffers(d, ui_alloc(buf), nullptr, buf, LV_DISPLAY_RENDER_MODE_PARTIAL);
  }
  g_side_holi = side_holiday_now();
  side_build();
  lv_display_set_default(g_disp);
  g_side_made = true;
}

// ---- state and actions

static void pc_power_on() {   // a cold start (loop() does it before its next step)
  if (!g_pc_off) return;
  g_cold_reset = true;
  g_pc->shutdown_state = 0;
  g_pc_off = false;
  g_redraw_pc = true;   // (the PC's picture, and the margins)
  Serial.println("the PC powered on");
}

static void pc_power_off() {
  if (g_pc_off) return;
  if (g_user_pause) pc_set_paused(false);
  g_pc_off = true;
  Serial.println("the PC powered off (power button)");
}

static SideState side_wanted(int64_t now) {
  SideState s = {};
  const bool on = !g_pc_off && !g_pc_stopped;
  s.paused = g_user_pause;
  s.off = !on;
  for (int i = 0; i < SB_N; ++i) {
    s.pressed[i] = g_side_pressed == i;
    s.enabled[i] = i == SB_POWER || i == SB_SETUP || on;
  }
  if (g_side_pressed >= 0 && g_side_pressed < SB_N && !g_side_fired && on &&
      (g_side_pressed == SB_POWER || g_side_pressed == SB_RESET))
    s.ring[g_side_pressed] = (int)min<int64_t>(100, (now - g_side_press_at) * 100 / SIDE_HOLD_MS);
  s.power = !on ? 0 : g_user_pause || g_disk.drive >= 0 ? 2 : 1;
  const uint32_t used = t386_disk_cmds + t386_disk_hits;
  if (used != g_side_disk_seen) {
    g_side_disk_seen = used;
    g_side_disk_until = now + SIDE_DISK_MS;
  }
  s.disk = on && now < g_side_disk_until;
  static int64_t cpu_at = 0;   // the CPU bar: core 1's busy cycles (360 a microsecond) against the time gone by
  static uint32_t cpu_cyc = 0;
  static int cpu_segs = 0;
  if (now - cpu_at >= SIDE_CPU_MS) {
    const uint32_t c = g_busy_cyc;
    if (now - cpu_at < 5000) {   // (else not measured for long, the settings panel open: the counter may have wrapped)
      const double busy = (c - cpu_cyc) / ((now - cpu_at) * 360e3);
      cpu_segs = min(CPU_SEGS, (int)(busy * CPU_SEGS + 0.5));
    }
    cpu_at = now, cpu_cyc = c;
  }
  s.cpu = on && !g_user_pause ? cpu_segs : 0;
  s.batt_state = g_batt.presence.state;
  s.batt_level = g_batt.level;
  s.batt_charging = g_batt.charging;
  s.cd_seq = g_cd_seq;
  s.cd_pressed = g_side_pressed == SB_TRAY;
  s.cd_enabled = g_cd_drive >= 0 && !g_pc_stopped;
  s.shot_pressed = g_side_pressed == SB_SHOT;
  s.shot = shot_status(now);
  s.shot_enabled = on;
  return s;
}

static void side_light(lv_obj_t* led, uint32_t color, bool lit) {   // off: its colour dim, as a real LED's lens
  lv_led_set_color(led, lv_color_hex(color));
  if (lit) lv_led_on(led); else lv_led_off(led);
}

// The LVGL objects brought up to date (only what changed); which panels changed (bit 0 left, 1 right)
static int side_show(const SideState& s) {
  SideState& was = g_side_shown;
  const bool all = g_side_fresh;
  g_side_fresh = false;
  int changed = 0;
  for (int i = 0; i < SB_N; ++i) {
    if (all || s.pressed[i] != was.pressed[i]) {
      changed |= 1;
      if (s.pressed[i]) lv_obj_add_state(g_sb_key[i], LV_STATE_PRESSED);
      else lv_obj_remove_state(g_sb_key[i], LV_STATE_PRESSED);
    }
    if (all || s.enabled[i] != was.enabled[i] || s.off != was.off) {   // (off: POWER green, to turn it on)
      changed |= 1;
      const uint32_t ink = !s.enabled[i] ? K_INK_OFF : i == SB_POWER && s.off ? K_GREEN : K_INK;
      lv_obj_set_style_text_color(g_sb_icon[i], lv_color_hex(ink), 0);
      lv_obj_set_style_text_color(g_sb_text[i], lv_color_hex(s.enabled[i] ? K_LABEL : K_INK_OFF), 0);
    }
    if (g_sb_ring[i] && (all || s.ring[i] != was.ring[i])) {
      changed |= 1;
      if (s.ring[i] > 0) lv_obj_remove_flag(g_sb_ring[i], LV_OBJ_FLAG_HIDDEN);
      else lv_obj_add_flag(g_sb_ring[i], LV_OBJ_FLAG_HIDDEN);
      lv_arc_set_value(g_sb_ring[i], s.ring[i]);
    }
  }
  if (all || s.paused != was.paused) {
    changed |= 1;
    lv_label_set_text(g_sb_icon[SB_PAUSE], s.paused ? LV_SYMBOL_PLAY : LV_SYMBOL_PAUSE);
    lv_label_set_text(g_sb_text[SB_PAUSE], s.paused ? "RESUME" : "PAUSE");
  }
  if (all || s.power != was.power || s.disk != was.disk) changed |= 2;
  if (all || s.power != was.power) side_light(g_sl_power, s.power == 2 ? K_AMBER : K_GREEN, s.power != 0);
  if (all || s.disk != was.disk) side_light(g_sl_disk, K_AMBER, s.disk);
  if (all || s.cpu != was.cpu) {
    changed |= 2;
    for (int i = 0; i < CPU_SEGS; ++i)   // (green, the top three amber, as a meter's)
      lv_obj_set_style_bg_color(g_sl_cpu[i], lv_color_hex(i >= s.cpu ? K_SEG_OFF : i < 7 ? K_GREEN : K_AMBER), 0);
  }
  if (all || s.batt_state != was.batt_state || s.batt_level != was.batt_level || s.batt_charging != was.batt_charging) {
    changed |= 2;
    char text[16];
    const char* icon = LV_SYMBOL_USB;
    uint32_t color = K_LABEL;
    if (s.batt_state == BatteryPresence::Present) {
      const int l = s.batt_level;
      icon = l > 85 ? LV_SYMBOL_BATTERY_FULL : l > 60 ? LV_SYMBOL_BATTERY_3 : l > 35 ? LV_SYMBOL_BATTERY_2
           : l > 10 ? LV_SYMBOL_BATTERY_1 : LV_SYMBOL_BATTERY_EMPTY;
      if (l <= 15) color = K_RED;   // else grey: only a low battery stands out
      snprintf(text, sizeof(text), "%s%d%%", s.batt_charging ? LV_SYMBOL_CHARGE " " : "", l);
    } else {
      snprintf(text, sizeof(text), s.batt_state == BatteryPresence::Absent ? "USB" : "...");
    }
    lv_label_set_text(g_sl_batt_icon, icon);
    lv_obj_set_style_text_color(g_sl_batt_icon, lv_color_hex(color), 0);
    lv_label_set_text(g_sl_batt_text, text);
    lv_obj_align(g_sl_batt_text, LV_ALIGN_CENTER, 0, 30);
  }
  if (all || s.cd_pressed != was.cd_pressed) {
    changed |= 2;
    if (s.cd_pressed) lv_obj_add_state(g_cd_drawer, LV_STATE_PRESSED);
    else lv_obj_remove_state(g_cd_drawer, LV_STATE_PRESSED);
  }
  if (all || s.cd_seq != was.cd_seq || s.cd_enabled != was.cd_enabled) {
    changed |= 2;
    const String name = cd_disc_name();
    lv_label_set_text(g_cd_name, !s.cd_enabled ? (g_cd_drive < 0 ? "No drive" : "") : name.length() ? name.c_str() : "No disc");
    lv_obj_set_style_text_color(g_cd_name, lv_color_hex(s.cd_enabled && name.length() ? K_INK : K_INK_OFF), 0);
    lv_obj_set_style_text_color(g_cd_label, lv_color_hex(s.cd_enabled ? K_LABEL : K_INK_OFF), 0);
  }
  if (all || s.shot_pressed != was.shot_pressed) {
    changed |= 2;
    if (s.shot_pressed) lv_obj_add_state(g_cam, LV_STATE_PRESSED);
    else lv_obj_remove_state(g_cam, LV_STATE_PRESSED);
  }
  if (all || s.shot != was.shot || s.shot_enabled != was.shot_enabled) {   // the flash fires, the light tells
    changed |= 2;
    const bool firing = s.shot == SHOT_SAVING;
    lv_obj_set_style_bg_color(g_cam_flash, lv_color_hex(firing ? 0xFFFFFF : K_FROST), 0);
    lv_obj_set_style_shadow_width(g_cam_flash, firing ? 28 : 0, 0);
    lv_obj_set_style_shadow_spread(g_cam_flash, firing ? 6 : 0, 0);
    lv_obj_set_style_shadow_color(g_cam_flash, lv_color_hex(0xFFF4D6), 0);
    lv_obj_set_style_shadow_opa(g_cam_flash, LV_OPA_80, 0);
    const uint32_t light = s.shot == SHOT_SAVED ? K_GREEN : s.shot == SHOT_FAILED ? K_RED : K_INK_OFF;
    lv_obj_set_style_bg_color(g_cam_light, lv_color_hex(light), 0);
    lv_obj_set_style_shadow_width(g_cam_light, light == K_INK_OFF ? 0 : 10, 0);
    lv_obj_set_style_shadow_color(g_cam_light, lv_color_hex(light), 0);
    lv_obj_set_style_shadow_opa(g_cam_light, LV_OPA_COVER, 0);
    lv_obj_set_style_opa(g_cam, s.shot_enabled || s.shot ? LV_OPA_COVER : LV_OPA_40, 0);   // (the PC off: dim)
  }
  was = s;
  return changed;
}

// A press on a side button forgotten: the settings panel opened while it was held (by a key), and the finger's
// release goes to the panel. (Kept, its hold fired after the panel closed: the PC off or reset.)
static void side_cancel() {
  g_side_pressed = -1;
  g_side_fired = false;
  g_tp.side = false;
}

// From the display task, every round, the settings panel open or not: the sound (silent while the PC is off or
// paused) and the backlight (the brightness setting; up to 1.4.0 a quarter of it while paused: the picture alone
// is dimmed now, display_task)
static void side_state_poll() {
  const bool on = !g_pc_off && !g_pc_stopped;
  g_audio_quiet = !on || g_user_pause || g_disk.drive >= 0;
  const uint8_t bri = g_brightness;
  if (bri != g_side_bri || g_brightness != g_side_bri_seen) {
    g_side_bri = bri;
    g_side_bri_seen = g_brightness;
    M5.Display.setBrightness(bri);
  }
}

// From the display task, every round while the settings panel is closed: the actions of held buttons,
// side_state_poll, and the side panels brought up to date and drawn where they changed
static void side_poll(int64_t now) {
  if (g_stap_until && now >= g_stap_until) {
    g_stap_until = 0;
    side_touch(g_stap_x, g_stap_y, 0, now);
  }
  const bool on = !g_pc_off && !g_pc_stopped;
  if (g_side_pressed >= 0 && !g_side_fired && on && now - g_side_press_at >= SIDE_HOLD_MS) {
    g_side_fired = true;
    if (g_side_pressed == SB_POWER) {
      pc_power_off();
    } else if (g_side_pressed == SB_RESET) {
      if (g_user_pause) pc_set_paused(false);
      pc_cold_reset();
      Serial.println("the PC reset (reset button)");
    }
  }
  side_state_poll();
  if (!g_side_made || g_panel_open) return;
  static int64_t holi_checked = 0;
  if (now - holi_checked >= 10000 || g_side_holi_force >= 0) {   // (the date, every 10 s)
    holi_checked = now;
    const bool holi = side_holiday_now();
    if (holi != g_side_holi && g_side_pressed < 0) {
      g_side_holi = holi;
      side_build();
      Serial.printf("side panels: %s\n", holi ? "holiday" : "plain");
    }
  }
  const int redraw = side_show(side_wanted(now)) | g_side_redraw;
  g_side_redraw = 0;
  for (int k = 0; k < 2; ++k)
    if (redraw & 1 << k) lv_refr_now(g_side_disp[k]);
}

// ---- touches (touch.h): kind 1 down, 2 moved, 0 up

static bool side_owns(int x, int y) {   // a touch starting there is the side panels' (all of them while the PC is off)
  if (y < EDGE_PX) return false;   // (the top edge: a swipe down opens the settings panel)
  return g_pc_off || g_pc_stopped || (g_side_on && (x < OUT_X || x >= OUT_X + OUT_W));
}

static int side_button_at(int x, int y) {
  if (!g_side_on) return -1;
  if (x >= SCR_W - SIDE_W) {   // the right panel: the CD tray, the camera
    const int tray_y = well_y(1), cam_y = well_y(2), h = well_h();
    if (x >= SCR_W - SIDE_W + TRAY_X - 8 && x < SCR_W - SIDE_W + TRAY_X + TRAY_W + 8 && y >= tray_y - 8 &&
        y < tray_y + h + 8)
      return SB_TRAY;
    return x >= SCR_W - SIDE_W + WELL_X - 8 && x < SCR_W - SIDE_W + WELL_X + WELL_W + 8 && y >= cam_y - 8 &&
                   y < cam_y + h + 8 ? SB_SHOT : -1;
  }
  if (x >= SIDE_W) return -1;
  for (int i = 0; i < SB_N; ++i)
    if (abs(y - sb_y(i)) <= sb_size() / 2 + 8) return i;
  return -1;
}

static void side_touch(int x, int y, int kind, int64_t now) {
  if (kind == 1) {
    g_side_pressed = side_button_at(x, y);
    g_side_press_at = now;
    g_side_fired = false;
    if (g_side_pressed < 0 && !g_side_on) g_side_pressed = SB_N;   // (no side panels: anywhere, to turn it on)
    return;
  }
  if (g_side_pressed < 0) return;
  if (kind == 2) {   // slid off the button: nothing
    if (g_side_pressed != SB_N && side_button_at(x, y) != g_side_pressed) g_side_pressed = -1;
    return;
  }
  const int i = g_side_pressed;
  g_side_pressed = -1;
  if (g_side_fired) return;
  const bool on = !g_pc_off && !g_pc_stopped;
  if ((i == SB_POWER || i == SB_N) && g_pc_stopped) restart_tab5();   // (stopped from the web page: as Start PC)
  else if ((i == SB_POWER || i == SB_N) && g_pc_off) pc_power_on();
  else if (i == SB_PAUSE && on) pc_set_paused(!g_user_pause);
  else if (i == SB_SETUP) panel_open();
  else if (i == SB_TRAY && !g_pc_stopped) cd_dialog_open();
  else if (i == SB_SHOT && on) shot_start(now);
}
