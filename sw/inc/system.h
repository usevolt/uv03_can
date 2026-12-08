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


#ifndef SYSTEM_H_
#define SYSTEM_H_


#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>


/// @brief: Maximum number of devices a single system can hold. This is also
/// the maximum number of device tabs shown in the UI.
#define SYSTEM_DEV_MAX_COUNT		20


/// @brief: Connection state of a device on the CAN bus. The non-OFFLINE values
/// mirror the device's CANopen NMT state, as read from its heartbeat. They are
/// ordered by "liveness" so a simple comparison (state != DEV_STATE_OFFLINE)
/// tells whether the device is reachable on the bus.
typedef enum {
	/// @brief: The device has not (yet) been seen on the CAN bus. This is the
	/// default for devices added from a configuration file (--dev / --sys).
	DEV_STATE_OFFLINE = 0,
	/// @brief: The device is sending a BOOT_UP heartbeat (NMT boot-up): it has
	/// appeared on the bus but is not yet pre-operational.
	DEV_STATE_BOOTUP,
	/// @brief: The device is sending a PRE-OPERATIONAL (or STOPPED) heartbeat: it
	/// is on the bus and answers SDO requests, but does not exchange PDOs.
	DEV_STATE_PREOP,
	/// @brief: The device is sending an OPERATIONAL heartbeat: fully running.
	DEV_STATE_OP,
} dev_state_e;


/// @brief: A single device belonging to a system. A device is described by
/// a configuration file given on the command line with --device, or created
/// empty from the UI's "Add device" tab.
typedef struct {
	/// @brief: Path to the device configuration file. Empty string when the
	/// device was created from the UI and has not been saved yet.
	char filepath[1024];
	/// @brief: Device name derived from the configuration file name. Used as the
	/// tab title when the DATABASE does not provide a DEV_NAME default.
	char name[128];
	/// @brief: The device's friendly name, read from the DATABASE's DEV_NAME
	/// object default value (with defines resolved). Empty when not available.
	char devname[64];
	/// @brief: The device's CANopen node id. Either given explicitly when the
	/// device was added, or read from the configuration file's DATABASE.
	uint8_t nodeid;
	/// @brief: The default node id defined in the configuration file's DATABASE.
	/// Shown as "Default Node-ID" in the device tab. Unlike *nodeid* this is never
	/// overwritten by the device's live node id, so it always reflects the file.
	/// 0 when unknown (no file, or the database defines none).
	uint8_t default_nodeid;
	/// @brief: The CAN object dictionary revision number (CAN IF VERSION), read
	/// from the configuration file's DATABASE. 0 when unknown.
	uint32_t revision;
	/// @brief: The device's own CAN IF VERSION, read from the CAN IF VERSION
	/// object on the device over the bus. 0 when unknown (e.g. offline). Compared
	/// against *revision* to detect a configuration/firmware mismatch.
	uint32_t dev_revision;
	/// @brief: Object dictionary location and size of the device's CAN IF VERSION
	/// object, captured from the configuration file's DATABASE so *dev_revision*
	/// can be read over the bus. *if_version_mindex* is 0 when the database has no
	/// such object.
	uint16_t if_version_mindex;
	uint8_t if_version_sindex;
	uint8_t if_version_size;
	/// @brief: Firmware software version string from the .uvdev package manifest's
	/// VERSION field. Empty when not available. Shown next to the device's own
	/// software version so the two can be compared.
	char conf_version[64];
	/// @brief: CANopen vendor id, read from the DATABASE. 0 when unknown.
	uint32_t vendor_id;
	/// @brief: CANopen product code, read from the DATABASE. 0 when unknown.
	uint32_t product_code;
	/// @brief: Device software version, read from the device's Identity object
	/// (0x1018 sub 3, "Revision number") over the CAN bus while it is online.
	/// 0 when unknown (e.g. the device has never been seen on the bus).
	uint32_t sw_version;
	/// @brief: Latches that a software-version read has been attempted while the
	/// device is online, so a read that returns nothing (e.g. a device whose
	/// Identity object does not answer with a plain 4-byte value) is not retried
	/// every cycle. Cleared when the device leaves OP/PRE-OP so a fresh read is
	/// taken after a reboot/reconnect.
	bool sw_version_tried;
	/// @brief: Latches that the device name has been read off the bus (see
	/// *devname*), so a device that does not answer the DEVNAME object is not
	/// asked again every cycle. Cleared when the device leaves OP/PRE-OP so a
	/// fresh read is taken after a reboot/reconnect.
	bool devname_tried;
	/// @brief: Whether (and how) the device is currently seen on the CAN bus.
	/// Devices added from a file start OFFLINE; --find and the --ui monitor set it
	/// to the device's live NMT state (BOOTUP / PREOP / OP).
	dev_state_e state;
	/// @brief: True once a configuration file has been parsed into this device.
	bool loaded;
	/// @brief: True when the device's .uvdev package bundles a media directory
	/// (the MEDIA manifest entry). Lets the device tab offer "Load media files".
	bool has_media;
	/// @brief: True when the device's .uvdev package bundles ESP32 module
	/// firmware (the ESP32 manifest entry). Lets the device tab offer "Flash
	/// ESP32 firmware".
	bool has_esp32;
	/// @brief: True when the device was discovered on the bus but is not a Usevolt
	/// device (its Identity vendor id differs from Usevolt's). Such devices have no
	/// configuration package: the UI shows only their CAN-bus identity.
	bool thirdparty;
	/// @brief: Path to a saved parameter file (.json) for this device, set when the
	/// device was loaded from a .uvsys system package that bundled one (the PARAM
	/// entry, extracted into the package's temp dir). Empty otherwise. Used to
	/// offer loading those parameters onto the device once it is online.
	char param_file[1024];
	/// @brief: True when the system file loaded last holds this device, whether it
	/// added the device or was attached to one already in the system.
	bool in_sysfile;
} device_st;


