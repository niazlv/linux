// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * tsc/touch.c
 *
 * Copyright (C) 2016 Sergi Granell
 * Copyright (C) 2017 Paul LaMendola
 * Copyright (C) 2020-2021 Santiago Herrera
 * based on ad7879-spi.c
 */

#define DRIVER_NAME	"3dstsc-touch"
#define pr_fmt(fmt)	DRIVER_NAME ": " fmt

#include <linux/of.h>
#include <linux/delay.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/regmap.h>
#include <linux/jiffies.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>

#include <linux/font.h>
#include <asm/io.h>

/* Put module parameters under /sys/module/ctr_touch/parameters/ (and boot
 * cmdline ctr_touch.foo=...). Override the default KBUILD_MODNAME prefix. */
#undef MODULE_PARAM_PREFIX
#define MODULE_PARAM_PREFIX "ctr_touch."

#define HIGHLIGHT_COLOR 0xFF0000
#define COLOR_BLACK		0x000000
#define COLOR_WHITE		0xFFFFFF
#define COLOR_GREY		0x808080
#define COLOR_GREEN		0x00FF00
#define COLOR_CYAN		0x00FFFF
#define COLOR_YELLOW		0xFFFF00
#define COLOR_RED		0xFF0000

/*
 * gboard-style key caps. Every key is drawn as a filled cap with a 1px grey
 * outline; the outline sits exactly on the touch hit box, so the border also
 * shows where a press is registered. Colours are 0xRRGGBB (the panel is BGR24
 * but bottom_lcd.c maps the channels for us).
 */
#define KEY_FACE		0x3A3B3E	/* normal cap face */
#define KEY_EDGE		0x6E7075	/* normal grey outline */
#define KEY_FACE_SEL		0x1A73E8	/* d-pad/stick cursor: google blue */
#define KEY_EDGE_SEL		0x8AB4F8
#define KEY_FACE_LOCK		0xC5221F	/* held modifier (shift/caps lock) */
#define KEY_EDGE_LOCK		0xF28B82
#define KEY_FACE_PRESS		0xE8EAED	/* key under the finger right now */
#define KEY_EDGE_PRESS		0xFFFFFF
#define KEY_HMARGIN		4		/* cap expansion into the inter-key gap */
#define KEY_HINT		0xA6A9AE	/* gboard-style shift-alternate hint */

/* Vertical layout. 7 rows must fit the 240px screen, so the pitch is 33px
 * (7*33=231) with a top margin that centres the block; earlier the pitch was
 * tied to the font (2*18=36 -> 252px), which clipped the bottom row and glued
 * row 0 to the top edge. */
#define VKB_ROW_STEP		33		/* vertical pitch per row */
#define VKB_TOP_OFF		4		/* top margin (centres 231px in 240px) */
#define KEY_VPAD		1		/* per-row vertical inset (gap between rows) */

/* Mode badge (d-pad/stick routing indicator). It lives in a slot reserved on
 * the right of row 0 so it no longer paints over the End/PU/PD keys. */
#define BADGE_W			34		/* reserved right-hand slot in row 0 */
#define ROW0_GAP		5		/* tighter row-0 key gap to free the slot */
#define MODE_TOP_FACE		0xF9AB00	/* "TOP" badge (buttons -> top screen): amber */
#define MODE_TOP_EDGE		0xFDD663

/* bottom LCD geometry (see mach/platform.h) */
#define LCD_W	320
#define LCD_H	240

void nintendo3ds_bottom_lcd_clear_screen(unsigned int color);
void nintendo3ds_bottom_lcd_draw_pixel(int x, int y, unsigned int color);
void nintendo3ds_bottom_lcd_draw_fillrect(int x, int y, int w, int h, unsigned int color);
int nintendo3ds_bottom_lcd_draw_text(const struct font_desc *font, int x, int y, unsigned int fgcolor, unsigned int bgcolor, const char *text);
void nintendo3ds_bottom_lcd_draw_textf(const struct font_desc *font, int x, int y, unsigned int fgcolor, unsigned int bgcolor, const char *text, ...);

#define POLL_INTERVAL_DEFAULT		33 /* ~30fps */
#define MAX_12BIT			((1 << 12) - 1)
#define CIRCLE_PAD_THRESHOLD		150
#define CIRCLE_PAD_FACTOR		150

#define VKB_ROWS (8)
#define VKB_COLS (14)


#define LEFT_SHIFTED  BIT(0)
#define RIGHT_SHIFTED BIT(1)

#define TOUCH_REG(reg)	((0x67 << 7) | (reg)) /* bank 67h, register xxh */
#define TOUCH_FIFO_REG	((0xFB << 7) | 0x01) /* bank FBh, register 01h */

/*
 * ---------------------------------------------------------------------------
 * Touchscreen calibration
 *
 * The raw touch controller reports 12-bit ADC values whose orientation and
 * range depend on the physical panel: the axes may be swapped and/or mirrored
 * versus the screen and never span the full 0..4095 range. Rather than trust
 * the device tree, the mapping is learned from a short 3-tap procedure (see
 * the calibration state machine below), which yields an independent affine
 * fit per screen axis:
 *
 *   screen_x = (cal_x_mul * raw[cal_x_src] + cal_x_add) >> CAL_SHIFT
 *   screen_y = (cal_y_mul * raw[cal_y_src] + cal_y_add) >> CAL_SHIFT
 *
 * cal_{x,y}_src selects which raw axis (0 = raw x, 1 = raw y) drives that
 * screen axis, so a swapped panel is handled automatically; the sign of the
 * multiplier handles mirroring. All coefficients are writable module params
 * (so a known-good calibration can be restored without recomputing, e.g. from
 * an init script once persistent storage exists):
 *   /sys/module/ctr_touch/parameters/{cal_x_src,cal_x_mul,cal_x_add,
 *                                     cal_y_src,cal_y_mul,cal_y_add,cal_valid}
 * ---------------------------------------------------------------------------
 */
#define CAL_SHIFT	16

/* global affine (auto-detects the axis swap/mirror from the corner taps) */
static int  cal_x_src = 0, cal_x_mul = (1 << CAL_SHIFT), cal_x_add = 0;
static int  cal_y_src = 1, cal_y_mul = (1 << CAL_SHIFT), cal_y_add = 0;
static bool cal_valid;		/* true once a calibration has been computed/loaded */

module_param(cal_x_src, int, 0644);
module_param(cal_x_mul, int, 0644);
module_param(cal_x_add, int, 0644);
module_param(cal_y_src, int, 0644);
module_param(cal_y_mul, int, 0644);
module_param(cal_y_add, int, 0644);
module_param(cal_valid, bool, 0644);

/*
 * Guided calibration. calib defaults to false: the driver probes late-ish but
 * still well before userspace has mounted storage, so if it calibrated on its
 * own a fresh boot would flash the calibration grid *before* the saved
 * calibration file could be read back - pointless and confusing. Instead we
 * boot straight to the keyboard (rough linear fallback until calibrated) and
 * let userspace decide: the S30store init script restores a saved calibration
 * via cal_blob, or, only when there is no saved file, starts guided
 * calibration by writing calib=1. Force it at boot with ctr_touch.calib=1.
 *
 * Procedure: tap a grid of markers. The first three (top-left, top-right,
 * bottom-left) solve the global affine; every further tap records a local
 * residual, and bilinear interpolation over that residual grid corrects smooth
 * panel distortion. Press Start to finish early (after >=3 taps), or B to
 * restart.
 */
