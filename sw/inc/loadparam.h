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


#ifndef LOADPARAM_H_
#define LOADPARAM_H_


#include <uv_utilities.h>
#include <stdbool.h>
#include "system.h"


#define QUERY_NAME_LEN	64
#define QUERY_QUESTION_LEN	128
#define QUERY_ANSWER_COUNT	6
#define QUERY_ANSWER_LEN	64

typedef struct {
	char name[QUERY_NAME_LEN];
	char question[QUERY_QUESTION_LEN];
	char answers[QUERY_ANSWER_COUNT][QUERY_ANSWER_LEN];
	uint8_t answer_count;
	uint8_t correct_answer;
} query_st;


#define QUERY_COUNT			20

/// @brief: The longest parameter file path (with its terminator) a load takes
#define LOADPARAM_FILE_LEN		256

/// @brief: How many parameter files loadparam_load_files_async() loads at once
#define LOADPARAM_FILES_MAX		32

/// @brief: How many node ids one parameter file's ':<nodeid>' list can hold
#define LOADPARAM_NODEID_FILTER_MAX	32


typedef struct {
	char files[64][LOADPARAM_FILE_LEN];
	unsigned int current_file;

	// The node ids given in each file's ':<nodeid>' postfix on the command line
	// (e.g. 'params.yml:0xd:0x7'), indexed like *files*. Two or more node ids,
	// or any node id on a file holding more than one device, load only the
	// file's devices whose NODEID is listed (see loadparam_filter_active). A
	// single node id on a single-device file instead targets that node, as
	// *forcenodeid* does. Zero count: no postfix, every device is loaded.
	uint8_t nodeid_filter[64][LOADPARAM_NODEID_FILTER_MAX];
	uint8_t nodeid_filter_count[64];
	// true once a device of the current file matched its node id filter
	bool nodeid_filter_matched;

	// Set by loadparam_load_device() to the node id of the device it loads:
	// a device a ':<nodeid>' filter picks out of a multi-device file is then
	// written to this node instead of to its own node id in the file, the way a
	// single-device file is. 0 for the other loads.
	uint8_t device_target;

	// The --loadparam option's attached argument (empty when none was given).
	// Captured by cmd_loadparam; the dispatch task resolves it (against the
	// non-option arguments and the loaded system) into a .uvsys / prior-system
	// parameter load or a raw parameter-file load.
	char dispatch_arg[1024];
	// The node id selection in effect where the command stood on the command
	// line, captured when the callback ran. The dispatch task puts it back for
	// the duration of the load, so a *nodeid* given after the command (the node
	// ids are positional, see load_st's dispatch_nodeids) does not move its
	// target.
	system_nodeids_st dispatch_nodeids;

	query_st queries_buffer[QUERY_COUNT];
	uv_vector_st queries;
	// Set for the length of a load sequence which loads several devices in turn
	// (a system's devices): the queries answered for one file are kept for the
	// next ones, so a query of the same NAME is asked once per sequence rather
	// than once per file.
	bool keep_queries;

	uint8_t modified_dev_nodeids[64];
	uint8_t dev_count;

	// count of the devices in the parameter file which is currently parsed
	uint8_t file_dev_count;

	// When true, loadparam_step only writes the parameters to the target device:
	// it does not suppress/clear EMCY messages, store the parameters or reset the
	// device. Used by the system load (loadparam_load_system_async), which
	// sequences those steps across all devices itself.
	bool sys_load_mode;

	// true if the loading has finished
	bool finished;

	// true if the last finished load completed without a CANopen transfer error.
	// Set by loadparam_step() and returned by loadparam_load_device().
	bool success;

	// true when the last load stopped because the parameter file itself could
	// not be read: it is missing, or it is not a structurally valid document
	// (see parser_read_file). Separated from a CANopen failure so a multi-device
	// load can tell the user which of the two went wrong, and so a broken file
	// is never mistaken for a device which refused the parameters.
	bool file_invalid;

	// Set when the user answers a failed parameter write with 'f' (force
	// continue): every later failed write of the same load is skipped without
	// asking. Cleared when loadparam_step() starts a new load.
	bool force_continue;

	// Set when the user answers a device's 'skip' prompt with 'skipall': the
	// device and every remaining device of the current parameter file are
	// skipped. Cleared when loadparam_step() opens the next file.
	bool skip_file;
} loadparam_st;



/// @brief: Returns true if the loading has finished. Note that this doesn't separate
/// successful and failure loading from each other
static inline bool loadparam_is_finished(loadparam_st *this) {
	return this->finished;
}


/// @brief: Returns a counter which is incremented every time a running load
/// completes one SDO transfer, i.e. every time it moves forward by one
/// parameter. It never decreases and it is not reset between the loads.
///
/// A caller which waits for an asynchronous load watches this to separate a
/// load which is merely slow (a full system takes minutes over a 250 kbit bus)
/// from one which is stuck, without having to guess how long the load should
/// take. See the simulator's post-launch load in simrun.c.
uint32_t loadparam_get_progress_counter(void);



/// @brief: Single entry point for writing parameters to a device from the
/// parameter file at *path*. Used by the loadparam command and intended for
/// reuse from within uvcan (e.g. the UI). Returns false if *path* is NULL.
bool loadparam_load(const char *path);