/// @brief: Size of a system file's DATE string ("2026-11-02 14:03:12").
#define SYSTEM_DATE_LEN			32


/// @brief: One device package bundled in the system file loaded last, as it
/// was in the file. Kept apart from the system's devices, which can be added
/// to and removed afterwards.
typedef struct {
	/// @brief: The .uvdev package's file name inside the system file.
	char uvdev[128];
	/// @brief: The device's friendly name (DEV_NAME), empty when not known.
	char devname[64];
	/// @brief: The node id the device was given in the system file.
	uint8_t nodeid;
	/// @brief: The firmware version from the package manifest's VERSION.
	char version[64];
} sysfile_dev_st;


/// @brief: A system groups together up to SYSTEM_DEV_MAX_COUNT devices that
/// share a CAN bus. The system itself is described by a configuration file
/// given on the command line with --system.
typedef struct {
	/// @brief: Path to the system configuration file. Empty string when no
	/// --system file was given.
	char filepath[1024];
	/// @brief: Human readable system name, shown on the "System" tab.
	char name[128];
	/// @brief: True once a system configuration file has been parsed.
	bool loaded;
	/// @brief: The directory the system file loaded last was extracted into.
	/// Holds the package's files for as long as uvcan runs (the joystick
	/// configuration is written back into the package from here). Empty when
	/// no system file was loaded.
	char extract_dir[1024];
	/// @brief: The DATE the system file loaded last was saved on, in the local
	/// time of the computer which saved it. Empty when no system file was
	/// loaded or the file has no DATE (saved by an older uvcan).
	char date[SYSTEM_DATE_LEN];
	/// @brief: The device packages the system file loaded last bundled.
	sysfile_dev_st sysfile_devs[SYSTEM_DEV_MAX_COUNT];
	uint8_t sysfile_dev_count;

	device_st devs[SYSTEM_DEV_MAX_COUNT];
	uint8_t dev_count;
	/// @brief: Index of the device added last with --dev, plus one; 0 when no
	/// device file has been given on the command line yet. A node id given after
	/// a --dev (with -n / --forcenodeid) is assigned to that device, which makes
	/// '--dev file.uvdev -n 0x14' equivalent to '--dev file.uvdev:0x14'.
	uint8_t last_cmdline_dev;

	/// @brief: True when a node id was selected on the command line with
	/// *nodeid* / *forcenodeid*, or with a load command's '<file>:<nodeid>'
	/// suffix, i.e. from outside the file being loaded.
	bool forced_nodeid_set;
	/// @brief: The node id which was selected that way.
	uint8_t forced_nodeid;
	/// @brief: True when the selection came from *forcenodeid* (or from a
	/// '<file>:<nodeid>' suffix) rather than from *nodeid*: the node id then
	/// overrides the one a device package or a system file carries, and
	/// *loadparam* is in addition allowed to write the node id found in the
	/// parameter file to the selected device.
	bool forcenodeid;
} system_st;