static bool calib;

#define GRID_X		5
#define GRID_Y		4
#define GRID_INSET	22
#define CAL_N		(GRID_X * GRID_Y)
#define CAL_MIN_SAMPLES	2	/* frames of contact needed to accept a tap */
#define CAL_MIN_SPAN	80	/* min raw delta between corners for a valid fit */

static int  cal_step;			/* taps captured so far (0..CAL_N) */
static int  cal_acc_x, cal_acc_y, cal_acc_n;	/* per-tap averaging */
static bool cal_tap_active;
static int  grid_rx[GRID_Y][GRID_X], grid_ry[GRID_Y][GRID_X];	/* raw at each node */
static int  res_x[GRID_Y][GRID_X], res_y[GRID_Y][GRID_X];	/* residual (screen px) */
static bool grid_have[GRID_Y][GRID_X];

/*
 * ---------------------------------------------------------------------------
 * Physical buttons: they drive either the top screen (arrow keys to the
 * console, the default) or the bottom screen (the on-screen keyboard cursor);
 * see focus_bottom. The face and d-pad buttons live in the HID GPIO block at
 * 0x10146000 (16 bits, active-low); we map it read-only here rather than
 * going through the separate gpio driver.
 * ---------------------------------------------------------------------------
 */
#define CTR_HID_REG	0x10146000

#define HID_A		BIT(0)
#define HID_B		BIT(1)
#define HID_SELECT	BIT(2)
#define HID_START	BIT(3)
#define HID_RIGHT	BIT(4)
#define HID_LEFT	BIT(5)
#define HID_UP		BIT(6)
#define HID_DOWN	BIT(7)
#define HID_R		BIT(8)
#define HID_L		BIT(9)
#define HID_X		BIT(10)
#define HID_Y		BIT(11)

static void __iomem *hid_reg;
static u16  hid_prev;			/* previous pressed-bit mask (1 = pressed) */
static int  nav_row = 3, nav_col = 1;	/* selected key (starts on 'q') */
static int  nav_pressed_key;		/* key currently held down via A */
static int  touch_press_r = -1;		/* key the finger is currently on (-1 = none) */
static int  touch_press_c = -1;

/* Live touch-point dots (diagnostics). Off by default: drawing them forces a
 * full-screen clear+redraw on every stroke, and touch-panel noise made that
 * fire constantly, so the whole screen visibly repainted row by row. Key
 * presses now flash the pressed cap instead (one cell, no full redraw). */
static bool show_touch;
module_param(show_touch, bool, 0644);
static bool overlay_stroke;		/* a touch stroke is in progress */

/*
 * Where the physical buttons (d-pad, circle pad, A) are routed:
 *
 *   false (default) -> the top screen: the d-pad/stick send arrow keys to the
 *                      console, i.e. whatever runs on the main VT gets them.
 *   true            -> the bottom screen: the buttons drive what is drawn
 *                      down there. Today that is the on-screen keyboard (the
 *                      cursor moves with the d-pad/stick, A presses the
 *                      selected key), but the bottom screen is just "our"
 *                      screen and may host something else entirely - hence
 *                      the switch is named after the screen, not the keyboard.
 *
 * Toggled at runtime with Select, or from userspace via
 * ctr_touch.focus_bottom / /sys/module/ctr_touch/parameters/focus_bottom.
 * The touchscreen is unaffected either way: tapping the on-screen keyboard
 * types no matter where the buttons are routed.
 */
static bool focus_bottom;
static bool cpad_armed = true;		/* circle-pad one-step debounce */
static void focus_draw_badge(void);
static u16 hid_read(void);

struct vkb_ctx_t {
	const struct font_desc *font;
	const struct font_desc *hint_font;	/* small font for shift hints/badge */
	unsigned int key_locked[VKB_ROWS][VKB_COLS / sizeof(int) + 1];
	unsigned int x_offsets[VKB_ROWS][VKB_COLS];
	unsigned char x_sizes[VKB_ROWS][VKB_COLS];
	unsigned char last_key;
	bool locked_key;
	int held_row;
	int held_col;
	char shifted;
};

struct touch_hid {
	struct device *dev;
	struct regmap *map;
	struct input_dev *input_dev;

	struct vkb_ctx_t vkb;
	unsigned long touch_jiffies;
	bool pendown;
};

/* single instance, used so the param callbacks can redraw the screen */
static struct touch_hid *g_touch;

struct touch_fifo_data {
	u16 touch[2][5];
	u16 cpad[2][8];
} __packed;