/// @brief: Loads uvcan parameters with the name of **arg** to device selected
/// previously with command *nodeid*.
bool cmd_loadparam(const char *arg);


/// @brief: Loads the parameter *file* into *device* over the bus, using the
/// device's .uvdev object dictionary and forcing its actual node id as the
/// target (like the --loadparam command but for a single device chosen in the
/// UI). Blocks while the parameters are written over SDO. Returns true on
/// success.
///
/// *file* takes the --loadparam ':<nodeid>' postfix ('params.json:0xd'). On a
/// file holding several devices it picks the device of the file to load, which
/// is then written to *device* rather than to the node id it has in the file.
bool loadparam_load_device(device_st *device, const char *file);


/// @brief: One device of a parameter file, as listed by
/// loadparam_list_file_devs().
typedef struct {
	/// @brief: The device's NODEID in the file.
	uint8_t nodeid;
	/// @brief: The device's DEVNAME in the file, empty when it has none.
	char devname[64];
} loadparam_file_dev_st;


/// @brief: Lists the devices of the parameter file at *path* (the entries of
/// its DEVS array), at most *max_count* of them, into *dest*. A device whose
/// NODEID depends on a query answer cannot be told before the load and is left
/// out. Returns the number of devices listed; 0 when the file cannot be read or
/// is in the old single-device form.
uint8_t loadparam_list_file_devs(const char *path, loadparam_file_dev_st *dest,
		uint8_t max_count);


/// @brief: Starts loadparam_load_device() on its own task so the caller (the UI)
/// is not blocked while parameters are written over SDO. Poll
/// loadparam_is_finished(&dev.loadparam) for completion.
void loadparam_load_device_async(device_st *device, const char *file);


/// @brief: Loads saved parameters onto a set of devices over the bus, on its own
/// task so the caller (the UI) stays live. Each device's own param_file is used
/// as the source; devices with no param_file are skipped. The device pointers
/// must stay valid for the duration. Poll loadparam_load_params_is_finished().
void loadparam_load_params_async(device_st **devices, uint8_t count);


/// @brief: Returns true when no asynchronous multi-device parameter load is
/// running (i.e. the last loadparam_load_params_async() has completed). Returns
/// true before any such load is started.
bool loadparam_load_params_is_finished(void);


/// @brief: Loads the parameter files *files* (*count* of them, at most
/// LOADPARAM_FILES_MAX) onto the devices in the given order, on its own task so
/// the caller (the UI) stays live.
///
/// The files are loaded as one load, the same as
/// 'uvcan --loadparam <file1> <file2> ...': each file addresses its devices with
/// the node ids written in it, a query is asked once for all of the files, and
/// the devices are stored and reset together only after every file has been
/// written. A file which cannot be read or a failed transfer stops the whole load
/// without storing or resetting any device.
/// Poll loadparam_load_files_is_finished().
void loadparam_load_files_async(const char **files, uint8_t count);


/// @brief: Returns true when no loadparam_load_files_async() load is running.
bool loadparam_load_files_is_finished(void);


/// @brief: The index of the file a running loadparam_load_files_async() load is
/// working on, among the files it was given. Equals the file count once every
/// file has been gone through. Safe to call from the UI thread.
uint8_t loadparam_load_files_current(void);


/// @brief: Stops a running loadparam_load_files_async() load: nothing more is
/// written to the devices, a prompt waiting for an answer is answered, and the
/// devices written so far are left as they are - not stored or reset - apart
/// from re-enabling their EMCY messages. Poll loadparam_load_files_is_finished()
/// for the load to end. No-op when no such load runs.
void loadparam_load_files_cancel(void);


/// @brief: Loads the parameters bundled with a system configuration onto every
/// given device, sequencing the load across all of them in five phases: EMCY
/// messages are suppressed on every device first, then each device's parameters
/// are written in turn, and finally every device is stored and reset together. So
/// a device does not emit EMCY warnings while another device is being written, and
/// the devices come back up together instead of one at a time.
///
/// Each device's own param_file is the source; a device with no param_file is
/// skipped with a warning. A device which refuses its parameters lets the user
/// choose whether the remaining devices are still loaded; either way only the
/// devices written so far are stored and reset.
///
/// Blocks until the whole load is done, so the caller has to be a task of its own
/// (see loadparam_load_system_async) or a command already running as one (the
/// --loadparam command).
void loadparam_system(device_st **devices, uint8_t count);


/// @brief: Runs loadparam_system() on its own task, so the caller (the UI) is not
/// blocked while the system is loaded. Poll loadparam_load_system_is_finished().
void loadparam_load_system_async(device_st **devices, uint8_t count);


/// @brief: Returns true when no asynchronous system parameter load is running
/// (i.e. the last loadparam_load_system_async() has completed). Returns true
/// before any such load is started.
bool loadparam_load_system_is_finished(void);


/// @brief: Compares the CAN interface version stored in *device*'s param file
/// against the version read from the device over the bus. Returns true when both
/// are known and differ (a mismatch worth warning about). *file_if* and *dev_if*,
/// when not NULL, receive the param-file and device versions (0 when unknown).
/// Returns false (no mismatch) when either version cannot be determined.
bool loadparam_can_if_mismatch(device_st *device,
		uint32_t *file_if, uint32_t *dev_if);



#endif /* LOAD_H_ */