/// @brief: The node id selection in effect at one point of the command line: the
/// node id of every device loaded so far, plus the node id selected with
/// *nodeid* / *forcenodeid*. Captured with system_nodeids_save().
typedef struct {
	uint8_t nodeids[SYSTEM_DEV_MAX_COUNT];
	uint8_t count;
	uint8_t db_nodeid;
	bool db_nodeid_set;
	bool db_nodeid_forced;
	bool forced_nodeid_set;
	uint8_t forced_nodeid;
	bool forcenodeid;
} system_nodeids_st;


/// @brief: Captures the node id selection currently in effect.
///
/// The commands' callbacks all run while the command line is parsed, but the work
/// itself runs later, from the tasks they register. A command therefore has to
/// remember the node ids that were selected where it stands on the command line;
/// otherwise a later *nodeid* would silently move its target, and
/// '--dev d.uvdev -n 0x7f --loadbin -n 0xd --loadmedia' would flash the firmware
/// to node 0xd instead of the bootloader's 0x7f.
void system_nodeids_save(system_st *this, system_nodeids_st *dest);

/// @brief: Puts back a node id selection captured with system_nodeids_save().
/// Devices added after the capture keep their own node ids.
void system_nodeids_restore(system_st *this, const system_nodeids_st *src);

/// @brief: Gives the devices in the index range [start, end) the node id forced
/// on the command line with *forcenodeid* (or with a load command's
/// '<file>:<nodeid>' suffix), so that the forced node id wins over the one the
/// device's package or the system file carries.
///
/// A single node id can only name a single device, so a range holding more than
/// one device is left untouched and the user is told that the forced node id is
/// ignored -- otherwise every device of a system would be written to that one
/// node id. Does nothing when no node id was forced.
///
/// With *sysfile_only* only the range's devices which the system file loaded
/// last holds (see device_st.in_sysfile) are considered.
void system_apply_forced_nodeid(system_st *this, uint8_t start, uint8_t end,
		bool sysfile_only);

/// @brief: Drops the node id selected on the command line, so that nothing
/// after this point is addressed with it. Called when the UI takes over: a
/// *nodeid* / *forcenodeid* selection belongs to the commands which follow it
/// on the command line, while in the UI every device is addressed by its own
/// node id.
void system_clear_forced_nodeid(system_st *this);


/// @brief: Resets the system to an empty, unconfigured state.
void system_reset(system_st *this);

/// @brief: Installs temporary-directory cleanup. Call once at startup. Registers
/// an atexit handler that removes this run's temporary directories on a clean
/// exit, and sweeps stale ones left behind by earlier runs that crashed or were
/// killed (which bypass the atexit handler).
void system_init_tmp_cleanup(void);

/// @brief: Remembers the working directory uvcan was started in. Call once at
/// startup, before anything changes the working directory.
void system_save_start_dir(void);

/// @brief: The working directory uvcan was started in (see
/// system_save_start_dir()); an empty string if it could not be read.
const char *system_get_start_dir(void);

/// @brief: Sets the directory the UI's file dialogs open in, as
/// uv_uifiledialog_set_default_dir() does, and remembers it so that a dialog
/// which opens somewhere else can put it back with system_get_dialog_dir().
void system_set_dialog_dir(const char *path);

/// @brief: The path last given to system_set_dialog_dir(), empty when none.
const char *system_get_dialog_dir(void);

/// @brief: Removes every temporary directory created during this run.
/// Same work as the registered atexit handler, but callable directly from a
/// signal handler (the HAL's SIGINT handler _exit()s and so skips atexit).
/// Idempotent: a second call has nothing left to remove.
void system_remove_tmpdirs(void);

/// @brief: Creates a temporary directory named after *prefix* (see
/// archive_mktempdir()) and tracks it, so that it is removed with the rest of
/// this run's temporary directories -- at exit, and from the Ctrl-C handler via
/// system_remove_tmpdirs(). Returns true and writes the path into *dest* on
/// success.
///
/// For files that are only wanted for as long as this run lasts. The .uvsys and
/// .uvdev extraction directories are tracked the same way.
bool system_mktempdir(const char *prefix, char *dest, size_t dest_len);