/* VKB stuff */
static const char *vkb_map_normal[VKB_ROWS][VKB_COLS] = {
	{"Psc", "SLk", "Ps", "Ins", "Del", "Hom", "End", "PU", "PD", NULL, NULL, NULL, NULL, NULL},
	{" Esc ", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", NULL},
	{" ` ", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "BaSp"},
	{"Tab ", "q", "w", "e", "r", "t", "y", "u", "i", "o", "p", "[", "]", " \\ "},
	{"Caps ", "a", "s", "d", "f", "g", "h", "j", "k", "l", ";", "'", "Entr", NULL},
	{"LShif ", "z", "x", "c", "v", "b", "n", "m", ",", ".", "/", "RShif", NULL, NULL},
	{"Ctrl ", "M", "Alt", "Space", "Alt", "M", "Mnu", "Ctrl", NULL, NULL, NULL, NULL, NULL, NULL}
};
static const char *vkb_map_shift[VKB_ROWS][VKB_COLS] = {
	{"Psc", "SLk", "Ps", "Ins", "Del", "Hom", "End", "PU", "PD", NULL, NULL, NULL, NULL, NULL},
	{"Esc  ", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12", NULL},
	{"`  ", "!", "@", "#", "$", "%", "^", "&", "*", "(", ")", "_", "+", "BaSp"},
	{"Tab ", "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "{", "}", "  |"},
	{"Caps ", "A", "S", "D", "F", "G", "H", "J", "K", "L", ":", "\"", "Entr", NULL},
	{"LShif ", "Z", "X", "C", "V", "B", "N", "M", "<", ">", "?", "RShif", NULL, NULL},
	{"Ctrl ", "M", "Alt", "Space", "Alt", "M", "Mnu", "Ctrl", NULL, NULL, NULL, NULL, NULL, NULL}
};
static const char vkb_map_keys[VKB_ROWS][VKB_COLS] = {
	{KEY_SYSRQ, KEY_SCROLLLOCK, KEY_PAUSE, KEY_INSERT, KEY_DELETE, KEY_HOME, KEY_END, KEY_PAGEUP, KEY_PAGEDOWN, 0, 0, 0, 0, 0},
	{KEY_ESC, KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6, KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12, 0},
	{KEY_GRAVE, KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0, KEY_MINUS, KEY_EQUAL, KEY_BACKSPACE},
	{KEY_TAB, KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P, KEY_LEFTBRACE, KEY_RIGHTBRACE, KEY_BACKSLASH},
	{KEY_CAPSLOCK, KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L, KEY_SEMICOLON, KEY_APOSTROPHE, KEY_ENTER, 0},
	{KEY_LEFTSHIFT, KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M, KEY_COMMA, KEY_DOT, KEY_SLASH, KEY_RIGHTSHIFT, 0, 0},
	{KEY_LEFTCTRL, KEY_LEFTMETA, KEY_LEFTALT, KEY_SPACE, KEY_RIGHTALT, KEY_RIGHTMETA, KEY_MENU, KEY_RIGHTCTRL, 0, 0, 0, 0, 0, 0}
};

/*
 * ---------------------------------------------------------------------------
 * Raw -> screen coordinate mapping
 * ---------------------------------------------------------------------------
 */
/* screen position of grid node (i, j) */
static int grid_sx(int i)
{
	return GRID_INSET + i * (LCD_W - 1 - 2 * GRID_INSET) / (GRID_X - 1);
}
static int grid_sy(int j)
{
	return GRID_INSET + j * (LCD_H - 1 - 2 * GRID_INSET) / (GRID_Y - 1);
}

/* tap order: corners first (for the affine), then the remaining nodes */
static void cal_node_at(int k, int *pi, int *pj)
{
	int idx = 3, i, j;

	if (k == 0) { *pi = 0;          *pj = 0;          return; }
	if (k == 1) { *pi = GRID_X - 1; *pj = 0;          return; }
	if (k == 2) { *pi = 0;          *pj = GRID_Y - 1; return; }
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++) {
			if ((i == 0 && j == 0) ||
			    (i == GRID_X - 1 && j == 0) ||
			    (i == 0 && j == GRID_Y - 1))
				continue;
			if (idx == k) { *pi = i; *pj = j; return; }
			idx++;
		}
	*pi = 0;
	*pj = 0;
}

/* apply the global affine only (no residual) */
static void affine_raw(int rx, int ry, int *ax, int *ay)
{
	int raw[2] = { rx, ry };

	*ax = ((s64)cal_x_mul * raw[cal_x_src & 1] + cal_x_add) >> CAL_SHIFT;
	*ay = ((s64)cal_y_mul * raw[cal_y_src & 1] + cal_y_add) >> CAL_SHIFT;
}

static void touch_raw_to_screen(u16 rx, u16 ry, u16 *sx, u16 *sy)
{
	int ax, ay, i, j, x0, x1, y0, y1, u, v, spanx, spany, a0, a1, rdx, rdy;

	if (!cal_valid) {
		/* not calibrated yet: rough linear fallback */
		*sx = (u16)((u32)rx * (LCD_W - 1) / MAX_12BIT);
		*sy = (u16)((u32)ry * (LCD_H - 1) / MAX_12BIT);
		return;
	}

	affine_raw(rx, ry, &ax, &ay);

	/* locate the surrounding grid cell (screen space) and bilinearly
	 * interpolate the residual correction */
	spanx = LCD_W - 1 - 2 * GRID_INSET;
	spany = LCD_H - 1 - 2 * GRID_INSET;
	i = (ax - GRID_INSET) * (GRID_X - 1) / (spanx ? spanx : 1);
	j = (ay - GRID_INSET) * (GRID_Y - 1) / (spany ? spany : 1);
	if (i < 0) i = 0;
	if (i > GRID_X - 2) i = GRID_X - 2;
	if (j < 0) j = 0;
	if (j > GRID_Y - 2) j = GRID_Y - 2;

	x0 = grid_sx(i); x1 = grid_sx(i + 1);
	y0 = grid_sy(j); y1 = grid_sy(j + 1);
	u = (x1 > x0) ? ((ax - x0) << 8) / (x1 - x0) : 0;
	v = (y1 > y0) ? ((ay - y0) << 8) / (y1 - y0) : 0;
	if (u < 0) u = 0;
	if (u > 256) u = 256;
	if (v < 0) v = 0;
	if (v > 256) v = 256;

	a0 = res_x[j][i] * (256 - u) + res_x[j][i + 1] * u;
	a1 = res_x[j + 1][i] * (256 - u) + res_x[j + 1][i + 1] * u;
	rdx = (a0 * (256 - v) + a1 * v) >> 16;
	a0 = res_y[j][i] * (256 - u) + res_y[j][i + 1] * u;
	a1 = res_y[j + 1][i] * (256 - u) + res_y[j + 1][i + 1] * u;
	rdy = (a0 * (256 - v) + a1 * v) >> 16;

	ax += rdx;
	ay += rdy;
	if (ax < 0) ax = 0;
	if (ax > LCD_W - 1) ax = LCD_W - 1;
	if (ay < 0) ay = 0;
	if (ay > LCD_H - 1) ay = LCD_H - 1;

	*sx = (u16)ax;
	*sy = (u16)ay;
}

/*
 * ---------------------------------------------------------------------------
 * Small framebuffer overlay primitives (bounds-checked)
 * ---------------------------------------------------------------------------
 */
static inline void ov_pixel(int x, int y, unsigned int color)
{
	if (x < 0 || y < 0 || x >= LCD_W || y >= LCD_H)
		return;
	nintendo3ds_bottom_lcd_draw_pixel(x, y, color);
}

static void __maybe_unused ov_line(int x0, int y0, int x1, int y1, unsigned int color)
{
	int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
	int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
	int err = dx + dy, e2;

	for (;;) {
		ov_pixel(x0, y0, color);
		if (x0 == x1 && y0 == y1)
			break;
		e2 = 2 * err;
		if (e2 >= dy) {
			err += dy;
			x0 += sx;
		}
		if (e2 <= dx) {
			err += dx;
			y0 += sy;
		}
	}
}

static void ov_ring(int cx, int cy, int r, unsigned int color)
{
	int x = r, y = 0, err = 1 - r;

	while (x >= y) {
		ov_pixel(cx + x, cy + y, color);
		ov_pixel(cx + y, cy + x, color);
		ov_pixel(cx - y, cy + x, color);
		ov_pixel(cx - x, cy + y, color);
		ov_pixel(cx - x, cy - y, color);
		ov_pixel(cx - y, cy - x, color);
		ov_pixel(cx + y, cy - x, color);
		ov_pixel(cx + x, cy - y, color);
		y++;
		if (err < 0) {
			err += 2 * y + 1;
		} else {
			x--;
			err += 2 * (y - x) + 1;
		}
	}
}

static void ov_cross(int cx, int cy, int len, unsigned int color)
{
	int i;

	for (i = -len; i <= len; i++) {
		ov_pixel(cx + i, cy, color);
		ov_pixel(cx, cy + i, color);
	}
}

/* filled rect, clipped to the screen (draw_pixel skips only x<0/y<0, so the
 * right/bottom edges must be clamped here to avoid writing past the fb) */
static void ov_fill(int x, int y, int w, int h, unsigned int color)
{
	if (x < 0) { w += x; x = 0; }
	if (y < 0) { h += y; y = 0; }
	if (x + w > LCD_W) w = LCD_W - x;
	if (y + h > LCD_H) h = LCD_H - y;
	if (w <= 0 || h <= 0)
		return;
	nintendo3ds_bottom_lcd_draw_fillrect(x, y, w, h, color);
}

/* gboard-style key cap: filled face + 1px outline with the corner pixels left
 * out, which reads as a subtle rounded rectangle */
static void ov_keycap(int x, int y, int w, int h, unsigned int face, unsigned int edge)
{
	ov_fill(x, y, w, h, face);
	if (w < 3 || h < 3)
		return;
	ov_fill(x + 1,     y,         w - 2, 1,     edge);	/* top    */
	ov_fill(x + 1,     y + h - 1, w - 2, 1,     edge);	/* bottom */
	ov_fill(x,         y + 1,     1,     h - 2, edge);	/* left   */
	ov_fill(x + w - 1, y + 1,     1,     h - 2, edge);	/* right  */
}

/* per-key cell (touch hit box == drawn cap) vertical geometry */
static inline int vkb_key_y(const struct vkb_ctx_t *vkb, int row)
{
	(void)vkb;
	return VKB_TOP_OFF + row * VKB_ROW_STEP + KEY_VPAD;
}
static inline int vkb_key_h(const struct vkb_ctx_t *vkb)
{
	(void)vkb;
	return VKB_ROW_STEP - 2 * KEY_VPAD;
}

static void vkb_init(struct vkb_ctx_t *vkb);

/* draw the calibration marker grid (current node highlighted) */
static void calib_draw_step(void)
{
	const struct font_desc *font = g_touch ? g_touch->vkb.font : NULL;
	int i, j, ci, cj;

	cal_node_at(cal_step < CAL_N ? cal_step : CAL_N - 1, &ci, &cj);
	nintendo3ds_bottom_lcd_clear_screen(COLOR_BLACK);
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++) {
			unsigned int c = (i == ci && j == cj) ? COLOR_YELLOW
				       : (grid_have[j][i] ? COLOR_GREEN : COLOR_GREY);
			ov_ring(grid_sx(i), grid_sy(j), 7, c);
			ov_cross(grid_sx(i), grid_sy(j), 5, c);
		}
	if (font) {
		nintendo3ds_bottom_lcd_draw_textf(font, 30, LCD_H / 2 - font->height,
			COLOR_WHITE, COLOR_BLACK, "CALIBRATION %d/%d", cal_step + 1, CAL_N);
		nintendo3ds_bottom_lcd_draw_textf(font, 30, LCD_H / 2 + 2,
			COLOR_WHITE, COLOR_BLACK, "Start=done  B=redo");
	}
}

static void cal_reset(void)
{
	int i, j;

	cal_step = 0;
	cal_acc_x = cal_acc_y = cal_acc_n = 0;
	cal_tap_active = false;
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++)
			grid_have[j][i] = false;
}

