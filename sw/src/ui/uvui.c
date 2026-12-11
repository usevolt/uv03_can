/*
 * This file is part of the uv_hal distribution (www.usevolt.fi).
 * Copyright (c) 2017 Usevolt Oy.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, version 3.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
*/


#include "ui/uvui.h"

#if CONFIG_UI

#include <uv_ui.h>
#include <uv_rtos.h>
#include <unistd.h>
#include <string.h>
#include <limits.h>
#include "main.h"
#include "system.h"
#include "find.h"
#include "logcap.h"
#include "selfupdate.h"
#include "pcandrv.h"
#include "credentials.h"
#include "mqtt.h"
#include "uvstdin.h"
#include "ui/devicetab.h"
#include "joystick.h"
#include "ui/fleettab.h"
#include "ui/settingstab.h"
#include "remotecan.h"
#include "ui/uv_uitextedit.h"
#include "ui/uv_uiimage.h"
#include "ui/uv_uiacceptdialog.h"
// The Usevolt logo, compiled into the binary as a byte array (usevolt_bg_png /
// usevolt_bg_png_len). Generated from media/usevolt_bg.png by the makefile and
// drawn as a faint background watermark.
#include "media_usevolt_bg.h"
// The image on the "Remove" buttons (minus_hd_png / minus_hd_png_len), served to
// the tabs that carry one by uvui_get_remove_media(). Both generated headers
// define their arrays, so each may be included in exactly one source file.
#include "media_minus_hd.h"


// How long the update dialog waits for the account's connect to settle before
// it is opened anyway (see update_step())
#define UPDATE_DIALOG_MAX_WAIT_MS	20000


// Maximum number of device-tab-window tabs: "Overview" + one per device +
// "Add device".
#define UVUI_TAB_MAX			(1 + SYSTEM_DEV_MAX_COUNT + 1)
// Maximum number of objects the tab content area can hold at once.
#define TABWINDOW_OBJ_MAX		16
// UI step interval in milliseconds.
#define STEP_MS					20
// Height of the one-line log strip shown below the tab window.
#define LOG_LINE_H				26
// Height of the command-line input shown at the bottom of the expanded log view.
#define LOG_INPUT_H				34
// How long an interactive prompt may wait behind the collapsed log before the
// log opens again by itself to show it.
#define LOG_PROMPT_REOPEN_MS	3000
// Horizontal margin for the log widgets.
#define MARGIN_X				8

// Blend colour for the background logo watermark: white at a low alpha, so the
// white logo is drawn faintly over the dark display background. The alpha byte
// (0x10 ~ 6%) sets how visible it is.
#define WATERMARK_COLOR			C(0x10FFFFFF)


// The top-level tabs. "System" holds the system overview and one tab per device,
// as a nested tab window; "Fleet" holds the fleet view; "Settings" holds the
// account the file server and the fleet broker are used with.
typedef enum {
	MAINTAB_SYSTEM = 0,
	MAINTAB_FLEET,
	MAINTAB_SETTINGS,
	MAINTAB_COUNT,
} maintab_e;

// Names of the top-level tabs (handed to the main tab window as a pointer array).
static char *maintab_names[MAINTAB_COUNT] = { "System", "Fleet", "Settings" };

// The main tabs shown, MAINTAB_FIRST up to but not including MAINTAB_END. A
// web browser has no CAN bus, and with it no "System" tab, and the account
// comes from the page's login form, which leaves the Settings tab nothing to
// offer: there the Fleet tab is all there is. The tab window's indexes are
// MAINTAB_FIRST behind the MAINTAB_* values. The Settings tab is still stepped
// when it is not shown, which is what connects the account at start-up.
#if CONFIG_TARGET_WEB
#define MAINTAB_FIRST	MAINTAB_FLEET
#define MAINTAB_END		MAINTAB_SETTINGS
#else
#define MAINTAB_FIRST	MAINTAB_SYSTEM
#define MAINTAB_END		MAINTAB_COUNT
#endif


typedef struct {
	bool terminate;

	uv_uidisplay_st display;
	uv_uiobject_st *display_buffer[8];

	// faint Usevolt logo drawn as a background watermark: an image object filling
	// the display, added as its back-most child so it sits behind the (transparent)
	// tab window and shows through the gaps between the opaque panels. The bitmap is
	// the logo compiled into the binary (media_usevolt_bg.h).
	uv_uimedia_st bg_media;
	uv_uiimage_st bg_image;

	// top-level tab window filling the display: the "System" tab holds the nested
	// device tab window below, the "Fleet" tab is still empty
	uv_uitabwindow_st maintabs;
	uv_uiobject_st *maintabs_buf[4];
	maintab_e maintab;

	// device tab window, nested inside the "System" main tab. It exists only while
	// that main tab is active; selecting another main tab clears the main tab's
	// content area and with it this window.
	uv_uitabwindow_st tabwindow;
	uv_uiobject_st *tabwindow_buffer[TABWINDOW_OBJ_MAX];

	// tab name strings, and the array of pointers handed to the tab window
	// (the tab window uses UITABWINDOW_LIST_OF_POINTERS, i.e. a char* array).
	char tab_name_buffer[UVUI_TAB_MAX][128];
	char *tab_names[UVUI_TAB_MAX];
	// per-tab names as actually drawn: the full names, or shortened with a
	// trailing "..." when the tabs would not all fit (see compute_tab_display())
	char tab_display_buffer[UVUI_TAB_MAX][128];
	uint16_t tab_count;

	// index of the "Add device" tab, or -1 when the system is full
	int16_t add_tab_index;

	// index of the selected device tab. Kept here rather than read from the tab
	// window, which is destroyed and re-created every time the main tab changes,
	// so the selection survives a trip to another main tab.
	int16_t device_tab;

	// log view: an opaque window pinned to the bottom of the screen, always
	// visible. Minimized it shows a short titled frame with the newest log line;
	// expanded it animates up to fill the screen with the scrollable history. The
	// text buffer is large so a full screen of (colour-coded) lines fits at once.
	uv_uiwindow_st log_window;
	uv_uiobject_st *log_window_buf[4];
	uv_uiframewindow_st log_frame;
	uv_uiobject_st *log_frame_buf[4];
	char log_title_str[128];
	uv_uilabel_st log_full;
	char log_full_str[40960];
	uv_uibutton_st log_close;
	// command line shown along the bottom of the expanded log view: what the user
	// types here is fed to uvcan's stdin (uv_stdin_feed), so the interactive
	// prompts can be answered from the GUI. Hidden while the log is minimized.
	uv_uitextedit_st log_input;
	char log_input_buf[256];
	// height of the window in its minimized state (frame title + one log line)
	int16_t log_collapsed_h;
	// how many lines the log view is scrolled back from the newest line (0 = the
	// newest line is at the bottom). The wheel adjusts this to page through the
	// captured history; the view always shows one screenful, anchored here.
	int log_scroll_lines;

	// scalar transition animating the log window's top edge (and a flag for while
	// it is animating); log_expanded is the target state
	uv_uiscalartransition_st log_trans;
	int16_t log_anim_top;
	bool log_animating;
	bool log_expanded;
} uvui_st;


static uvui_st _uvui;
#define this (&_uvui)


// Status-dot colours for the device tabs, by CAN-bus state: grey when offline,
// light yellow on boot-up, strong yellow in pre-operational and green when
// operational. A hollow (ring) dot additionally marks a device with no
// configuration file assigned.
#define DOT_COLOR_OFFLINE		C(0xFF888888)
#define DOT_COLOR_BOOTUP		C(0xFFF7E98A)
#define DOT_COLOR_PREOP			C(0xFFF2C200)
#define DOT_COLOR_OP			C(0xFF22B14C)


