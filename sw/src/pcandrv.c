/*
 * This file is part of the uvcan distribution (www.usevolt.fi).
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

#include "pcandrv.h"
#include <stdio.h>
#if CONFIG_TARGET_WIN
#include <windows.h>
#include <shellapi.h>
#endif


bool pcandrv_missing(void) {
	bool ret = false;
#if CONFIG_TARGET_WIN
	// PEAK's driver setup installs one driver, PCAN_USB.SYS, for the whole
	// PCAN-USB family. uvcan.exe is a 64-bit program, so the system directory
	// is not redirected and this is the driver directory the system loads from.
	char path[MAX_PATH];
	UINT n = GetSystemDirectoryA(path, sizeof(path));
	if ((n > 0) && (n < sizeof(path))) {
		snprintf(path + n, sizeof(path) - n, "\\drivers\\pcan_usb.sys");
		ret = (GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES);
	}
	else {
		// cannot tell: say nothing rather than send the user after a driver
		// which may well be there
	}
#endif
	return ret;
}


bool pcandrv_open_download(void) {
	bool ret = false;
#if CONFIG_TARGET_WIN
	// ShellExecute returns a value above 32 on success
	ret = ((INT_PTR) ShellExecuteA(NULL, "open", PCANDRV_DOWNLOAD_URL,
			NULL, NULL, SW_SHOWNORMAL) > 32);
#endif
	return ret;
}