/* auto-detect axis mapping and solve the global affine from the 3 corner taps */
static bool cal_solve_affine(void)
{
	int rx0 = grid_rx[0][0],          ry0 = grid_ry[0][0];
	int rx1 = grid_rx[0][GRID_X - 1], ry1 = grid_ry[0][GRID_X - 1];
	int rx2 = grid_rx[GRID_Y - 1][0], ry2 = grid_ry[GRID_Y - 1][0];
	int sx0 = grid_sx(0), sy0 = grid_sy(0);
	int dsx = grid_sx(GRID_X - 1) - sx0;	/* TL->TR screen-x */
	int dsy = grid_sy(GRID_Y - 1) - sy0;	/* TL->BL screen-y */
	int drx_x = rx1 - rx0, dry_x = ry1 - ry0;
	int drx_y = rx2 - rx0, dry_y = ry2 - ry0;
	int dx, dy;

	if (abs(drx_x) >= abs(dry_x)) { cal_x_src = 0; dx = drx_x; }
	else                          { cal_x_src = 1; dx = dry_x; }
	if (abs(dry_y) >= abs(drx_y)) { cal_y_src = 1; dy = dry_y; }
	else                          { cal_y_src = 0; dy = drx_y; }

	if (abs(dx) < CAL_MIN_SPAN || abs(dy) < CAL_MIN_SPAN)
		return false;

	cal_x_mul = (dsx << CAL_SHIFT) / dx;
	cal_x_add = (sx0 << CAL_SHIFT) - cal_x_mul * (cal_x_src ? ry0 : rx0);
	cal_y_mul = (dsy << CAL_SHIFT) / dy;
	cal_y_add = (sy0 << CAL_SHIFT) - cal_y_mul * (cal_y_src ? ry0 : rx0);
	return true;
}

/* residual at each captured node = target screen pos - affine-predicted pos */
static void cal_compute_residuals(void)
{
	int i, j, ax, ay;

	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++) {
			if (!grid_have[j][i]) {
				res_x[j][i] = 0;
				res_y[j][i] = 0;
				continue;
			}
			affine_raw(grid_rx[j][i], grid_ry[j][i], &ax, &ay);
			res_x[j][i] = grid_sx(i) - ax;
			res_y[j][i] = grid_sy(j) - ay;
		}
}

/* finish calibration: solve affine + residuals, then show the keyboard */
static void calib_finish(void)
{
	if (!cal_solve_affine()) {
		pr_warn("calibration corners too close, restarting\n");
		cal_reset();
		calib_draw_step();
		return;
	}
	cal_compute_residuals();
	cal_valid = true;
	calib = false;
	cal_step = 0;

	pr_info("calibration done: sx=raw%d*%d+%d sy=raw%d*%d+%d (+residual grid)\n",
		cal_x_src, cal_x_mul, cal_x_add, cal_y_src, cal_y_mul, cal_y_add);

	if (g_touch)
		vkb_init(&g_touch->vkb);
}

/* param callback: writing calib=1 (re)starts calibration; calib=0 shows kbd */
static int param_set_calib(const char *val, const struct kernel_param *kp)
{
	bool was = calib;
	int err = param_set_bool(val, kp);

	if (err)
		return err;

	if (calib && !was) {
		cal_reset();
		if (g_touch)
			calib_draw_step();
	} else if (!calib && was) {
		if (g_touch)
			vkb_init(&g_touch->vkb);
	}
	return 0;
}

static const struct kernel_param_ops calib_ops = {
	.set = param_set_calib,
	.get = param_get_bool,
};
module_param_cb(calib, &calib_ops, &calib, 0644);

/*
 * cal_blob: the entire calibration (affine + residual grid) as one text line,
 * so a saved calibration can be restored at boot without recomputing. The
 * driver stays storage-agnostic; where the blob is kept (which partition /
 * file) is decided by userspace/init, not here.
 *   save:    cat /sys/module/ctr_touch/parameters/cal_blob > <file>
 *   restore: cat <file> > /sys/module/ctr_touch/parameters/cal_blob
 * format: valid x_src x_mul x_add y_src y_mul y_add [res_x res_y] x (GRID_X*GRID_Y)
 */
static const char *cal_parse_int(const char *p, int *out)
{
	int sign = 1, v = 0;

	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	if (*p == '-') { sign = -1; p++; }
	else if (*p == '+') { p++; }
	if (*p < '0' || *p > '9')
		return NULL;
	while (*p >= '0' && *p <= '9')
		v = v * 10 + (*p++ - '0');
	*out = v * sign;
	return p;
}

static int param_get_cal_blob(char *buf, const struct kernel_param *kp)
{
	int i, j, n;

	n = scnprintf(buf, PAGE_SIZE, "%d %d %d %d %d %d %d",
		      cal_valid, cal_x_src, cal_x_mul, cal_x_add,
		      cal_y_src, cal_y_mul, cal_y_add);
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++)
			n += scnprintf(buf + n, PAGE_SIZE - n, " %d %d",
				       res_x[j][i], res_y[j][i]);
	n += scnprintf(buf + n, PAGE_SIZE - n, "\n");
	return n;
}