// Status-dot geometry drawn before a device tab name: the gap from the tab's
// left edge to the dot, the dot diameter, and the total space reserved (so the
// tab name is shifted right to clear the dot).
#define TAB_DOT_PAD			6
#define TAB_DOT_DIAMETER	12
#define TAB_DOT_SPACE		(TAB_DOT_PAD + TAB_DOT_DIAMETER + 2)


static void show_active_maintab(void);
static uv_uiobject_ret_e maintab_step(void *me, const uint16_t step_ms);
static void build_device_tabs(void);
static void populate_tab_names(void);
static void rebuild_tabs(void);
static void show_active_tab(void);
static uv_uiobject_ret_e tabwindow_step(void *me, const uint16_t step_ms);
static color_t tab_dot_color(void *me, uint16_t tab_i);
static void update_step(void);
static void pcandrv_step(void);
static void tabwindow_draw(void *me, const uv_bounding_box_st *pbb);
static void tabwindow_touch(void *me, uv_touch_st *touch);
static int16_t tab_dot_space(uint16_t tab_i);
static void log_window_touch(void *me, uv_touch_st *touch);


// Set for one cycle when the minimized log frame is tapped (see
// log_window_touch), requesting the full log view to open.
static bool log_line_clicked;


void uvui_set_log_title(const char *title) {
	if (title == NULL) {
		title = "Log";
	}
	strncpy(this->log_title_str, title, sizeof(this->log_title_str) - 1);
	this->log_title_str[sizeof(this->log_title_str) - 1] = '\0';
	// the title buffer is the one the frame already points at; refresh to redraw
	uv_ui_refresh(&this->log_frame);
}


void uvui_reset_log_title(void) {
	uvui_set_log_title("Log");
}


uv_uimedia_st *uvui_get_remove_media(void) {
	// Decoded once and kept: the renderer caches decoded images by name anyway,
	// so the cost is a pointer either way, and every caller gets the same one.
	static uv_uimedia_st media;
	static bool loaded;
	if (!loaded) {
		uv_uimedia_newbitmapexmem_mem(&media, "minus_hd",
				minus_hd_png, minus_hd_png_len);
		loaded = true;
	}
	else {
	}
	return &media;
}


bool uvui_log_is_expanded(void) {
	return this->log_expanded;
}


/// @brief: Returns true while the "System" main tab is active, i.e. while the
/// nested device tab window exists and may be refreshed. On any other main tab
/// its widgets are not part of the display and must be left alone.
static bool device_tabs_shown(void) {
	return this->maintab == MAINTAB_SYSTEM;
}


/// @brief: Starts the animation that expands the minimized log frame into the
/// full-screen log view. No-op if it is already expanded.
static void log_expand(void) {
	if (!this->log_expanded) {
		this->log_expanded = true;
		this->log_animating = true;
		// open anchored at the newest line (the live tail), and show the Close
		// button and stdin command line (both hidden while minimized)
		this->log_scroll_lines = 0;
		uv_uiobject_set_visible(&this->log_close, true);
		uv_uiobject_set_visible(&this->log_input, true);
		uv_uitransition_play(&this->log_trans);
	}
}


/// @brief: Starts the animation that collapses the full-screen log view back
/// into the minimized bottom frame. No-op if it is already collapsed.
static void log_collapse(void) {
	if (this->log_expanded) {
		this->log_expanded = false;
		this->log_animating = true;
		// the Close button and command line have no place in the minimized frame
		uv_uiobject_set_visible(&this->log_close, false);
		// A button clears its "clicked" state only when it is stepped, which a
		// hidden one is not: the click that closed the log would still read as a
		// click on the next expand. An expand made after the display step - an
		// interactive prompt asking for an answer - would then be collapsed again
		// in the same cycle, and the log never opened for the user's next prompt.
		this->log_close.state = UIBUTTON_UP;
		uv_uiobject_set_visible(&this->log_input, false);
		uv_uitransition_reverseplay(&this->log_trans);
	}
}


