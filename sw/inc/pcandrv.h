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
#ifndef UVCAN_PCANDRV_H_
#define UVCAN_PCANDRV_H_

#include <stdbool.h>


/// @file: The PEAK PCAN-USB device driver, which the Windows build talks to the
/// CAN bus through. uvcan ships PCANBasic.dll, the API library, but not the
/// driver under it: without the driver the DLL loads and every connect fails.
/// On other platforms there is nothing to check and nothing is missing.


/// @brief: Where PEAK's driver setup for Windows is downloaded from
#define PCANDRV_DOWNLOAD_URL	\
	"https://www.peak-system.com/support/downloads/drivers/driver-packages/"


/// @brief: True when this is the Windows build and the PCAN-USB driver
/// (PCAN_USB.SYS in the system's driver directory) is not installed.
bool pcandrv_missing(void);


/// @brief: Opens PCANDRV_DOWNLOAD_URL in the default web browser.
/// Returns false when it could not be opened.
bool pcandrv_open_download(void);


#endif /* UVCAN_PCANDRV_H_ */