static int param_set_cal_blob(const char *val, const struct kernel_param *kp)
{
	int hdr[7], rx[GRID_Y][GRID_X], ry[GRID_Y][GRID_X], i, j;
	const char *p = val;

	for (i = 0; i < 7; i++) {
		p = cal_parse_int(p, &hdr[i]);
		if (!p)
			return -EINVAL;
	}
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++) {
			p = cal_parse_int(p, &rx[j][i]);
			if (p)
				p = cal_parse_int(p, &ry[j][i]);
			if (!p)
				return -EINVAL;
		}

	cal_x_src = hdr[1]; cal_x_mul = hdr[2]; cal_x_add = hdr[3];
	cal_y_src = hdr[4]; cal_y_mul = hdr[5]; cal_y_add = hdr[6];
	for (j = 0; j < GRID_Y; j++)
		for (i = 0; i < GRID_X; i++) {
			res_x[j][i] = rx[j][i];
			res_y[j][i] = ry[j][i];
		}
	cal_valid = !!hdr[0];

	/* a calibration was loaded: leave calibration mode and show the keyboard */
	if (cal_valid) {
		calib = false;
		if (g_touch)
			vkb_init(&g_touch->vkb);
	}
	pr_info("calibration loaded from blob (valid=%d)\n", cal_valid);
	return 0;
}

static const struct kernel_param_ops cal_blob_ops = {
	.set = param_set_cal_blob,
	.get = param_get_cal_blob,
};
module_param_cb(cal_blob, &cal_blob_ops, NULL, 0644);

/* calibration-mode poll: collect one averaged raw sample per grid node.
 * Start finishes early (after the 3 corners); B restarts. */
static void calib_poll(struct touch_hid *touch_hid, const u8 *raw_data)
{
	bool pendown = !(raw_data[0] & BIT(4));
	u16 hid = hid_read();
	u16 down = hid & ~hid_prev;
	u16 rx, ry;
	int ci, cj;

	hid_prev = hid;

	if (down & HID_START) {
		if (cal_step >= 3)
			calib_finish();
		return;
	}
	if (down & HID_B) {
		cal_reset();
		calib_draw_step();
		return;
	}

	if (cal_step >= CAL_N)
		return;

	cal_node_at(cal_step, &ci, &cj);

	if (pendown) {
		rx = le16_to_cpu((raw_data[0]  << 8) | raw_data[1]);
		ry = le16_to_cpu((raw_data[10] << 8) | raw_data[11]);
		cal_acc_x += rx;
		cal_acc_y += ry;
		cal_acc_n++;
		cal_tap_active = true;
		/* confirm contact visually on the active marker */
		ov_ring(grid_sx(ci), grid_sy(cj), 3, COLOR_CYAN);
	} else if (cal_tap_active) {
		if (cal_acc_n >= CAL_MIN_SAMPLES) {
			grid_rx[cj][ci] = cal_acc_x / cal_acc_n;
			grid_ry[cj][ci] = cal_acc_y / cal_acc_n;
			grid_have[cj][ci] = true;
			cal_step++;
		}
		cal_acc_x = cal_acc_y = cal_acc_n = 0;
		cal_tap_active = false;
		if (cal_step >= CAL_N)
			calib_finish();
		else
			calib_draw_step();
	}
}

static void vkb_draw_key(const struct vkb_ctx_t *vkb, int row, int col) {
	unsigned int face, edge, label_color;
	const char *label;
	int x, y, w, h, tw, tx, ty;

	if (vkb->x_sizes[row][col] == 0)	/* empty cell */
		return;

	label = vkb->shifted ? vkb_map_shift[row][col] : vkb_map_normal[row][col];
	if (!label)
		label = vkb_map_normal[row][col];
	if (!label)
		return;

	/* cell geometry: this is exactly the touch hit box (see vkb_init and
	 * the hit test in touch_input_poll), so the outline marks the press area */
	x = vkb->x_offsets[row][col];
	w = vkb->x_sizes[row][col];
	y = vkb_key_y(vkb, row);
	h = vkb_key_h(vkb);

	if (vkb->key_locked[row][col / sizeof(int)] & BIT(col % sizeof(int))) {
		face = KEY_FACE_LOCK; edge = KEY_EDGE_LOCK;		/* held modifier */
		label_color = COLOR_WHITE;
	} else if (row == touch_press_r && col == touch_press_c) {
		face = KEY_FACE_PRESS; edge = KEY_EDGE_PRESS;		/* finger on it now */
		label_color = COLOR_BLACK;
	} else if (focus_bottom && row == nav_row && col == nav_col) {
		/* d-pad/stick cursor: only while the buttons drive this screen.
		 * With the focus on the top screen there is nothing to select
		 * here, so no blue cap is left sitting on the keyboard. */
		face = KEY_FACE_SEL;  edge = KEY_EDGE_SEL;
		label_color = COLOR_WHITE;
	} else {
		face = KEY_FACE;      edge = KEY_EDGE;
		label_color = COLOR_WHITE;
	}

	ov_keycap(x, y, w, h, face, edge);

	/* gboard-style shift hint: on number/symbol keys (single-char, not a
	 * letter) show the alternate character small at the top of the cap, so
	 * you can see what Shift would produce. Letters are skipped (Shift just
	 * uppercases them). */
	{
		const char *n = vkb_map_normal[row][col];
		const char *sh = vkb_map_shift[row][col];
		char hint = 0;

		if (vkb->hint_font && n && sh && n[0] && !n[1] && sh[0] && !sh[1] &&
		    n[0] != sh[0] &&
		    !((n[0] >= 'a' && n[0] <= 'z') || (n[0] >= 'A' && n[0] <= 'Z')))
			hint = vkb->shifted ? n[0] : sh[0];

		tw = strlen(label) * vkb->font->width;
		tx = x + (w - tw) / 2;

		if (hint) {
			const struct font_desc *hf = vkb->hint_font;
			char hs[2] = { hint, '\0' };

			nintendo3ds_bottom_lcd_draw_text(hf, x + (w - hf->width) / 2,
					y + 2, KEY_HINT, face, hs);
			ty = y + 2 + hf->height + 1;	/* main label sits below the hint */
		} else {
			ty = y + (h - vkb->font->height) / 2;
		}
	}

	nintendo3ds_bottom_lcd_draw_text(vkb->font, tx, ty, label_color, face, label);
}

static void vkb_draw_bottom_lcd(const struct vkb_ctx_t *vkb)
{
	int i, j;

	for (j = 0; j < VKB_ROWS; j++) {
		for (i = 0; i < VKB_COLS; i++) {
			vkb_draw_key(vkb, j, i);
		}
	}
}