void uvui_exec(void) {
	// start capturing stdout/stderr so the log strip can show it (also keeps
	// echoing to the terminal). Done first so UI start-up messages are captured.
	logcap_init();

	// Route stdin through an internal pipe so the GUI can answer the interactive
	// prompts (saveparam / loadparam / db_check_can_if_version) live from the log
	// view's command line. Those prompts read stdin via uv_stdin_getline/getchar,
	// which block cooperatively (no scheduler-halting interrupt mask), so the UI
	// stays responsive while a prompt waits; uv_stdin_feed() then supplies the
	// typed answer. See uvstdin.c.
#if !CONFIG_TARGET_WEB
	uv_stdin_use_pipe();
#endif

	// The broker client runs on a task of its own from here on, rather than
	// being stepped by this loop: what it carries - the fleet view, and the CAN
	// frames of a bridged bus - should not wait for a UI cycle.
	mqtt_start_pump();

	// Ask the file server once, in the background, whether a newer uvcan has
	// been published; update_step() tells the user when the answer comes back.
	// Started here so the request runs while the UI is being built and nothing
	// waits for it -- a failed check is silent, because a machine on a CAN bus
	// in a field has no network and has not asked about this. Only when the
	// Settings tab's "Check updates on start up" is ticked.
#if CONFIG_TARGET_WEB
	// the page is always the newest one the server has
	if (false) {
	}
#else
	if (credentials_get_check_updates()) {
		selfupdate_check_async();
	}
#endif
	else {
		printf("Not checking for a newer uvcan: \"Check updates on start up\" is "
				"off in the Settings tab.\n");
		fflush(stdout);
	}

	uv_ui_init();

	this->terminate = false;
	uv_uidisplay_init(&this->display, this->display_buffer, UV_UIWINDOW_BUFFER_LEN(this->display_buffer), &uv_uistyles[0]);
	uv_uidisplay_set_touch_indicator(&this->display, true);

	// the top-level tab window fills the whole display; keep it transparent so the
	// display background colour shows through instead of the window's opaque
	// (near-black) fill. Its tabs get the plain HAL header (no status dots); the
	// nested device tab window built into the "System" tab draws its own.
	uv_uitabwindow_init(&this->maintabs, MAINTAB_END - MAINTAB_FIRST,
			&uv_uistyles[0], this->maintabs_buf, UV_UIWINDOW_BUFFER_LEN(this->maintabs_buf), &maintab_names[MAINTAB_FIRST]);
	uv_uiwindow_set_transparent(&this->maintabs, true);
	int16_t disp_w = uv_uibb(&this->display)->w;
	int16_t disp_h = uv_uibb(&this->display)->h;

	// background watermark: load the compiled-in Usevolt logo and add it as the
	// display's first (back-most) child, filling the whole display and centered.
	// The blend colour's low alpha draws it faint; being back-most and behind the
	// transparent tab window, it shows through the gaps between the opaque panels.
	uv_uimedia_newbitmapexmem_mem(&this->bg_media, "usevolt_bg",
			usevolt_bg_png, usevolt_bg_png_len);
	uv_uiimage_init(&this->bg_image, &this->bg_media,
			UIIMAGE_WRAP_BORDER, ALIGN_CENTER);
	uv_uiimage_set_blendc(&this->bg_image, WATERMARK_COLOR);
	uv_uidisplay_addxy(&this->display, &this->bg_image, 0, 0, disp_w, disp_h);

	// minimized log height: enough for the frame title row plus one line of text.
	// Two text lines worth of height plus the frame/window margins is ample.
	int16_t line_h = uv_ui_get_string_height("A", &UI_MONO_FONT);
	this->log_collapsed_h = (int16_t) (line_h * 2 + 4 * MARGIN_X);

	// the main tab window fills the display above the minimized log frame
	uv_uidisplay_addxy(&this->display, &this->maintabs,
			0, 0, disp_w, disp_h - this->log_collapsed_h);

	// log view: an opaque window pinned to the bottom of the screen, always
	// visible. It is added last so it draws on top of the tab window. Minimized it
	// occupies log_collapsed_h at the bottom; expanded it animates up to the top.
	uv_uiwindow_init(&this->log_window, this->log_window_buf, UV_UIWINDOW_BUFFER_LEN(this->log_window_buf), &uv_uistyles[0]);
	uv_uiwindow_set_transparent(&this->log_window, false);
	uv_uiobject_set_touch_callb(&this->log_window, &log_window_touch);
	uv_uidisplay_addxy(&this->display, &this->log_window,
			0, disp_h - this->log_collapsed_h, disp_w, this->log_collapsed_h);

	// titled frame filling the window. Its title (default "Log") is updated to
	// describe ongoing activity, e.g. system saving progress. Its height is kept in
	// sync with the window as it animates (see the loop below).
	strcpy(this->log_title_str, "Log");
	uv_uiframewindow_init(&this->log_frame, this->log_frame_buf, UV_UIWINDOW_BUFFER_LEN(this->log_frame_buf), &uv_uistyles[0]);
	uv_uiframewindow_set_title(&this->log_frame, this->log_title_str);
	uv_uiwindow_addxy(&this->log_window, &this->log_frame,
			MARGIN_X, MARGIN_X, disp_w - 2 * MARGIN_X,
			this->log_collapsed_h - 2 * MARGIN_X);
	uv_bounding_box_st lfc = uv_uiframewindow_get_content_bb(&this->log_frame);

	this->log_full_str[0] = '\0';
	// monospace so log columns (timestamps, hex dumps, progress) line up
	uv_uilabel_init(&this->log_full, &UI_MONO_FONT, ALIGN_TOP_LEFT,
			uv_uistyles[0].text_color, this->log_full_str);
	// Size the label to the frame's content area (not the whole display): the log
	// pages its own text, so only the visible lines are ever in the string, and a
	// label is not clipped to its bounding box. Keeping the height at the frame
	// size stops the window's content box (and thus a scroll bar) from being grown
	// to the full display height while the log is collapsed.
	uv_uiframewindow_addxy(&this->log_frame, &this->log_full,
			0, 0, lfc.w, lfc.h);

	// Close button, shown only while expanded
	uv_uibutton_init(&this->log_close, "Close", &uv_uistyles[0]);
	uv_uiwindow_addxy(&this->log_window, &this->log_close,
			disp_w - 120 - 2 * MARGIN_X, 2 * MARGIN_X, 120, LOG_LINE_H + 8);
	uv_uiobject_set_visible(&this->log_close, false);

	// stdin command line, shown only while expanded. Added last so it draws on top
	// of the log text; positioned along the bottom (within the frame) each cycle
	// (the window height changes as it animates). What is entered here is fed to
	// uvcan's stdin.
	uv_uitextedit_init(&this->log_input, this->log_input_buf,
			sizeof(this->log_input_buf),
			UITEXTEDIT_FLAG_ONELINE | UITEXTEDIT_FLAG_CMDLINE, &uv_uistyles[0]);
	uv_uitextedit_set_font(&this->log_input, &UI_MONO_FONT);
	uv_uitextedit_set_align(&this->log_input, ALIGN_CENTER_LEFT);
	uv_uiwindow_addxy(&this->log_window, &this->log_input,
			MARGIN_X, disp_h - LOG_INPUT_H - MARGIN_X,
			disp_w - 2 * MARGIN_X, LOG_INPUT_H);
	uv_uiobject_set_visible(&this->log_input, false);

	// the transition animates the log window's top edge between the minimized
	// frame (collapsed) and the top of the screen (expanded)
	this->log_expanded = false;
	this->log_animating = false;
	this->log_anim_top = disp_h - this->log_collapsed_h;
	uv_uiscalartransition_init(&this->log_trans, UITRANSITION_EASING_INOUT_QUAD,
			125, disp_h - this->log_collapsed_h, 0, &this->log_anim_top);

	// start listening for OPERATIONAL heartbeats so devices are flagged online
	// live while the UI is open, and pick up devices already seen
	find_start_monitor();
	find_update_device_states(&dev.system);

	// populate the initially active "System" main tab, which in turn builds the
	// device tab window and its initially active "Overview" tab
	this->maintab = MAINTAB_FIRST;
	this->device_tab = 0;
	show_active_maintab();

	// previous device count, used to rebuild the tabs as a CAN search discovers
	// devices so their tabs appear live
	uint8_t prev_dev_count = system_get_dev_count(&dev.system);

	// log-text refresh tracking: only re-fetch/redraw the log when something that
	// affects it changed (new lines captured, scrolled, or the frame resized).
	// New lines are detected via the monotonic capture sequence rather than the
	// stored line count, which saturates once the ring buffer fills.
	unsigned long prev_seq = ULONG_MAX;
	int prev_scroll = -1;
	int prev_visible_lines = -1;

	// stdin prompt tracking: when a prompt asks for an answer, auto-expand the log
	// so its command line (and the question above it) are visible. Counted rather
	// than watched as a "is a read blocked right now" flag: a prompt whose answer
	// is already in the pipe never blocks, and a prompt starting right after the
	// previous one was answered leaves no gap to see, so both would be missed. Only
	// on a new prompt, so the user can still collapse the view back while one waits.
	unsigned long prev_prompts = uv_stdin_get_prompt_count();
	// whether a waiting prompt is hidden behind the collapsed log, and since when
	bool prompt_hidden = false;
	uint32_t prompt_hidden_tick = 0;

	while (true) {
		uv_uidisplay_step(&this->display, STEP_MS);

		if (this->terminate) {
			break;
		}

		// auto-expand the log view when an interactive prompt appears, so the user
		// can answer it from the log command line
		unsigned long prompts_now = uv_stdin_get_prompt_count();
		if (prompts_now != prev_prompts) {
			prev_prompts = prompts_now;
			log_expand();
		}
		// A prompt still waiting behind a collapsed log - the user closed it to
		// look at the tab or to press Stop - opens it again after a while: the
		// minimized strip shows only the last line of the question, so the load
		// would otherwise just sit there with nothing telling that it waits for
		// an answer.
		if (uv_stdin_is_waiting() && !this->log_expanded &&
				!this->log_animating) {
			if (!prompt_hidden) {
				prompt_hidden = true;
				prompt_hidden_tick = uv_rtos_get_tick_count();
			}
			else if (((uv_rtos_get_tick_count() - prompt_hidden_tick) *
					UV_RTOS_TICK_PERIOD_MS) >= LOG_PROMPT_REOPEN_MS) {
				log_expand();
			}
			else {
			}
		}
		else {
			prompt_hidden = false;
		}

		// the joystick driver starts with a configuration a system file brought
		// or the joystick window saved, and restarts when that changes
		joystick_step();

		// poll the device tab: its file pickers, the running simulators and the
		// progress of any asynchronous device operation. Driven from here rather
		// than from the device tab window's step callback so it keeps running while
		// another main tab is shown and the device tabs do not exist.
		if (devicetab_step()) {
			// the user picked a new device file or removed a device: refresh tab
			// names and content. The removal flag is consumed either way so it
			// cannot leak into a later, unrelated rebuild.
			bool removed = devicetab_poll_device_removed();
			if (device_tabs_shown()) {
				rebuild_tabs();
				if (removed) {
					// the removed device was the active tab; move the selection to
					// the tab just before it (another device, or the overview tab
					// when the removed device was the first / only one) rather than
					// letting the device that shifted into the freed slot take over
					// the selection
					int16_t tab = uv_uitabwindow_get_tab(&this->tabwindow);
					uv_uitabwindow_set_tab(&this->tabwindow, (tab > 0) ? tab - 1 : 0);
				}
				// a removal can shrink the tab list below the active index; keep the
				// selection in range before re-showing
				else if (uv_uitabwindow_get_tab(&this->tabwindow) >= this->tab_count) {
					uv_uitabwindow_set_tab(&this->tabwindow, this->tab_count - 1);
				}
				else {
					// the selection is still valid
				}
				show_active_tab();
			}
		}

		// pump the Fleet tab's MQTT client and poll its widgets. Like the device
		// tab above this runs on every main tab, so the broker connection stays up
		// and the fleet list keeps filling in while the System tab is shown.
		if (fleettab_step() && (this->maintab == MAINTAB_FLEET)) {
			show_active_maintab();
		}

		// the account: connects once at start-up whichever main tab is shown, and
		// polls its own widgets while the Settings tab is
		settingstab_step();

		// a newer uvcan found by the start-up check: offer it, whichever main tab
		// is shown
		update_step();

		// Windows: the PCAN-USB driver is not installed, so no CAN bus can be
		// opened; say so and offer the download
		pcandrv_step();

		// reflect any device that just came online: redraw the tab dots and
		// refresh the active tab so its state label/dot update too. While an async
		// device operation is in progress the state is frozen (the operation owns
		// the SDO client, and a flash resets the device).
		if (!devicetab_is_busy() && !settingstab_is_busy() &&
				find_update_device_states(&dev.system) &&
				device_tabs_shown()) {
			// rebuild rather than plain refresh: coming online can also bring the
			// device's own name, which the tab titles are built from
			rebuild_tabs();
			show_active_tab();
		}

		// live auto-discovery: pick up devices as they appear on the bus without a
		// manual search. Skipped while an async operation owns the SDO client and
		// while a search runs (the search adds devices itself). New devices grow the
		// device count, which the block below turns into a tab rebuild; an in-place
		// identity upgrade (a BOOT-UP placeholder becoming readable) keeps the count,
		// so refresh here when the poll reports a change. On another main tab there
		// are no tabs to rebuild; entering the System tab builds them from the
		// current state anyway.
		if (!devicetab_is_busy() && !settingstab_is_busy() &&
				find_search_is_finished() &&
				find_poll_new_devices() && device_tabs_shown()) {
			rebuild_tabs();
			show_active_tab();
		}

		// rebuild the tab set when the device count changes (e.g. as an async CAN
		// search discovers devices, or one is removed), so the tabs track the
		// device list live
		uint8_t dev_count_now = system_get_dev_count(&dev.system);
		if (dev_count_now != prev_dev_count) {
			prev_dev_count = dev_count_now;
			if (device_tabs_shown()) {
				rebuild_tabs();
				// a shrink can drop the active index out of range; keep it valid
				if (uv_uitabwindow_get_tab(&this->tabwindow) >= this->tab_count) {
					uv_uitabwindow_set_tab(&this->tabwindow, this->tab_count - 1);
				}
				show_active_tab();
			}
		}

		// start the expand / collapse animation when the strip or Close is clicked
		if (log_line_clicked) {
			log_line_clicked = false;
			log_expand();
		}
		else if (this->log_expanded &&
				uv_uibutton_clicked(&this->log_close)) {
			log_collapse();
		}
		else {
			// nothing to toggle this cycle
		}

		// drive the animation: resize the window AND its frame to the animated top
		// edge so the frame border and title track the window as it grows/shrinks
		if (this->log_animating) {
			uv_uitransition_step(&this->log_trans, &this->display, STEP_MS);
			if (!uv_uitransition_is_playing(&this->log_trans)) {
				// snap to the exact end position
				this->log_animating = false;
				this->log_anim_top = this->log_expanded ?
						0 : (disp_h - this->log_collapsed_h);
			}
			int16_t win_h = disp_h - this->log_anim_top;
			uv_uibb(&this->log_window)->y = this->log_anim_top;
			uv_uibb(&this->log_window)->height = win_h;
			uv_uibb(&this->log_frame)->height = win_h - 2 * MARGIN_X;
			uv_ui_refresh(&this->display);
		}

		// the command line owns the keyboard only while the log is expanded; feed
		// what the user submits to uvcan's stdin so the interactive prompts can be
		// answered live.
		//
		// Only while a prompt is actually reading: stdin is a pipe, so a line
		// submitted with nothing waiting for it would stay there until the next
		// prompt read it as its answer. That prompt would then never block, so it
		// would answer itself without the log ever opening to show what was asked -
		// a single Enter on the empty command line was enough to make the next
		// parameter-file query pick its default silently.
		uv_uitextedit_set_focused(&this->log_input, this->log_expanded);
		if (uv_uitextedit_submitted(&this->log_input)) {
			const char *line = uv_uitextedit_get_text(&this->log_input);
			if (uv_stdin_is_waiting()) {
				uv_stdin_feed(line);
			}
			else if (strlen(line) != 0) {
				// say where the line went; a bare Enter is dropped silently
				printf("Nothing is waiting for input, '%s' discarded.\n", line);
				fflush(stdout);
			}
			else {
				// empty line with no prompt waiting: nothing to do
			}
			uv_uitextedit_set_text(&this->log_input, "");
		}

		// mouse wheel pages the expanded log view through the captured history
		int16_t scroll = uv_ui_get_scroll();
		if ((scroll != 0) && this->log_expanded) {
			// wheel up (positive) scrolls back to older lines, ~3 lines per notch
			this->log_scroll_lines += scroll * 3;
		}
		if (!this->log_expanded) {
			// minimized: always pinned to the newest line (the live tail)
			this->log_scroll_lines = 0;
		}

		// how many log lines fit the frame's current content height. While the log
		// is expanded, reserve a row at the bottom for the stdin command line so the
		// text does not run underneath it.
		int16_t line_h = uv_ui_get_string_height("A", &UI_MONO_FONT);
		uv_bounding_box_st fc =
				uv_uiframewindow_get_content_bb(&this->log_frame);
		int usable_h = fc.height;
		if (this->log_expanded) {
			usable_h -= (LOG_INPUT_H + MARGIN_X);
		}
		int visible_lines = usable_h / line_h;
		if (visible_lines < 1) {
			visible_lines = 1;
		}

		// pin the command line to the bottom of the frame's content area, matching
		// the log text's left edge and width so it stays inside the frame border
		// (fc is in log-window coordinates, as is the command line)
		if (this->log_expanded) {
			uv_uibb(&this->log_input)->x = fc.x;
			uv_uibb(&this->log_input)->width = fc.width;
			uv_uibb(&this->log_input)->y = fc.y + fc.height - LOG_INPUT_H;
			uv_uibb(&this->log_input)->height = LOG_INPUT_H;
		}
		// clamp the scroll-back to the available history
		int line_count = logcap_get_line_count();
		int max_scroll = line_count - visible_lines;
		if (max_scroll < 0) {
			max_scroll = 0;
		}
		if (this->log_scroll_lines > max_scroll) {
			this->log_scroll_lines = max_scroll;
		}
		if (this->log_scroll_lines < 0) {
			this->log_scroll_lines = 0;
		}

		// re-fetch and redraw the log text only when it could have changed: new
		// lines arrived, the scroll position moved, or the frame resized (which
		// changes how many lines fit, e.g. while animating or at its final size)
		unsigned long seq = logcap_get_seq();
		if ((seq != prev_seq) ||
				(this->log_scroll_lines != prev_scroll) ||
				(visible_lines != prev_visible_lines)) {
			logcap_get_range(this->log_full_str, sizeof(this->log_full_str),
					this->log_scroll_lines, visible_lines);
			uv_ui_refresh(&this->log_full);
			prev_seq = seq;
			prev_scroll = this->log_scroll_lines;
			prev_visible_lines = visible_lines;
		}

		uv_rtos_task_delay(STEP_MS);
	}

	// The remote CAN bridge owns a network interface on this machine. It has to
	// go with the window that opened it: an interface left behind advertises a
	// bus that nothing is carrying any more.
	remotecan_stop();

	uv_ui_destroy();
}