/// @brief: Loads a system configuration file.
///
/// The devices of the file are added to the ones already in the system. A device
/// whose node id is already in the system (e.g. found on the bus) is not added
/// again: the existing one takes the file's package and parameters instead. The
/// devices the file holds are marked with device_st.in_sysfile.
bool system_set_file(system_st *this, const char *filepath);

/// @brief: Appends a device described by *filepath* to the system.
///
/// *nodeid* sets the device's CANopen node id; pass 0 to read it from the
/// configuration file's DATABASE instead. The DATABASE is also consulted for the
/// CAN revision number. Returns false if the system already holds
/// SYSTEM_DEV_MAX_COUNT devices.
bool system_add_device(system_st *this, const char *filepath, uint8_t nodeid);

/// @brief: Returns the first device with the node id *nodeid*, or NULL when there
/// is none. Node id 0 (unknown) matches no device.
device_st *system_find_device(system_st *this, uint8_t nodeid);

/// @brief: Appends an empty (unconfigured) device, e.g. one created from the
/// UI's "Add device" tab. Returns a pointer to the new device, or NULL if the
/// system is already full.
device_st *system_add_empty_device(system_st *this);

/// @brief: Adds a device discovered on the CAN bus (e.g. by the --find command
/// or the UI's "Search devices" button). The device has no configuration file
/// yet (its path is left empty); only its node id, vendor id and product code
/// are known. Returns a pointer to the new device, or NULL if the system is
/// already full.
device_st *system_add_found_device(system_st *this, uint8_t nodeid,
		uint32_t vendor_id, uint32_t product_code);

/// @brief: Removes all devices from the system, leaving any loaded system-file
/// information intact.
void system_clear_devices(system_st *this);

/// @brief: Removes *device* from the system, shifting the remaining devices
/// down to keep the list contiguous. Returns true if the device was found and
/// removed. Used by the UI's per-device "Remove" button.
bool system_remove_device(system_st *this, device_st *device);

/// @brief: Assigns (or replaces) the configuration file of an already existing
/// device, deriving its name from the path. Used by the UI's file picker.
///
/// STUB: the file contents are not parsed yet, see system_set_file().
void system_set_device_file(device_st *device, const char *filepath);

/// @brief: Reads the default node id defined in the DATABASE of the configuration
/// package at *filepath*, without assigning the file to any device. Lets the UI
/// tell the user which node id a device will boot with before the package is
/// flashed onto it. Returns 0 when the file cannot be read or defines no node id.
uint8_t system_read_file_nodeid(const char *filepath);

/// @brief: One device's saved parameters in a .uvsys system file, as listed by
/// system_read_sysfile_params().
typedef struct {
	/// @brief: The device's .uvdev package file name inside the system file.
	char uvdev[128];
	/// @brief: The node id the device was given in the system file.
	uint8_t nodeid;
	/// @brief: The parameter file's name inside the system file.
	char param_name[128];
	/// @brief: The extracted parameter file, ready to be loaded.
	char param_file[1024];
} sysfile_param_st;

/// @brief: Lists the parameter files bundled in the .uvsys system file at
/// *filepath*, without loading the system: the package is extracted into a
/// temporary directory of its own and an entry is written into *dest* for each
/// of its devices which was saved with parameters, at most *max_count* of them.
///
/// The extracted files stay until the next call (which removes them) or until
/// uvcan exits. Returns the number of entries; 0 when the file cannot be
/// read (the reason is printed) or holds no parameters.
uint8_t system_read_sysfile_params(const char *filepath,
		sysfile_param_st *dest, uint8_t max_count);

/// @brief: Loads the database of *device*'s .uvdev package into dev.db, the
/// way the device's identification is read when it is added. Returns false when
/// the device has no package or its database could not be read. On success the
/// caller reads what it needs from dev.db and then calls db_deinit().
bool system_load_device_database(const device_st *device);

/// @brief: Assigns *nodeid* to the device added last with --dev, i.e. the one a
/// node id given after it on the command line refers to. Returns that device, or
/// NULL when no device file has been given on the command line.
device_st *system_set_cmdline_dev_nodeid(system_st *this, uint8_t nodeid);

/// @brief: Returns true once a system configuration (.uvsys) file has been
/// loaded. The system file brings the system's own devices; individual --dev
/// files can still be added on top of them.
static inline bool system_is_sysfile_loaded(system_st *this) {
	return this->loaded;
}