static void vkb_init(struct vkb_ctx_t *vkb)
{
	int x, i, j;

	vkb->font = find_font("10x18");
	vkb->hint_font = find_font("VGA8x8");	/* may be NULL: hints/badge skipped */
	vkb->last_key = 0;
	vkb->locked_key = false;
	vkb->shifted = false;

	for(j = 0; j < VKB_ROWS; j++) {
		int tx[VKB_COLS] = {0}, tw[VKB_COLS] = {0}, last = -1;
		/* Row 0 uses a tighter gap and a right boundary short of the
		 * screen edge, reserving BADGE_W px for the mode badge. */
		int gap = (j == 0) ? ROW0_GAP : vkb->font->width;
		int rbound = (j == 0) ? (LCD_W - BADGE_W) : LCD_W;

		/* pass 1: text position/width of every key in the row */
		x = 0;
		for(i = 0; i < VKB_COLS; i++) {
			if (!vkb_map_normal[j][i]) {
				tw[i] = 0;
				continue;
			}
			tw[i] = strlen(vkb_map_normal[j][i]) * vkb->font->width;
			tx[i] = x;
			x = x + tw[i] + gap;
			last = i;
		}

		/* pass 2: grow each cap/hit box up to KEY_HMARGIN into the gap,
		 * but never past the midpoint to a neighbour, so caps meet
		 * without overlapping and leave no dead strips. */
		for(i = 0; i < VKB_COLS; i++) {
			int lnr, rnl, gl, gr, el, er, cx0, cx1;

			if (tw[i] == 0) {
				vkb->x_sizes[j][i] = 0;
				vkb->x_offsets[j][i] = 0;
				continue;
			}
			lnr = (i > 0 && tw[i - 1]) ? tx[i - 1] + tw[i - 1] : 0;
			rnl = (i < last) ? tx[i + 1] : rbound;
			gl = tx[i] - lnr;
			gr = rnl - (tx[i] + tw[i]);
			el = (gl > 0 && gl / 2 < KEY_HMARGIN) ? gl / 2 : (gl > 0 ? KEY_HMARGIN : 0);
			er = (gr > 0 && gr / 2 < KEY_HMARGIN) ? gr / 2 : (gr > 0 ? KEY_HMARGIN : 0);
			cx0 = tx[i] - el;
			cx1 = tx[i] + tw[i] + er;
			if (cx0 < 0) cx0 = 0;
			if (cx1 > LCD_W) cx1 = LCD_W;
			vkb->x_offsets[j][i] = cx0;
			vkb->x_sizes[j][i] = cx1 - cx0;
		}
	}

	for(j = 0; j < VKB_ROWS; j++) {
		for(i = 0; i < VKB_COLS / sizeof(int) + 1; i++) {
			vkb->key_locked[j][i] = 0;
		}
	}

	nintendo3ds_bottom_lcd_clear_screen(COLOR_BLACK);
	vkb_draw_bottom_lcd(vkb);
	focus_draw_badge();
}
/* End VKB stuff */

/*
 * ---------------------------------------------------------------------------
 * Button / circle-pad keyboard navigation
 * ---------------------------------------------------------------------------
 */
static bool vkb_cell_valid(int r, int c)
{
	return r >= 0 && r < VKB_ROWS && c >= 0 && c < VKB_COLS &&
	       g_touch && g_touch->vkb.x_sizes[r][c] > 0;
}

static void nav_set(int r, int c)
{
	int oldr = nav_row, oldc = nav_col;

	nav_row = r;
	nav_col = c;
	if (g_touch) {
		vkb_draw_key(&g_touch->vkb, oldr, oldc);
		vkb_draw_key(&g_touch->vkb, nav_row, nav_col);
	}
}

static int nav_nearest_col(int r, int c)
{
	int d;

	if (vkb_cell_valid(r, c))
		return c;
	for (d = 1; d < VKB_COLS; d++) {
		if (vkb_cell_valid(r, c - d))
			return c - d;
		if (vkb_cell_valid(r, c + d))
			return c + d;
	}
	return -1;
}

static void nav_v(int dr)
{
	int r = nav_row, nc, i;

	for (i = 0; i < VKB_ROWS; i++) {
		r += dr;
		if (r < 0)
			r = VKB_ROWS - 1;
		else if (r >= VKB_ROWS)
			r = 0;
		nc = nav_nearest_col(r, nav_col);
		if (nc >= 0) {
			nav_set(r, nc);
			return;
		}
	}
}

static void nav_h(int dc)
{
	int c = nav_col, i;

	for (i = 0; i < VKB_COLS; i++) {
		c += dc;
		if (c < 0)
			c = VKB_COLS - 1;
		else if (c >= VKB_COLS)
			c = 0;
		if (vkb_cell_valid(nav_row, c)) {
			nav_set(nav_row, c);
			return;
		}
	}
}

/* read HID button register (active-low in hw); returns pressed-bit mask */
static u16 hid_read(void)
{
	if (!hid_reg)
		return 0;
	return (~ioread16(hid_reg)) & 0xFFFF;	/* 1 = pressed */
}

/* Compact badge showing which screen the buttons drive: "TOP" = arrow keys to
 * the console on the top screen, "BOT" = they drive the bottom screen (the
 * on-screen keyboard). It lives in the slot reserved on the right of row 0
 * (see vkb_init), so it does not overpaint the End/PU/PD keys. */
static void focus_draw_badge(void)
{
	const struct font_desc *f = g_touch ? g_touch->vkb.hint_font : NULL;
	const struct font_desc *big = g_touch ? g_touch->vkb.font : NULL;
	unsigned int face, edge, txt;
	const char *s;
	int bx, by, bw, bh;

	if (!f || !big)
		return;

	if (focus_bottom) {
		s = "BOT"; face = KEY_FACE_SEL;  edge = KEY_EDGE_SEL;  txt = COLOR_WHITE;
	} else {
		s = "TOP"; face = MODE_TOP_FACE; edge = MODE_TOP_EDGE; txt = COLOR_BLACK;
	}

	bw = BADGE_W - 4;
	bh = f->height + 6;
	bx = LCD_W - BADGE_W + 2;
	by = vkb_key_y(&g_touch->vkb, 0) + (vkb_key_h(&g_touch->vkb) - bh) / 2;	/* centre in row 0 */

	ov_keycap(bx, by, bw, bh, face, edge);
	nintendo3ds_bottom_lcd_draw_text(f, bx + (bw - (int)strlen(s) * f->width) / 2,
			by + (bh - f->height) / 2, txt, face, s);
}

/* Side effects of a focus change: drop whatever A was holding down (it would
 * stay stuck once the buttons stop feeding the keyboard), then refresh the
 * badge and the cursor cell (which loses/gains its highlight). Calibration
 * owns the screen, so no drawing while it runs - vkb_init repaints after. */
static void focus_apply(bool was)
{
	if (was == focus_bottom)
		return;

	if (!focus_bottom && nav_pressed_key && g_touch) {
		input_report_key(g_touch->input_dev, nav_pressed_key, 0);
		input_sync(g_touch->input_dev);
		nav_pressed_key = 0;
	}

	if (calib)
		return;

	focus_draw_badge();
	if (g_touch)
		vkb_draw_key(&g_touch->vkb, nav_row, nav_col);
}

/* param callback: userspace can move the focus too (the bottom screen is not
 * always a keyboard, so whatever draws there may want the buttons) */
static int param_set_focus_bottom(const char *val, const struct kernel_param *kp)
{
	bool was = focus_bottom;
	int err = param_set_bool(val, kp);

	if (err)
		return err;

	focus_apply(was);
	return 0;
}

static const struct kernel_param_ops focus_bottom_ops = {
	.set = param_set_focus_bottom,
	.get = param_get_bool,
};
module_param_cb(focus_bottom, &focus_bottom_ops, &focus_bottom, 0644);