/// @brief: Clears the main tab window's content area and fills it with the
/// currently active main tab's content.
static void show_active_maintab(void) {
	uv_uitabwindow_clear(&this->maintabs);

	// the Fleet and Settings tabs keep their widgets only while they are the
	// active main tab; tell them so they do not poll them while they are not part
	// of the display
	fleettab_set_shown(false);
	settingstab_set_shown(false);

	if (this->maintab == MAINTAB_SYSTEM) {
		build_device_tabs();
	}
	else if (this->maintab == MAINTAB_FLEET) {
		fleettab_show(&this->maintabs);
	}
	else {
		settingstab_show(&this->maintabs);
	}

	// uv_uitabwindow_clear() drops the window step callback, so re-register it
	uv_uitabwindow_set_stepcallb(&this->maintabs, &maintab_step, NULL);
	uv_ui_refresh(&this->maintabs);
}


static uv_uiobject_ret_e maintab_step(void *me, const uint16_t step_ms) {
	if (uv_uitabwindow_tab_changed(&this->maintabs)) {
		if (devicetab_is_busy() || settingstab_is_busy()) {
			// an asynchronous device operation owns the device tab's widgets and
			// relies on them staying disabled until it finishes. Leaving the System
			// tab would destroy them, and coming back would re-create them enabled,
			// so keep the user here for the duration. The same goes for the
			// Settings tab's parameter file load, which owns the SDO client: every
			// device operation of the other tabs would fight it.
			uv_uitabwindow_set_tab(&this->maintabs, this->maintab - MAINTAB_FIRST);
		}
		else {
			this->maintab = uv_uitabwindow_get_tab(&this->maintabs) + MAINTAB_FIRST;
			show_active_maintab();
		}
	}

	return UIOBJECT_RETURN_ALIVE;
}