static inline uint8_t system_get_dev_count(system_st *this) {
	return this->dev_count;
}

/// @brief: Returns the device at *index*, or NULL if out of range.
static inline device_st *system_get_dev(system_st *this, uint8_t index) {
	return (index < this->dev_count) ? &this->devs[index] : NULL;
}

/// @brief: True when *device* is (still) one of this system's devices. Used by
/// callers that hold a device pointer across something long-running - a device
/// removed meanwhile leaves them with a pointer to a slot that is no longer in
/// use, or to another device altogether.
static inline bool system_holds_device(system_st *this,
		const device_st *device) {
	return (device != NULL) &&
			(device >= this->devs) &&
			(device < &this->devs[this->dev_count]);
}

/// @brief: Returns true when no more devices can be added.
static inline bool system_is_full(system_st *this) {
	return this->dev_count >= SYSTEM_DEV_MAX_COUNT;
}

/// @brief: --system command callback. Sets the active system configuration file.
bool cmd_system(const char *arg);

/// @brief: --device command callback. Adds a device configuration file.
bool cmd_device(const char *arg);


/// @brief: Returns true when *path* ends (case-insensitively) with *suffix*.
/// Both NULL-safe (returns false when either is NULL).
bool path_ends_with(const char *path, const char *suffix);

/// @brief: True when *path* names a .uvdev device package.
static inline bool path_is_uvdev(const char *path) {
	return path_ends_with(path, ".uvdev");
}

/// @brief: True when *path* names a .uvsys system package.
static inline bool path_is_uvsys(const char *path) {
	return path_ends_with(path, ".uvsys");
}

/// @brief: Splits a command-line file argument of the form '<path>:<nodeid>'
/// into its file path and node id, the way --dev takes its device file. The
/// ':<nodeid>' suffix is optional: when it is absent, or when the part after
/// the last colon is not a number (e.g. a Windows drive letter), *nodeid_out*
/// is set to 0, meaning "no node id was given". Returns false when a node id is
/// present but outside the valid CANopen range (1..127), in which case the
/// argument should be rejected.
bool cmdline_parse_nodeid_arg(const char *arg, char *path, size_t path_len,
		uint8_t *nodeid_out);

/// @brief: Resolves the effective file argument for the optional-argument load
/// commands (--loadbin / --loadmedia / --loadparam). *stored* is the argument
/// attached to the option (an empty string when the option was given no =value).
/// When *stored* is empty this falls back to the first non-option token on the
/// command line, so the historical space-separated form (e.g. "--loadbin fw.bin")
/// keeps working. Returns NULL when no file was given at all, meaning the command
/// should operate on the devices already loaded with --dev / --sys.
///
/// Must be called once the scheduler is running (i.e. from a task), since the
/// non-option arguments are only known after the option parsing loop finishes.
const char *cmdline_load_arg(const char *stored);

/// @brief: Resolves the effective file argument of a load command with
/// cmdline_load_arg() and splits off its optional ':<nodeid>' suffix, which the
/// load commands take the same way --dev takes its device file. When a node id
/// is present it is selected exactly as the *forcenodeid* command would, so
/// '--loadparam params.json:0xd' does what '--forcenodeid 0xd --loadparam
/// params.json' does.
///
/// *path* receives the file path with the suffix removed, and *file_out* is set
/// to it -- or to NULL when no file was given at all (no argument, or an
/// argument holding nothing but the ':<nodeid>' suffix), meaning the command
/// should operate on the devices already loaded with --dev / --sys.
///
/// Returns false, having selected nothing, when a node id is given but is
/// outside the valid CANopen range (1..127); the caller should then abort. Call
/// from the command's task, like cmdline_load_arg() itself.
bool cmdline_load_arg_nodeid(const char *stored, char *path, size_t path_len,
		const char **file_out);

/// @brief: Like cmdline_parse_nodeid_arg(), but takes any number of chained
/// ':<nodeid>' suffixes, e.g. 'params.yml:0xd:0x7'. The node ids are written
/// to *nodeids* (at most *max*, in the order given, duplicates dropped) and their
/// count to *count*; *path* receives the argument with the suffixes removed.
///
/// Returns false when a node id is outside 1..127 or more than *max* are given.
bool cmdline_parse_nodeid_list(const char *arg, char *path, size_t path_len,
		uint8_t *nodeids, uint8_t max, uint8_t *count);


#endif /* SYSTEM_H_ */