/* button/circle-pad handling; returns true if an input event was emitted */
static bool kbd_nav(struct input_dev *input, const u8 *raw_data)
{
	u16 hid = hid_read();
	u16 down = hid & ~hid_prev;		/* newly pressed */
	u16 up = hid_prev & ~hid;		/* newly released */
	bool sync = false;
	int cdrow = 0, cdcol = 0;		/* circle-pad step this poll */
	s16 cx, cy;

	/* Select hands the buttons to the other screen */
	if (down & HID_SELECT) {
		bool was = focus_bottom;

		focus_bottom = !focus_bottom;
		focus_apply(was);
	}

	/* circle pad -> one step per push (must recenter to step again) */
	cx = (s16)(((raw_data[0x24] << 8) | raw_data[0x25]) & 0xFFF) - 2048;
	cy = (s16)(((raw_data[0x14] << 8) | raw_data[0x15]) & 0xFFF) - 2048;
	if (abs(cx) > 500 || abs(cy) > 500) {
		if (cpad_armed) {
			if (abs(cx) >= abs(cy))
				cdcol = (cx > 0) ? -1 : +1;	/* X is mirrored on hw */
			else
				cdrow = (cy > 0) ? -1 : +1;
			cpad_armed = false;
		}
	} else {
		cpad_armed = true;
	}

	if (focus_bottom) {
		/* move the on-screen-keyboard cursor (d-pad wins over stick) */
		int mr = (down & HID_UP) ? -1 : (down & HID_DOWN) ? +1 : cdrow;
		int mc = (down & HID_LEFT) ? -1 : (down & HID_RIGHT) ? +1 : cdcol;

		if (mr)
			nav_v(mr);
		if (mc)
			nav_h(mc);

		/* A = press/release the selected key */
		if (down & HID_A) {
			nav_pressed_key = vkb_map_keys[nav_row][nav_col];
			if (nav_pressed_key) {
				input_report_key(input, nav_pressed_key, 1);
				sync = true;
			}
		}
		if ((up & HID_A) && nav_pressed_key) {
			input_report_key(input, nav_pressed_key, 0);
			nav_pressed_key = 0;
			sync = true;
		}
	} else {
		/* focus on the top screen: d-pad -> arrow keys (hold-capable) */
		if (down & HID_UP)    { input_report_key(input, KEY_UP, 1);    sync = true; }
		if (up   & HID_UP)    { input_report_key(input, KEY_UP, 0);    sync = true; }
		if (down & HID_DOWN)  { input_report_key(input, KEY_DOWN, 1);  sync = true; }
		if (up   & HID_DOWN)  { input_report_key(input, KEY_DOWN, 0);  sync = true; }
		if (down & HID_LEFT)  { input_report_key(input, KEY_LEFT, 1);  sync = true; }
		if (up   & HID_LEFT)  { input_report_key(input, KEY_LEFT, 0);  sync = true; }
		if (down & HID_RIGHT) { input_report_key(input, KEY_RIGHT, 1); sync = true; }
		if (up   & HID_RIGHT) { input_report_key(input, KEY_RIGHT, 0); sync = true; }

		/* circle-pad -> momentary arrow taps */
		if (cdrow < 0) { input_report_key(input, KEY_UP, 1);    input_report_key(input, KEY_UP, 0);    sync = true; }
		if (cdrow > 0) { input_report_key(input, KEY_DOWN, 1);  input_report_key(input, KEY_DOWN, 0);  sync = true; }
		if (cdcol < 0) { input_report_key(input, KEY_LEFT, 1);  input_report_key(input, KEY_LEFT, 0);  sync = true; }
		if (cdcol > 0) { input_report_key(input, KEY_RIGHT, 1); input_report_key(input, KEY_RIGHT, 0); sync = true; }
	}

	/* universal shortcuts */
	if (down & HID_B) {
		input_report_key(input, KEY_BACKSPACE, 1);
		input_report_key(input, KEY_BACKSPACE, 0);
		sync = true;
	}
	if (down & HID_START) {
		input_report_key(input, KEY_ENTER, 1);
		input_report_key(input, KEY_ENTER, 0);
		sync = true;
	}

	hid_prev = hid;
	return sync;
}

static int touch_initialize(struct regmap *map)
{
	/* magic init sequence */
	static const struct reg_sequence initseq[] = {
		REG_SEQ(TOUCH_REG(0x24), 0x98, 10),
		REG_SEQ(TOUCH_REG(0x26), 0x00, 10),
		REG_SEQ(TOUCH_REG(0x25), 0x43, 10),
		REG_SEQ(TOUCH_REG(0x24), 0x18, 10),
		REG_SEQ(TOUCH_REG(0x17), 0x43, 10),
		REG_SEQ(TOUCH_REG(0x19), 0x69, 10),
		REG_SEQ(TOUCH_REG(0x1B), 0x80, 10),
		REG_SEQ(TOUCH_REG(0x27), 0x11, 10),
		REG_SEQ(TOUCH_REG(0x26), 0xEC, 10),
		REG_SEQ(TOUCH_REG(0x24), 0x18, 10),
		REG_SEQ(TOUCH_REG(0x25), 0x53, 10)
	};

	return regmap_multi_reg_write(map, initseq, ARRAY_SIZE(initseq));
}

static int touch_enable(struct regmap *map)
{
	int err = regmap_update_bits(map, TOUCH_REG(0x26), 0x80, 0x80);
	if (err) return err;

	err = regmap_update_bits(map, TOUCH_REG(0x24), 0x80, 0x00);
	if (err) return err;

	return regmap_update_bits(map, TOUCH_REG(0x25), 0x3C, 0x10);
}

static int __maybe_unused touch_disable(struct regmap *map)
{
	int err = regmap_update_bits(map, TOUCH_REG(0x26), 0x80, 0x00);
	if (err) return err;

	return regmap_update_bits(map, TOUCH_REG(0x24), 0x80, 0x80);
}

static int touch_request_data(struct regmap *map, u8 *buffer)
{
	int err;
	unsigned int reg;

	/* acknowledge touch? */
	err = regmap_read(map, TOUCH_REG(0x26), &reg);
	if (err) return err;

	/* no new data available */
	if (reg & BIT(1))
		return -ENODATA;

	return regmap_bulk_read(map, TOUCH_FIFO_REG, buffer, 0x34);
}