/// @brief: Builds the device tab window into the "System" main tab's content
/// area and shows the device tab that was last active. Called every time that
/// main tab becomes active, since leaving it clears the content area and with it
/// this window.
static void build_device_tabs(void) {
	populate_tab_names();
	uv_uitabwindow_init(&this->tabwindow, this->tab_count, &uv_uistyles[0],
			this->tabwindow_buffer, UV_UIWINDOW_BUFFER_LEN(this->tabwindow_buffer), this->tab_names);
	// keep it transparent so the display background colour shows through instead
	// of the window's opaque (near-black) fill
	uv_uiwindow_set_transparent(&this->tabwindow, true);
	// override the tab window's draw with our own so a status dot (green = online,
	// amber = offline) is drawn before each device tab name. Kept in the app so
	// the HAL tab window stays generic. uv_uitabwindow_clear() preserves whatever
	// draw callback is currently set, so this survives tab rebuilds.
	uv_uiobject_set_draw_callb(&this->tabwindow, &tabwindow_draw);
	// matching custom touch handler: the HAL one measures tab widths without the
	// status-dot space, so its hit regions drift from the drawn tabs. This one
	// mirrors tabwindow_draw's geometry (string width + dot space) so touches land.
	uv_uiobject_set_touch_callb(&this->tabwindow, &tabwindow_touch);

	// fill the main tab's content area
	uv_bounding_box_st cbb = uv_uitabwindow_get_contentbb(&this->maintabs);
	uv_uitabwindow_addxy(&this->maintabs, &this->tabwindow, 0, 0, cbb.w, cbb.h);

	// devices can have come and gone while another main tab was shown
	if (this->device_tab >= this->tab_count) {
		this->device_tab = this->tab_count - 1;
	}
	uv_uitabwindow_set_tab(&this->tabwindow, this->device_tab);
	show_active_tab();
}


/// @brief: Rebuilds the tab name array (and add_tab_index) from the current
/// system state. The tab window keeps a pointer to this->tab_names, so only the
/// contents and the tab count are refreshed here.
static void populate_tab_names(void) {
	system_st *sys = &dev.system;
	uint16_t i = 0;

	strcpy(this->tab_name_buffer[i], "Overview");
	i++;

	for (uint8_t d = 0; d < system_get_dev_count(sys); d++) {
		device_st *device = system_get_dev(sys, d);
		char *buf = this->tab_name_buffer[i];
		size_t bufsz = sizeof(this->tab_name_buffer[i]);
		// a device with no configuration file is named after its node id alone
		// ("Node 0x14"), which tells several of them poorly apart; once such a
		// device has been asked for its own name on the bus (see
		// find_update_device_states()) that name identifies it instead
		const char *devname = ((device->filepath[0] == '\0') &&
				(device->devname[0] != '\0')) ? device->devname : device->name;
		if (device->nodeid != 0) {
			// tab name is "<name>_0x<nodeid>", but the device name may already end
			// with that suffix (devices loaded from a .uvsys keep the renamed
			// package name); strip any such trailing suffix so it is not doubled
			char suffix[16];
			snprintf(suffix, sizeof(suffix), "_0x%x",
					(unsigned int) device->nodeid);
			// base kept short enough that base + suffix always fits *buf*
			char base[96];
			strncpy(base, devname, sizeof(base) - 1);
			base[sizeof(base) - 1] = '\0';
			size_t slen = strlen(suffix);
			size_t blen = strlen(base);
			while ((blen >= slen) && (strcmp(base + blen - slen, suffix) == 0)) {
				base[blen - slen] = '\0';
				blen -= slen;
			}
			snprintf(buf, bufsz, "%s%s", base, suffix);
		}
		else {
			strncpy(buf, devname, bufsz - 1);
			buf[bufsz - 1] = '\0';
		}
		i++;
	}

	if (!system_is_full(sys)) {
		strcpy(this->tab_name_buffer[i], "New device (+)");
		this->add_tab_index = i;
		i++;
	}
	else {
		this->add_tab_index = -1;
	}

	for (uint16_t j = 0; j < i; j++) {
		this->tab_names[j] = this->tab_name_buffer[j];
	}
	this->tab_count = i;
}


