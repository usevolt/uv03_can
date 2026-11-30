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


#ifndef UI_UVUI_H_
#define UI_UVUI_H_


#include <uv_hal_config.h>

#if CONFIG_UI

#include <uv_ui.h>

/// @brief: Opens uvcan's main graphical display and blocks until the window is
/// closed.
///
/// The display is a tab window with three tabs: "System", "Fleet" and "Settings"
/// (the account the file server and the fleet broker are used with). The
/// "System" tab holds a nested tab window whose first tab is "Overview" (the
/// system configuration and simulator panels) and whose
/// remaining tabs are one per device in the current system (see system.h). When
/// the system holds fewer than SYSTEM_DEV_MAX_COUNT devices, a final "Add device"
/// tab is shown; selecting it appends a new, empty device and opens its tab.
///
/// This is intended to be run after the HAL configuration window
/// (uv_ui_confwindow_exec()) has closed.
void uvui_exec(void);


/// @brief: Sets the title shown on the full log view's frame. Pass NULL to reset
/// it to the default "Log". Used to describe an ongoing activity (e.g. system
/// configuration saving progress) so the log is easier to follow. Safe to call
/// from a worker task; the change is picked up by the UI loop.
void uvui_set_log_title(const char *title);

/// @brief: Resets the log view's frame title back to the default "Log".
void uvui_reset_log_title(void);


/// @brief: The image on every "Remove" button, decoded from the PNG embedded in
/// the binary on the first call.
///
/// It lives here rather than in either tab because both the System tab's device
/// tabs and the Fleet tab's device tabs carry that button, and the byte array is
/// a definition: the generated header can only be included once in the whole
/// program.
uv_uimedia_st *uvui_get_remove_media(void);


/// @brief: Returns true while the bottom log view is expanded to full screen.
/// Used by front-most views (e.g. the device terminal) to yield keyboard focus to
/// the log view's own command line while it covers them.
bool uvui_log_is_expanded(void);


/// @brief: Breaks *src* into lines that fit *width* pixels, writing them into
/// *dst* separated by newlines, which a label draws as lines of its own. The
/// line breaks already in *src* are kept, so paragraphs stay apart.
///
/// Words are kept whole; one that is wider than the column all by itself is left
/// to overflow rather than cut in half.
///
/// @return: the number of lines written.
uint16_t uvui_wrap_text(const char *src, ui_font_st *font, int16_t width,
		char *dst, uint16_t dst_len);

#endif

#endif /* UI_UVUI_H_ */