static void touch_input_poll(struct input_dev *input)
{
	struct touch_hid *touch_hid = input_get_drvdata(input);
	struct vkb_ctx_t *vkb = &touch_hid->vkb;

	u8 raw_data[0x40] __attribute__((aligned(sizeof(u32))));
	bool pendown;
	u16 raw_touch_x;
	u16 raw_touch_y;
	u16 screen_touch_x;
	u16 screen_touch_y;
	bool sync = false;
	int i, j, err;

	err = touch_request_data(touch_hid->map, raw_data);
	if (err == -ENODATA)
		return;

	if (err) {
		/*
			something bad happened
			TODO: reboot the controller or something?
		*/
		return;
	}

	/* diagnostic/calibration mode owns the screen and eats touches */
	if (calib) {
		calib_poll(touch_hid, raw_data);
		return;
	}

	/* physical buttons: top screen (arrows) or bottom screen (keyboard) */
	if (kbd_nav(input, raw_data))
		sync = true;

	pendown = !(raw_data[0] & BIT(4));

	if (pendown) {
		raw_touch_x = le16_to_cpu((raw_data[0]  << 8) | raw_data[1]);
		raw_touch_y = le16_to_cpu((raw_data[10] << 8) | raw_data[11]);
		touch_raw_to_screen(raw_touch_x, raw_touch_y,
				    &screen_touch_x, &screen_touch_y);

		if (show_touch) {
			/* new stroke: fully clear the previous stroke's dots
			 * (a keyboard redraw alone leaves dots in the gaps) */
			if (!overlay_stroke) {
				nintendo3ds_bottom_lcd_clear_screen(COLOR_BLACK);
				vkb_draw_bottom_lcd(vkb);
				focus_draw_badge();
			}
			ov_fill(screen_touch_x, screen_touch_y, 2, 2, COLOR_RED);
		}
		overlay_stroke = true;

		if(!touch_hid->pendown) {
			for(j = 0; j < VKB_ROWS; j++) {
				for(i = 0; i < VKB_COLS; i++) {
					if(vkb->x_sizes[j][i] > 0 &&
					   screen_touch_x >= vkb->x_offsets[j][i] &&
					   screen_touch_x < vkb->x_offsets[j][i] + vkb->x_sizes[j][i] &&
					   screen_touch_y >= vkb_key_y(vkb, j) &&
					   screen_touch_y < vkb_key_y(vkb, j) + vkb_key_h(vkb)) {
						touch_hid->pendown = true;

						touch_hid->touch_jiffies = jiffies;

						vkb->last_key = vkb_map_keys[j][i];
						if(vkb->key_locked[j][i / sizeof(int)] & BIT(i % sizeof(int))) {
							vkb->key_locked[j][i / sizeof(int)] &= ~BIT(i % sizeof(int));
							input_report_key(input, vkb->last_key, 0);
							if(vkb->last_key == KEY_LEFTSHIFT)
								vkb->shifted &= ~LEFT_SHIFTED;
							else if(vkb->last_key == KEY_RIGHTSHIFT)
								vkb->shifted &= ~RIGHT_SHIFTED;

							if(vkb->shifted == 0)
								vkb_draw_bottom_lcd(vkb);

							vkb->locked_key = true;

							vkb_draw_key(vkb, j, i);
						} else {
							input_report_key(input, vkb->last_key, 1);
							/* flash the pressed cap (one cell only) */
							touch_press_r = j;
							touch_press_c = i;
							vkb_draw_key(vkb, j, i);
						}

						vkb->held_row = j;
						vkb->held_col = i;

						sync = true;
						i = VKB_COLS;
						j = VKB_ROWS;
					}
				}
			}
		} else {
			if(!vkb->locked_key && time_is_before_jiffies(touch_hid->touch_jiffies + msecs_to_jiffies(500))) {
				vkb->key_locked[vkb->held_row][vkb->held_col / sizeof(int)] |= BIT(vkb->held_col % sizeof(int));
				vkb->locked_key = true;

				if(vkb_map_keys[vkb->held_row][vkb->held_col] == KEY_LEFTSHIFT)
					vkb->shifted |= LEFT_SHIFTED;
				else if(vkb_map_keys[vkb->held_row][vkb->held_col] == KEY_RIGHTSHIFT)
					vkb->shifted |= RIGHT_SHIFTED;

				if(vkb->shifted != 0)
					vkb_draw_bottom_lcd(vkb);

				vkb_draw_key(vkb, vkb->held_row, vkb->held_col);
			}
		}
	} else {
		touch_hid->pendown = false;
		overlay_stroke = false;

		/* finger lifted: restore the flashed cap (unless it locked, in
		 * which case it now draws in the locked style) */
		if (touch_press_r >= 0) {
			int pr = touch_press_r, pc = touch_press_c;

			touch_press_r = -1;
			touch_press_c = -1;
			vkb_draw_key(vkb, pr, pc);
		}

		if(vkb->locked_key) {
			vkb->locked_key = false;
		} else {
			if(vkb->last_key) {
				input_report_key(input, vkb->last_key, 0);
				sync = true;
			}
		}

		vkb->last_key = 0;
	}

	if(sync)
		input_sync(input);
}

static int touch_hid_probe(struct platform_device *pdev)
{
	int err;
	int i, j;
	struct device *dev;
	struct input_dev *input;
	struct regmap *map;
	struct touch_hid *touch_hid;

	dev = &pdev->dev;

	map = dev_get_regmap(dev->parent, NULL);
	if (!map)
		return -ENODEV;

	touch_hid = devm_kzalloc(dev, sizeof(*touch_hid), GFP_KERNEL);
	if (!touch_hid) {
		pr_err("failed to allocate memory for driver");
		return -ENOMEM;
	}

	input = devm_input_allocate_device(dev);
	if (!input){
		pr_err("failed to allocate input device");
		return -ENOMEM;
	}

	input_set_drvdata(input, touch_hid);
	input->name = "Nintendo 3DS touch HID";
	input->phys = DRIVER_NAME "/input0";

	input->dev.parent = dev;
	input->id.bustype = BUS_HOST;

	/* circle pad/mouse stuff */
	set_bit(EV_REL, input->evbit);
	set_bit(REL_X, input->relbit);
	set_bit(REL_Y, input->relbit);
	set_bit(REL_WHEEL, input->relbit);

	/* Enable VKB keys */
	set_bit(EV_KEY, input->evbit);
	input_set_capability(input, EV_MSC, MSC_SCAN);

	for (i = 0; i < VKB_ROWS; i++) {
		for (j = 0; j < VKB_COLS; j++) {
			if (vkb_map_keys[i][j])
				set_bit(vkb_map_keys[i][j], input->keybit);
		}
	}

	/* arrow keys: d-pad routed to the top screen (focus_bottom == false) */
	set_bit(KEY_UP, input->keybit);
	set_bit(KEY_DOWN, input->keybit);
	set_bit(KEY_LEFT, input->keybit);
	set_bit(KEY_RIGHT, input->keybit);

	touch_hid->map = map;
	touch_hid->input_dev = input;
	touch_hid->dev = dev;
	platform_set_drvdata(pdev, touch_hid);

	/* map the HID button register (read-only) for keyboard navigation */
	hid_reg = devm_ioremap(dev, CTR_HID_REG, 2);
	if (!hid_reg)
		pr_warn("could not map HID buttons; button navigation disabled\n");

	err = touch_initialize(touch_hid->map);
	if (!err)
		err = touch_enable(touch_hid->map);

	if (err) {
		pr_err("failed to initialize hardware (%d)\n", err);
		return err;
	}

	err = input_setup_polling(input, touch_input_poll);
	if (err) {
		pr_err("failed to setup polling (%d)\n", err);
		return err;
	}

	input_set_poll_interval(input, POLL_INTERVAL_DEFAULT);

	err = input_register_device(input);
	if (err) {
		pr_err("failed to register input device (%d)\n", err);
		return err;
	}

	g_touch = touch_hid;

	/* first boot (or ctr_touch.calib=1) starts calibration; a calibration
	 * supplied via module params (cal_valid=1) goes straight to the keyboard */
	if (calib && !cal_valid) {
		cal_reset();
		calib_draw_step();
	} else {
		calib = false;
		vkb_init(&touch_hid->vkb);
	}

	return 0;
}

static const struct of_device_id touch_hid_dt_ids[] = {
	{ .compatible = "nintendo," DRIVER_NAME, },
	{ }
};
MODULE_DEVICE_TABLE(of, touch_hid_dt_ids);

static struct platform_driver touch_hid_driver = {
	.probe = touch_hid_probe,

	.driver = {
		.name	= DRIVER_NAME,
		.owner	= THIS_MODULE,
		.of_match_table	= of_match_ptr(touch_hid_dt_ids),
	},
};
module_platform_driver(touch_hid_driver);

MODULE_AUTHOR("Sergi Granell <xerpi.g.12@gmail.com>, Santiago Herrera");
MODULE_DESCRIPTION("Nintendo 3DS touchscreen/circlepad driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRIVER_NAME);