/// @brief: Recomputes the tab set after the device count changed and pushes the
/// new tab count to the tab window.
static void rebuild_tabs(void) {
	populate_tab_names();
	uv_uitabwindow_set_tab_count(&this->tabwindow, this->tab_count);
	uv_ui_refresh(&this->tabwindow);
}


/// @brief: Clears the tab content area and fills it with the widgets for the
/// currently active tab.
static void show_active_tab(void) {
	uv_uitabwindow_clear(&this->tabwindow);

	int16_t tab = uv_uitabwindow_get_tab(&this->tabwindow);
	// remember the selection so it can be restored when this window is re-created
	// after a trip to another main tab
	this->device_tab = tab;
	if (tab == 0) {
		devicetab_show_system(&this->tabwindow, &dev.system);
	}
	else if (tab == this->add_tab_index) {
		// transient: the "Add device" tab never shows content, selecting it
		// immediately creates a new device (handled in tabwindow_step)
	}
	else {
		devicetab_show_device(&this->tabwindow,
				system_get_dev(&dev.system, tab - 1));
	}

	// uv_uitabwindow_clear() drops the window step callback, so re-register it
	uv_uitabwindow_set_stepcallb(&this->tabwindow, &tabwindow_step, NULL);
	uv_ui_refresh(&this->tabwindow);
}


// Once the start-up check has found a newer uvcan: says so in the log, in yellow
// so the line stands out from the rest of it, and asks whether to install it.
// The install runs on a task of its own (the download takes a while and logs
// its progress), and how it went is logged when it is done.
//
// Says nothing when "Check updates on start up" was unticked while the check
// was still running: the user has just said they do not want to hear about it.
//
// The question is a modal dialog, and while one is up the main loop does not
// run - nor, with it, the MQTT client. Opened in the middle of the account's
// connect at start-up, it stalled the broker's TLS handshake until the broker
// gave up on it. So the line goes into the log at once, but the dialog waits
// for the connect to settle: up to UPDATE_DIALOG_MAX_WAIT_MS, since a broker
// which never answers keeps the session "connecting" for minutes.
static void update_step(void) {
	static bool noticed;
	static bool asked;
	static uint32_t noticed_tick;
	selfupdate_info_st info;
	bool check_ok = false;
	bool newer = false;
	char check_err[256] = "";
	if (selfupdate_check_poll(&info, &check_ok, &newer,
			check_err, sizeof(check_err))) {
		// how the check went, whichever way it went: a tool which only ever
		// mentions updates when there is one leaves the user wondering whether
		// it looked at all.
		if (!check_ok) {
			printf("Could not check for a newer uvcan: %s\n", check_err);
		}
		else if (!newer) {
			printf("uvcan %s (build %u) is the newest published version.\n",
					selfupdate_this_name(),
					(unsigned int) selfupdate_this_version());
		}
		else if (!credentials_get_check_updates()) {
			// unticked while the check was still running: the user has just
			// said they do not want to hear about it
		}
		else {
			noticed = true;
			noticed_tick = uv_rtos_get_tick_count();
			printf(PRINT_BOLDYELLOW "A newer uvcan is available: %s (build %u); "
					"this is %s (build %u)." PRINT_RESET "\n",
					info.name, (unsigned int) info.version,
					selfupdate_this_name(),
					(unsigned int) selfupdate_this_version());
			if (info.notes[0] != '\0') {
				printf(PRINT_YELLOW "  %s" PRINT_RESET "\n", info.notes);
			}
			else {
			}
			if (!selfupdate_can_apply()) {
				// nothing to install over here, so say how it is done instead
				// of offering to do it (see selfupdate_can_apply())
				printf(PRINT_YELLOW "  Install it by running this in "
						"PowerShell:" PRINT_RESET "\n"
						PRINT_YELLOW "    irm %s/get-uvcan.ps1 | iex"
						PRINT_RESET "\n", SELFUPDATE_URL);
			}
			else {
			}
		}
		fflush(stdout);
	}
	else {
	}

	bool settled = !settingstab_account_is_connecting() &&
			(mqtt_get_state() != MQTT_STATE_CONNECTING);
	bool waited = noticed && (((uv_rtos_get_tick_count() - noticed_tick) *
			UV_RTOS_TICK_PERIOD_MS) >= UPDATE_DIALOG_MAX_WAIT_MS);
	if (noticed && !asked && (settled || waited) && selfupdate_can_apply() &&
			credentials_get_check_updates() && selfupdate_available(&info)) {
		asked = true;
		char msg[512];
		snprintf(msg, sizeof(msg),
				"uvcan %s (build %u) is available. This is %s (build %u).\n\n"
				"Download and install it now? uvcan has to be restarted to use it.",
				info.name, (unsigned int) info.version,
				selfupdate_this_name(), (unsigned int) selfupdate_this_version());
		uv_uiacceptdialog_st dialog = { };
		if (uv_uiacceptdialog_exec(&dialog, msg, "Update", "Not now",
				&uv_uistyles[0]) == UIACCEPTDIALOG_RET_YES) {
			printf("Updating uvcan to %s (build %u)...\n",
					info.name, (unsigned int) info.version);
			if (!selfupdate_apply_async()) {
				printf("The update could not be started.\n");
			}
			else {
			}
		}
		else {
			printf("Update skipped. Install it later with 'uvcan --update'.\n");
		}
		fflush(stdout);
	}
	else {
	}

	bool ok = false;
	char err[256] = "";
	if (selfupdate_apply_poll(&ok, err, sizeof(err))) {
		if (ok && selfupdate_available(&info)) {
			printf(PRINT_BOLDGREEN "Updated to uvcan %s (build %u). "
					"Restart uvcan to use it." PRINT_RESET "\n",
					info.name, (unsigned int) info.version);
		}
		else {
			printf("Updating uvcan failed: %s\n", err);
		}
		fflush(stdout);
	}
	else {
	}
}


// Tells, once at start-up, that the PCAN-USB driver is missing (see
// pcandrv.h), and opens its download page in the web browser when asked to.
// The line goes into the log at once; the dialog waits for the account's
// connect to settle, like update_step()'s, and for the update dialog, so the
// two are not opened on top of each other.
static void pcandrv_step(void) {
	static bool checked;
	static bool missing;
	static bool asked;
	static uint32_t start_tick;
	if (!checked) {
		checked = true;
		start_tick = uv_rtos_get_tick_count();
		missing = pcandrv_missing();
		if (missing) {
			printf(PRINT_BOLDRED "The PEAK PCAN-USB driver is not installed: "
					"uvcan cannot connect to the CAN bus." PRINT_RESET "\n"
					PRINT_YELLOW "  Download it from %s" PRINT_RESET "\n",
					PCANDRV_DOWNLOAD_URL);
			fflush(stdout);
		}
		else {
		}
	}
	else {
	}

	bool settled = !settingstab_account_is_connecting() &&
			(mqtt_get_state() != MQTT_STATE_CONNECTING);
	bool waited = (((uv_rtos_get_tick_count() - start_tick) *
			UV_RTOS_TICK_PERIOD_MS) >= UPDATE_DIALOG_MAX_WAIT_MS);
	if (missing && !asked && (settled || waited)) {
		asked = true;
		uv_uiacceptdialog_st dialog = { };
		if (uv_uiacceptdialog_exec(&dialog,
				"The PEAK PCAN-USB driver is not installed.\n\n"
				"uvcan connects to the CAN bus through a PEAK PCAN-USB adapter, "
				"and its driver has to be installed for that. Download the "
				"driver setup for Windows from PEAK-System's web site, install "
				"it and restart uvcan.",
				"Open download page", "Close",
				&uv_uistyles[0]) == UIACCEPTDIALOG_RET_YES) {
			if (!pcandrv_open_download()) {
				printf("Could not open the web browser. Download the driver "
						"from %s\n", PCANDRV_DOWNLOAD_URL);
				fflush(stdout);
			}
			else {
			}
		}
		else {
		}
	}
	else {
	}
}


static uv_uiobject_ret_e tabwindow_step(void *me, const uint16_t step_ms) {
	if (uv_uitabwindow_tab_changed(&this->tabwindow)) {
		if (uv_uitabwindow_get_tab(&this->tabwindow) == this->add_tab_index &&
				this->add_tab_index >= 0) {
			// the new device takes the slot the "Add device" tab occupied
			int16_t new_tab = this->add_tab_index;
			if (system_add_empty_device(&dev.system) != NULL) {
				rebuild_tabs();
				uv_uitabwindow_set_tab(&this->tabwindow, new_tab);
			}
			show_active_tab();
		}
		else {
			show_active_tab();
		}
	}
	else {
		// nothing changed this cycle. The device tab itself is polled from the
		// uvui_exec() loop, so it keeps running on the other main tabs too.
	}

	return UIOBJECT_RETURN_ALIVE;
}


/// @brief: Maps a device's CAN-bus state onto its status-dot colour.
static color_t dot_color_for_state(dev_state_e state) {
	color_t ret;
	switch (state) {
	case DEV_STATE_OP:
		ret = DOT_COLOR_OP;
		break;
	case DEV_STATE_PREOP:
		ret = DOT_COLOR_PREOP;
		break;
	case DEV_STATE_BOOTUP:
		ret = DOT_COLOR_BOOTUP;
		break;
	case DEV_STATE_OFFLINE:
	default:
		ret = DOT_COLOR_OFFLINE;
		break;
	}
	return ret;
}


/// @brief: Returns true when *device* has no configuration file assigned, so its
/// status dot should be drawn hollow (a ring) rather than filled.
static bool device_dot_hollow(const device_st *device) {
	return device->filepath[0] == '\0';
}


/// @brief: Returns the status-dot colour for tab *tab_i*. Device tabs (indices
/// 1..dev_count) get a colour reflecting the device's CAN-bus state; the
/// "Overview" and "New device" tabs get no dot (returns 0).
static color_t tab_dot_color(void *me, uint16_t tab_i) {
	color_t ret = 0;
	if ((tab_i >= 1) && (tab_i <= system_get_dev_count(&dev.system))) {
		device_st *device = system_get_dev(&dev.system, tab_i - 1);
		ret = dot_color_for_state(device->state);
	}
	return ret;
}


/// @brief: Touch callback for the (always-visible) log window. While minimized, a
/// tap anywhere on the frame opens the full log view; when expanded, touches fall
/// through to the children (the Close button) and the window base class.
static void log_window_touch(void *me, uv_touch_st *touch) {
	if (!this->log_expanded && (touch->action == TOUCH_CLICKED)) {
		log_line_clicked = true;
		touch->action = TOUCH_NONE;
	}
	// propagate to children (Close button) and window scroll handling
	_uv_uiwindow_touch(me, touch);
}


/// @brief: Horizontal space reserved at the left of a tab for its status dot,
/// or 0 when the tab has none.
static int16_t tab_dot_space(uint16_t tab_i) {
	return (tab_dot_color(NULL, tab_i) != 0) ? TAB_DOT_SPACE : 0;
}


/// @brief: Draws tab *tab_i*'s status dot (if any) at the given tab origin. When
/// the device has no configuration file the dot is drawn hollow: a smaller dot in
/// the tab background colour *bg* is painted on top to leave only a ring.
static void draw_tab_dot(uint16_t tab_i, int16_t tab_x, int16_t tab_y, color_t bg) {
	color_t c = tab_dot_color(NULL, tab_i);
	if (c != 0) {
		int16_t cx = tab_x + TAB_DOT_PAD + TAB_DOT_DIAMETER / 2;
		int16_t cy = tab_y + CONFIG_UI_TABWINDOW_HEADER_HEIGHT / 2;
		uv_ui_draw_point(cx, cy, c, TAB_DOT_DIAMETER);
		if (device_dot_hollow(system_get_dev(&dev.system, tab_i - 1))) {
			uv_ui_draw_point(cx, cy, bg, TAB_DOT_DIAMETER / 2);
		}
	}
}


/// @brief: Full drawn width of tab *i* (its name plus padding and status-dot
/// space), clamped to the minimum header width. Uses *name* for measurement.
static int16_t tab_width_of(uv_uitabwindow_st *tabwin, int16_t i, const char *name) {
	int16_t dot_w = tab_dot_space((uint16_t) i);
	int16_t w = uv_ui_get_string_width((char*) name, tabwin->font) + 10 + dot_w;
	if (w < CONFIG_UI_TABWINDOW_HEADER_MIN_WIDTH) {
		w = CONFIG_UI_TABWINDOW_HEADER_MIN_WIDTH;
	}
	return w;
}


/// @brief: Copies *name* into *out*, shortened with a trailing "..." so it fits
/// within *max_w* pixels. An empty/zero budget yields just "...".
static void shorten_to_width(const char *name, int16_t max_w, uv_font_st *font,
		char *out, size_t outlen) {
	if (uv_ui_get_string_width((char*) name, font) <= max_w) {
		strncpy(out, name, outlen - 1);
		out[outlen - 1] = '\0';
		return;
	}
	int16_t ell_w = uv_ui_get_string_width("...", font);
	char tmp[128] = { };
	size_t fit = 0;
	for (size_t k = 0; (k < strlen(name)) && (k < sizeof(tmp) - 1); k++) {
		tmp[k] = name[k];
		tmp[k + 1] = '\0';
		if ((uv_ui_get_string_width(tmp, font) + ell_w) > max_w) {
			break;
		}
		fit = k + 1;
	}
	if (fit > outlen - 4) {
		fit = outlen - 4;
	}
	memcpy(out, name, fit);
	out[fit] = '\0';
	strncat(out, "...", outlen - strlen(out) - 1);
}


/// @brief: Fills tab_display_buffer with the names to draw: the full names when
/// they all fit, otherwise the full names for the Overview tab (0), the active tab
/// and the "Add device" tab, and shortened "start..." names for the rest, so the
/// whole row fits the window width. Called by both the draw and touch handlers so
/// their tab geometry stays identical.
static void compute_tab_display(uv_uitabwindow_st *tabwin, int16_t active) {
	uint16_t count = uv_uitabwindow_get_tab_count(tabwin);
	int16_t avail = uv_uibb(tabwin)->width;

	int16_t total = 0;
	for (int16_t i = 0; i < count; i++) {
		total += tab_width_of(tabwin, i, this->tab_names[i]);
	}

	if (total <= avail) {
		for (int16_t i = 0; i < count; i++) {
			strncpy(this->tab_display_buffer[i], this->tab_names[i],
					sizeof(this->tab_display_buffer[i]) - 1);
			this->tab_display_buffer[i][sizeof(this->tab_display_buffer[i]) - 1] =
					'\0';
		}
		return;
	}

	// overflow: keep Overview, the active tab and the add tab full; shrink the rest
	int16_t fixed = 0;
	int16_t truncatable = 0;
	for (int16_t i = 0; i < count; i++) {
		if ((i == 0) || (i == active) || (i == this->add_tab_index)) {
			fixed += tab_width_of(tabwin, i, this->tab_names[i]);
		}
		else {
			truncatable++;
		}
	}
	int16_t per = (truncatable > 0) ? ((avail - fixed) / truncatable) : 0;
	if (per < CONFIG_UI_TABWINDOW_HEADER_MIN_WIDTH) {
		per = CONFIG_UI_TABWINDOW_HEADER_MIN_WIDTH;
	}

	for (int16_t i = 0; i < count; i++) {
		if ((i == 0) || (i == active) || (i == this->add_tab_index)) {
			strncpy(this->tab_display_buffer[i], this->tab_names[i],
					sizeof(this->tab_display_buffer[i]) - 1);
			this->tab_display_buffer[i][sizeof(this->tab_display_buffer[i]) - 1] =
					'\0';
		}
		else {
			int16_t dot_w = tab_dot_space((uint16_t) i);
			int16_t text_budget = per - 10 - dot_w;
			shorten_to_width(this->tab_names[i], text_budget, tabwin->font,
					this->tab_display_buffer[i],
					sizeof(this->tab_display_buffer[i]));
		}
	}
}


/// @brief: Custom tab-window draw callback. Mirrors the HAL tab window's header
/// drawing (so the look is unchanged) but reserves room for and draws a status
/// dot before each device tab name. Uses only public HAL drawing primitives, so
/// the HAL tab window itself stays generic.
static void tabwindow_draw(void *me, const uv_bounding_box_st *pbb) {
	uv_uitabwindow_st *tabwin = me;
	color_t bg = ((uv_uiwindow_st*) me)->bg_c;
	uv_font_st *font = tabwin->font;
	color_t text_c = tabwin->text_c;
	uint16_t count = uv_uitabwindow_get_tab_count(me);
	uint16_t active = uv_uitabwindow_get_tab(me);

	// super draw function: window background
	uv_uiwindow_draw(me, pbb);

	// compute the (possibly shortened) names that actually fit the header row
	compute_tab_display(me, active);

	int16_t thisx = uv_ui_get_xglobal(me);
	int16_t x = thisx;
	int16_t y = uv_ui_get_yglobal(me);
	int16_t active_tab_x = 0;
	int16_t active_tab_w = 0;

	for (int16_t i = 0; i < count; i++) {
		char *name = this->tab_display_buffer[i];
		int16_t dot_w = tab_dot_space((uint16_t) i);
		int16_t tab_w = tab_width_of(me, i, name);
		if (active != i) {
			uv_ui_draw_shadowrrect(x, y, tab_w, CONFIG_UI_TABWINDOW_HEADER_HEIGHT,
					CONFIG_UI_RADIUS, bg,
					uv_uic_brighten(bg, 80), uv_uic_brighten(bg, -80));
			draw_tab_dot((uint16_t) i, x, y, bg);
			uv_ui_draw_string(name, font, x + 4 + dot_w,
					y + CONFIG_UI_TABWINDOW_HEADER_HEIGHT / 2, ALIGN_CENTER_LEFT,
					text_c);
		}
		else {
			active_tab_x = x;
			active_tab_w = tab_w;
		}
		x += tab_w;
	}
	// horizontal separator line under the tabs
	uv_ui_draw_line(thisx, y + CONFIG_UI_TABWINDOW_HEADER_HEIGHT - 1,
			thisx + uv_uibb(me)->width, y + CONFIG_UI_TABWINDOW_HEADER_HEIGHT - 1, 1,
			C(0xFFFFFFFF));
	// active tab, drawn on top
	uv_ui_draw_shadowrrect(active_tab_x, y, active_tab_w,
			CONFIG_UI_TABWINDOW_HEADER_HEIGHT, CONFIG_UI_RADIUS,
			uv_uic_brighten(bg, 20), C(0xFFFFFFFF), C(0xFFFFFFFF));
	// the active tab background is brightened, so the hollow inner must match it
	draw_tab_dot(active, active_tab_x, y, uv_uic_brighten(bg, 20));
	uv_ui_draw_string(this->tab_display_buffer[active], font,
			active_tab_x + 5 + tab_dot_space(active),
			y + CONFIG_UI_TABWINDOW_HEADER_HEIGHT / 2, ALIGN_CENTER_LEFT, text_c);

	_uv_uiwindow_draw_children(me, pbb);

	// scroll bars on top of the children, when the tab content overflows
	uv_uiwindow_draw_scrollbars(me, pbb);
}


/// @brief: Custom tab-window touch handler. The HAL's own handler measures each
/// tab as string-width + 10, but tabwindow_draw also reserves the status-dot
/// space, so the HAL hit regions drift left of the drawn tabs (more so for each
/// following tab). This mirrors the draw geometry exactly so a tap selects the
/// tab under the finger, then defers child/scroll handling to the window base.
static void tabwindow_touch(void *me, uv_touch_st *touch) {
	uv_uitabwindow_st *tabwin = me;
	if ((touch->action == TOUCH_CLICKED) &&
			(touch->y <= CONFIG_UI_TABWINDOW_HEADER_HEIGHT)) {
		// match the draw geometry exactly, including any name shortening
		compute_tab_display(tabwin, uv_uitabwindow_get_tab(tabwin));
		int16_t total_w = 0;
		for (int16_t i = 0; i < tabwin->tab_count; i++) {
			int16_t tab_w = tab_width_of(tabwin, i, this->tab_display_buffer[i]);
			if (touch->x < total_w + tab_w) {
				tabwin->active_tab = i;
				tabwin->tab_changed = true;
				uv_ui_refresh(tabwin);
				touch->action = TOUCH_NONE;
				break;
			}
			total_w += tab_w;
		}
	}
	// defer child propagation and scroll handling to the window base class
	_uv_uiwindow_touch(tabwin, touch);
}



uint16_t uvui_wrap_text(const char *src, ui_font_st *font, int16_t width,
		char *dst, uint16_t dst_len) {
	uint16_t lines = 1;
	uint16_t len = 0;
	// where the line being filled starts in *dst*
	uint16_t line_start = 0;
	uint16_t i = 0;

	dst[0] = '\0';
	while ((src[i] != '\0') && ((len + 1) < dst_len)) {
		if (src[i] == '\n') {
			// a line break of the source text starts a new line as it is
			dst[len] = '\n';
			len++;
			i++;
			line_start = len;
			lines++;
		}
		else if ((src[i] == ' ') || (src[i] == '\t')) {
			// a run of blanks between two words becomes the single space written
			// below, or the line break that replaces it
			i++;
		}
		else {
			// the word, and the space joining it to what is already on the line
			uint16_t word_start = len;
			if ((len > line_start) && ((len + 1) < dst_len)) {
				dst[len] = ' ';
				len++;
			}
			else {
			}
			while ((src[i] != '\0') && (src[i] != ' ') && (src[i] != '\t') &&
					(src[i] != '\n') && ((len + 1) < dst_len)) {
				dst[len] = src[i];
				len++;
				i++;
			}
			dst[len] = '\0';
			// measured only once the whole word is there: a word that no longer
			// fits moves down as a whole, and the space in front of it is what
			// becomes the break
			if ((word_start > line_start) &&
					(uv_ui_get_string_width(&dst[line_start], font) > width)) {
				dst[word_start] = '\n';
				line_start = word_start + 1;
				lines++;
			}
			else {
			}
		}
	}
	dst[len] = '\0';

	return lines;
}


#endif
