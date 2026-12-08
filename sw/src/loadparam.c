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



#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>
#include <string.h>
#include <ctype.h>
#include "parser.h"
#include "loadparam.h"
#include "main.h"
#include "db.h"
#include "uvstdin.h"
#include "uvdev.h"
#include "find.h"
#include "ui/uvui.h"
#include "commands.h"

#define this (&dev.loadparam)


void loadparam_step(void *dev);



// <windows.h> (via the FreeRTOS Win32 port) defines ERROR as 0; undef it so
// this colored-print macro can be defined without a redefinition warning.
#undef ERROR
#define ERROR(str, ...) printf(PRINT_BOLDRED str PRINT_RESET, __VA_ARGS__)
#define ERRORSTR(str) printf(PRINT_BOLDRED str PRINT_RESET)
#define WARNING(str, ...) printf(PRINT_BOLDYELLOW str PRINT_RESET, __VA_ARGS__)
#define WARNINGSTR(str) printf(PRINT_BOLDYELLOW str PRINT_RESET)


// Extra attempts (and back-off) made when a device aborts an SDO transfer with
// CANOPEN_SDO_ERROR_UNSUPPORTED_ACCESS_TO_OBJECT. The SDO client already retries
// protocol timeouts and server-busy aborts on its own; while loading parameters
// a device that is still coming up (e.g. just reset, copying operators, or busy
// storing) can transiently reject a write/read with "unsupported access to
// object" before its object dictionary is fully available, so the whole transfer
// is worth repeating here too.
#define LOADPARAM_SDO_RETRY_COUNT		5
#define LOADPARAM_SDO_RETRY_DELAY_MS	200

// Gap inserted after each successful SDO write. After a device sends an SDO
// download response it needs a few ms before its CAN RX can accept the next
// request; if the following write's request frame arrives back-to-back
// (uv_canopen_sdo_write returns ~1.5 ms after the response), the device drops
// it and the SDO client only notices via a full ~1.2 s protocol timeout before
// retransmitting -- once per parameter, which is what makes a --loadparam crawl
// (e.g. across the 120 subindices of a UV0D VEHICLE_PART_CONF array). Measured
// on a UV0D: 0 ms gap -> ~45% of writes dropped, 3 ms -> ~10%, >=6 ms -> 0%.
// 10 ms leaves margin (GUI/render busy windows) at ~10 ms/param overhead, which
// is negligible next to the multi-second timeouts it prevents.
#define LOADPARAM_SDO_WRITE_PACING_MS	10

// Returns true while *ret* is a failed transfer whose last SDO abort code was
// "unsupported access to object" and another retry is still allowed. Backs off
// LOADPARAM_SDO_RETRY_DELAY_MS and logs the retry before returning true.
static bool loadparam_sdo_should_retry(uv_errors_e ret, uint8_t node_id,
		uint16_t mindex, uint8_t attempt, const char *op) {
	bool retry = (ret != ERR_NONE) &&
			(uv_canopen_sdo_get_error() ==
					CANOPEN_SDO_ERROR_UNSUPPORTED_ACCESS_TO_OBJECT) &&
			(attempt < LOADPARAM_SDO_RETRY_COUNT);
	if (retry) {
		// finish the current live "Writing..." LOG line so the warning below
		// starts on its own fresh line
		LOG_END();
		WARNING("Node 0x%x rejected SDO %s to 0x%x with UNSUPPORTED ACCESS TO "
				"OBJECT, retrying (%u/%u)...\n",
				(unsigned int) node_id, op, (unsigned int) mindex,
				(unsigned int) (attempt + 1), LOADPARAM_SDO_RETRY_COUNT);
		fflush(stdout);
		uv_rtos_task_delay(LOADPARAM_SDO_RETRY_DELAY_MS);
	}
	return retry;
}

// Reports the outcome of a wrapped transfer that needed one or more retries.
// *attempt* is the number of retries performed (0 when the first try already
// succeeded, so nothing is logged). On eventual success this logs a self-
// contained green note so the user sees that the retry worked; loadparam_sdo_-
// should_retry() has already finished the live LOG line before its warning, so
// this note stands on its own line and no LOG_OK() from the caller attaches to
// it. Failures are left to the caller's own error path.
static void loadparam_sdo_log_retried(uv_errors_e ret, uint8_t node_id,
		uint16_t mindex, uint8_t attempt, const char *op) {
	if ((attempt > 0) && (ret == ERR_NONE)) {
		printf(PRINT_GREEN "Node 0x%x SDO %s to 0x%x succeeded on retry %u/%u."
				PRINT_BOLDGREEN " OK\n" PRINT_RESET,
				(unsigned int) node_id, op, (unsigned int) mindex,
				(unsigned int) attempt, LOADPARAM_SDO_RETRY_COUNT);
		fflush(stdout);
	}
}

// Incremented on every completed SDO transfer, i.e. every time a load moves
// forward by one parameter. A caller which waits for a load to finish (the
// simulator's post-launch load) watches this to tell "still working, just slow"
// apart from "stuck", instead of guessing a total duration.
static volatile uint32_t progress_counter;


uint32_t loadparam_get_progress_counter(void) {
	return progress_counter;
}


// Set by loadparam_load_files_cancel() while a loadparam_load_files_async() load
// runs: every parameter read and write after it fails without reaching the bus,
// the prompts answer "stop", and the load ends without storing or resetting the
// devices. Cleared when that load ends.
static volatile bool load_cancelled;


// Wrappers around the SDO client that additionally retry the whole transfer when
// the device aborts with CANOPEN_SDO_ERROR_UNSUPPORTED_ACCESS_TO_OBJECT (see
// LOADPARAM_SDO_RETRY_COUNT). All of loadparam's parameter reads/writes go
// through these instead of calling uv_canopen_sdo_*() directly.
//
// A cancelled load (see load_cancelled) writes nothing more, except for
// *uncancellable* writes: re-enabling the EMCY messages the load suppressed.
static uv_errors_e loadparam_sdo_write_ex(uint8_t node_id, uint16_t mindex,
		uint8_t sindex, uint32_t data_len, void *data, bool uncancellable) {
	uv_errors_e ret = ERR_ABORTED;
	if (!load_cancelled || uncancellable) {
		progress_counter++;
		ret = uv_canopen_sdo_write(node_id, mindex, sindex, data_len, data);
		uint8_t attempt = 0;
		while (loadparam_sdo_should_retry(ret, node_id, mindex, attempt, "write")) {
			attempt++;
			ret = uv_canopen_sdo_write(node_id, mindex, sindex, data_len, data);
		}
		loadparam_sdo_log_retried(ret, node_id, mindex, attempt, "write");
		// pace consecutive writes so the next request does not arrive inside the
		// device's post-response CAN RX recovery window (see the pacing #define)
		if (ret == ERR_NONE) {
			uv_rtos_task_delay(LOADPARAM_SDO_WRITE_PACING_MS);
		}
	}
	else {
		// the load was stopped
	}
	return ret;
}

static uv_errors_e loadparam_sdo_write(uint8_t node_id, uint16_t mindex,
		uint8_t sindex, uint32_t data_len, void *data) {
	return loadparam_sdo_write_ex(node_id, mindex, sindex, data_len, data, false);
}

static uv_errors_e loadparam_sdo_read(uint8_t node_id, uint16_t mindex,
		uint8_t sindex, uint32_t data_len, void *data) {
	uv_errors_e ret = ERR_ABORTED;
	if (!load_cancelled) {
		progress_counter++;
		ret = uv_canopen_sdo_read(node_id, mindex, sindex, data_len, data);
		uint8_t attempt = 0;
		while (loadparam_sdo_should_retry(ret, node_id, mindex, attempt, "read")) {
			attempt++;
			ret = uv_canopen_sdo_read(node_id, mindex, sindex, data_len, data);
		}
		loadparam_sdo_log_retried(ret, node_id, mindex, attempt, "read");
	}
	else {
		// the load was stopped
	}
	return ret;
}

static uv_errors_e loadparam_sdo_store_params(uint8_t node_id,
		memory_scope_e_ param_scope) {
	uv_errors_e ret = ERR_ABORTED;
	if (!load_cancelled) {
		ret = uv_canopen_sdo_store_params(node_id, param_scope);
		uint8_t attempt = 0;
		while (loadparam_sdo_should_retry(ret, node_id,
				CONFIG_CANOPEN_STORE_PARAMS_INDEX, attempt, "store")) {
			attempt++;
			ret = uv_canopen_sdo_store_params(node_id, param_scope);
		}
		loadparam_sdo_log_retried(ret, node_id, CONFIG_CANOPEN_STORE_PARAMS_INDEX,
				attempt, "store");
	}
	else {
		// the load was stopped
	}
	return ret;
}


/// @brief: Forgets the answered queries when a new load starts, unless the load
/// is part of a sequence which keeps them (see loadparam_st's keep_queries).
static void loadparam_queries_reset(void) {
	if (!this->keep_queries) {
		uv_vector_init(&this->queries, this->queries_buffer,
				QUERY_COUNT, sizeof(this->queries_buffer[0]));
	}
}


/// @brief: Starts a load sequence: the queries answered from here on are asked
/// once for all of its files, until loadparam_sequence_end().
static void loadparam_sequence_begin(void) {
	uv_vector_init(&this->queries, this->queries_buffer,
			QUERY_COUNT, sizeof(this->queries_buffer[0]));
	this->keep_queries = true;
}


static void loadparam_sequence_end(void) {
	this->keep_queries = false;
}


// Empties the file list of the next load, together with each file's node id
// filter.
static void loadparam_clear_files(void) {
	memset(this->files, 0, sizeof(this->files));
	memset(this->nodeid_filter_count, 0, sizeof(this->nodeid_filter_count));
}


// true when the current file's ':<nodeid>' list selects which of its devices
// are loaded: two or more node ids, or any node id on a file holding more than
// one device (a single node id cannot name one of several devices, so it acts
// as a one-entry list there). Needs file_dev_count to be set for the file.
static bool loadparam_filter_active(void) {
	uint8_t n = this->nodeid_filter_count[this->current_file];
	return (n > 1) || ((n == 1) && (this->file_dev_count > 1));
}


// true when *nodeid* is in the current file's node id list
static bool loadparam_filter_has(uint8_t nodeid) {
	bool ret = false;
	for (uint8_t i = 0; i < this->nodeid_filter_count[this->current_file]; i++) {
		if (this->nodeid_filter[this->current_file][i] == nodeid) {
			ret = true;
			break;
		}
	}
	return ret;
}


// Prints the current file's node id list as "0xd, 0x7" into *dest*.
static void loadparam_filter_str(char *dest, size_t len) {
	dest[0] = '\0';
	size_t used = 0;
	for (uint8_t i = 0; (i < this->nodeid_filter_count[this->current_file]) &&
			(used < len); i++) {
		int w = snprintf(dest + used, len - used, "%s0x%x",
				(i == 0) ? "" : ", ",
				(unsigned int) this->nodeid_filter[this->current_file][i]);
		used += (w > 0) ? (size_t) w : 0;
	}
}


// Splits *arg*'s ':<nodeid>' list into the file slot *index* (the path into
// this->files[index], the node ids into its filter). Returns false, leaving
// the slot empty, when the list is invalid (already reported).
static bool loadparam_set_file(unsigned int index, const char *arg) {
	bool ret = cmdline_parse_nodeid_list(arg, this->files[index],
			sizeof(this->files[index]), this->nodeid_filter[index],
			LOADPARAM_NODEID_FILTER_MAX, &this->nodeid_filter_count[index]);
	if (!ret) {
		ERROR("ERROR: invalid node id list in '%s'; each node id must be in the "
				"range 1..127 (0x1..0x7f), at most %u of them.\n",
				arg, (unsigned int) LOADPARAM_NODEID_FILTER_MAX);
		this->files[index][0] = '\0';
		this->nodeid_filter_count[index] = 0;
	}
	return ret;
}


bool loadparam_load(const char *path) {
	bool ret = false;

	this->current_file = 0;
	loadparam_clear_files();

	uv_vector_init(&this->queries, this->queries_buffer,
			QUERY_COUNT, sizeof(this->queries_buffer[0]));

	this->dev_count = 0;
	this->sys_load_mode = false;

	if (!path) {
		ERRORSTR("Give parameter file as a file path to binary file.\n");
	}
	else {
		strcpy(this->files[0], path);
		add_task(loadparam_step);
		uv_can_set_up(false);
		ret = true;
	}

	return ret;
}


/// @brief: Asks the user how a multi-device load should go on after the device
/// at *nodeid* failed. Called only when there are devices left to load: with
/// nothing left there is nothing to decide.
///
/// The devices of a system are loaded as a batch, and the two failures behind
/// this differ in how much they say about the rest of the batch. A device which
/// refused its parameters, or a parameter file which is broken, does not mean
/// the next device would fail too - but it does leave the system half
/// configured, which the user may well prefer to sort out before touching any
/// more devices. So the choice is theirs rather than a fixed policy.
///
/// The answer is read with uv_stdin_getline(), which blocks without halting the
/// scheduler, so the UI stays live and offers its log command line for it (see
/// uv_stdin_is_waiting).
///
/// @return: true to load the remaining devices, false to stop the whole load
static bool loadparam_ask_continue(uint8_t nodeid, uint8_t remaining) {
	bool ret = true;

	PROMPT("\n\n"
			"Loading the parameters to node 0x%x failed (%s).\n"
			"%u device(s) of this load have not been loaded yet.\n\n"
			"Type 'abort' to stop the whole load and leave the remaining "
			"devices untouched,\n"
			"or press anything to continue with the next device.\n\n",
			(unsigned int) nodeid,
			this->file_invalid ? "the parameter file cannot be used" :
					"a CANopen transfer failed",
			(unsigned int) remaining);
	char str[128] = {};
	uv_stdin_getline(str, sizeof(str) - 1);
	if (strstr(str, "abort") != NULL) {
		printf("User selected: abort the whole parameter load\n");
		ret = false;
	}
	else {
		printf("User selected: continue with the next device\n");
	}
	fflush(stdout);

	return ret;
}


// Loads bundled parameters onto each system device in the index range [start,
// end), with *sysfile_only* only onto those the system file loaded last holds.
// Each device's own PARAM file (recorded when the system package was loaded)
// is the source; a device with no bundled parameters is skipped with a warning.
//
// The devices are loaded as one system (loadparam_system), so EMCY messages are
// suppressed on all of them before the first parameter is written and they are
// reset together at the end, instead of each device running its own
// suppress/write/store/reset cycle while the others are still live.
static void loadparam_devices(uint8_t start, uint8_t end, bool sysfile_only) {
	// a node id forced on the command line (with *forcenodeid* or a
	// '<file>:<nodeid>' suffix) wins over the device's own
	system_apply_forced_nodeid(&dev.system, start, end, sysfile_only);
	device_st *devices[SYSTEM_DEV_MAX_COUNT];
	uint8_t count = 0;
	for (uint8_t i = start; (i < end) && (count < SYSTEM_DEV_MAX_COUNT); i++) {
		if (!sysfile_only || dev.system.devs[i].in_sysfile) {
			devices[count++] = &dev.system.devs[i];
		}
		else {
		}
	}
	loadparam_system(devices, count);
}


// Loads one or more raw parameter JSON files: *primary* plus any additional
// non-option file arguments from the command line (skipping the token already used
// as *primary* when it came from the non-option list itself). This is the legacy
// --loadparam behavior, preserved now that the option's argument is optional.
static void loadparam_run_files(const char *primary) {
	bool ok = true;
	this->current_file = 0;
	this->dev_count = 0;
	this->sys_load_mode = false;
	loadparam_clear_files();
	uv_vector_init(&this->queries, this->queries_buffer,
			QUERY_COUNT, sizeof(this->queries_buffer[0]));

	// the primary file still carries its ':<nodeid>' list (the dispatch already
	// selected a single node id from it, see loadparam_dispatch_step)
	ok = loadparam_set_file(0, primary);

	// append the remaining non-option file arguments. When the primary itself came
	// from the first non-option token (no =value was attached), skip that token so
	// it is not loaded twice.
	unsigned int start = ((strlen(this->dispatch_arg) == 0) &&
			(dev.argv_count > 0)) ? 1 : 0;
	unsigned int fi = 1;
	for (unsigned int i = start;
			(i < dev.argv_count) && (fi < sizeof(this->files) / sizeof(this->files[0]));
			i++) {
		// each extra file takes its own ':<nodeid>' list
		if (!loadparam_set_file(fi, dev.nonopt_argv[i])) {
			ok = false;
		}
		fi++;
	}

	if (ok) {
		loadparam_step(NULL);
	}
	else {
		ERRORSTR("Nothing was loaded.\n");
	}
}


// Task body for the --loadparam command. Dispatches on the effective argument:
//   - a .uvsys package: load it and push each device's bundled parameters
//   - a .uvdev package:  warns (device packages carry no parameters)
//   - any other path:    load it (and any extra non-option files) as raw
//                        parameter JSON (legacy behavior)
//   - no argument:       push bundled parameters for every --dev / --sys device
static void loadparam_dispatch_step(void *ptr) {
	// load onto the node ids that were selected where this command stood on the
	// command line, not the ones a later *nodeid* has since assigned. The current
	// selection is put back afterwards, so it is the last one on the command line
	// that the following commands (and the UI) see.
	system_nodeids_st current;
	system_nodeids_save(&dev.system, &current);
	system_nodeids_restore(&dev.system, &this->dispatch_nodeids);

	// resolve the parameter file and, when it carries a ':<nodeid>' suffix, select
	// that node id as *forcenodeid* would. Done after the restore above, which
	// would otherwise undo the selection.
	// The argument may carry a list of node ids ('params.yml:0xd:0x7'), which
	// for a parameter file selects the devices of the file to load. A single
	// node id is selected as *forcenodeid* would, as before.
	char argbuf[1024];
	const char *raw = cmdline_load_arg(this->dispatch_arg);
	const char *arg = NULL;
	uint8_t ids[LOADPARAM_NODEID_FILTER_MAX];
	uint8_t idcount = 0;
	bool valid = true;
	if ((raw != NULL) && !cmdline_parse_nodeid_list(raw, argbuf, sizeof(argbuf),
			ids, LOADPARAM_NODEID_FILTER_MAX, &idcount)) {
		ERROR("ERROR: invalid node id in '%s'; each node id must be in the range "
				"1..127 (0x1..0x7f), at most %u of them.\n",
				raw, (unsigned int) LOADPARAM_NODEID_FILTER_MAX);
		valid = false;
	}
	else if (raw != NULL) {
		arg = (strlen(argbuf) != 0) ? argbuf : NULL;
		if (idcount == 1) {
			commands_select_nodeid(ids[0], true);
			printf("Selected Node ID 0x%x\n", (unsigned int) ids[0]);
		}
		else if ((idcount > 1) &&
				((arg == NULL) || path_is_uvsys(arg) || path_is_uvdev(arg))) {
			ERROR("ERROR: a list of node ids ('%s') selects the devices of a "
					"parameter file; it cannot be used with %s.\n", raw,
					(arg == NULL) ? "the loaded --dev / --sys devices" : arg);
			valid = false;
		}
		else {
			// no node id, or a list for a parameter file (see loadparam_run_files)
		}
	}
	else {
		// no argument at all
	}

	if (!valid) {
		// already reported
	}
	else if (path_is_uvsys(arg)) {
		if (!system_set_file(&dev.system, arg)) {
			ERROR("ERROR: failed to load system package '%s'.\n", arg);
		}
		else {
			// the file's devices, some of which may have been in the system
			// already
			loadparam_devices(0, dev.system.dev_count, true);
		}
	}
	else if (path_is_uvdev(arg)) {
		WARNING(".uvdev packages carry no parameters; nothing to load from "
				"'%s'.\n", arg);
	}
	else if (arg != NULL) {
		// raw parameter file(s): legacy behavior. The file is passed with its
		// node id list, which loadparam_run_files() splits again per file.
		loadparam_run_files(raw);
	}
	else if (dev.system.dev_count != 0) {
		// no file given: push bundled parameters for the loaded --dev / --sys devices
		loadparam_devices(0, dev.system.dev_count, false);
	}
	else {
		ERRORSTR("ERROR: no parameter file given and no devices loaded with "
				"--sys / --dev.\n");
	}

	system_nodeids_restore(&dev.system, &current);
}


bool cmd_loadparam(const char *arg) {
	// store the option's attached argument (may be empty); the dispatch task
	// resolves it once the scheduler is running (see loadparam_dispatch_step)
	strncpy(this->dispatch_arg, (arg != NULL) ? arg : "",
			sizeof(this->dispatch_arg) - 1);
	this->dispatch_arg[sizeof(this->dispatch_arg) - 1] = '\0';
	// remember which node ids are selected at this point of the command line; the
	// dispatch task runs only after the whole command line has been parsed
	system_nodeids_save(&dev.system, &this->dispatch_nodeids);
	add_task(loadparam_dispatch_step);
	uv_can_set_up(false);
	return true;
}


/// @brief: Loads the object dictionary of *device*'s .uvdev package into dev.db
/// and forces *device*'s actual node id as the target, so the load writes to the
/// right node regardless of the NODEID stored in the parameter file. Returns true
/// on success; the caller must db_deinit() afterwards.
static bool load_device_db(device_st *device) {
	bool ret = false;
	uvdev_st pkg;
	if (uvdev_open(&pkg, device->filepath)) {
		char cwd[1024] = {};
		if ((strlen(pkg.database) != 0) &&
				(getcwd(cwd, sizeof(cwd)) != NULL) &&
				(chdir(pkg.dir) == 0)) {
			ret = cmd_db(pkg.database);
			if (chdir(cwd)) {
				// best effort; the original cwd should always be restorable
			}
			if (ret && (device->nodeid != 0)) {
				db_set_nodeid_force(&dev.db, device->nodeid);
				// The device's own node id is the target (a node id forced on the
				// command line is already in it, see system_apply_forced_nodeid);
				// the node id stored in the parameter file never reprograms the
				// device (see parse_dev). This is also what keeps a *forcenodeid*
				// given on the command line out of the loads the user starts from
				// the UI, which always address a device by its own node id.
				dev.system.forced_nodeid_set = true;
				dev.system.forced_nodeid = device->nodeid;
				dev.system.forcenodeid = false;
			}
		}
		uvdev_close(&pkg);
	}
	return ret;
}


// Arguments for the asynchronous single-device load task.
static device_st *async_load_device;
static char async_load_file[1024];

/// @brief: Task body running loadparam_load_device() off the UI thread.
static void loadparam_device_task(void *ptr) {
	loadparam_load_device(async_load_device, async_load_file);
	this->finished = true;
	uv_rtos_task_delete(NULL);
}

void loadparam_load_device_async(device_st *device, const char *file) {
	async_load_device = device;
	strncpy(async_load_file, (file != NULL) ? file : "",
			sizeof(async_load_file) - 1);
	async_load_file[sizeof(async_load_file) - 1] = '\0';
	// mark in-progress before the task starts so a caller can poll immediately
	this->finished = false;
	uv_rtos_task_create(&loadparam_device_task, "loadparam_task",
			UV_RTOS_MIN_STACK_SIZE * 5, NULL, UV_RTOS_IDLE_PRIORITY + 1, NULL);
}


// Target list for the asynchronous multi-device parameter load (each device's
// own param_file is used as the source).
static device_st *async_params_devs[SYSTEM_DEV_MAX_COUNT];
static uint8_t async_params_count;
static volatile bool async_params_finished = true;


bool loadparam_load_params_is_finished(void) {
	return async_params_finished;
}


/// @brief: Task body loading saved parameters onto each target device in turn.
static void loadparam_params_task(void *ptr) {
	bool aborted = false;
	loadparam_sequence_begin();
	for (uint8_t i = 0; (i < async_params_count) && !aborted; i++) {
		device_st *d = async_params_devs[i];
		if ((d != NULL) && (strlen(d->param_file) != 0)) {
			printf("Loading parameters to node 0x%x from '%s'\n",
					(unsigned int) d->nodeid, d->param_file);
			fflush(stdout);
			if (!loadparam_load_device(d, d->param_file)) {
				ERROR("Parameter loading to node 0x%x failed.\n",
						(unsigned int) d->nodeid);
				fflush(stdout);
				// with devices still queued the user decides whether the rest of
				// them are loaded; with none left there is nothing to ask about
				uint8_t remaining = (uint8_t) (async_params_count - i - 1);
				if ((remaining == 0) ||
						!loadparam_ask_continue(d->nodeid, remaining)) {
					aborted = true;
				}
			}
		}
	}
	loadparam_sequence_end();
	if (aborted) {
		ERRORSTR("Parameter loading stopped.\n");
		fflush(stdout);
	}
	async_params_finished = true;
	uv_rtos_task_delete(NULL);
}


void loadparam_load_params_async(device_st **devices, uint8_t count) {
	if (count > SYSTEM_DEV_MAX_COUNT) {
		count = SYSTEM_DEV_MAX_COUNT;
	}
	for (uint8_t i = 0; i < count; i++) {
		async_params_devs[i] = devices[i];
	}
	async_params_count = count;
	// mark in-progress before the task starts so a caller can poll immediately
	async_params_finished = false;
	uv_rtos_task_create(&loadparam_params_task, "loadparams_task",
			UV_RTOS_MIN_STACK_SIZE * 5, NULL, UV_RTOS_IDLE_PRIORITY + 1, NULL);
}


// Arguments for the asynchronous parameter file load.
static char async_files[LOADPARAM_FILES_MAX][LOADPARAM_FILE_LEN];
static uint8_t async_file_count;
static volatile bool async_files_finished = true;


bool loadparam_load_files_is_finished(void) {
	return async_files_finished;
}


uint8_t loadparam_load_files_current(void) {
	return (uint8_t) this->current_file;
}


/// @brief: Task body for loadparam_load_files_async(). The files are loaded as
/// one load, exactly as 'uvcan --loadparam <file1> <file2> ...' loads them (see
/// loadparam_run_files): a query is asked once for all of the files, and the
/// devices are stored and reset only once every file has been written.
static void loadparam_files_task(void *ptr) {
	// the files address their devices with the node ids written in them, as a
	// --loadparam without --dev / --nodeid does
	system_nodeids_st nodeids;
	system_nodeids_save(&dev.system, &nodeids);
	dev.system.forced_nodeid_set = false;

	this->current_file = 0;
	this->dev_count = 0;
	this->sys_load_mode = false;
	loadparam_clear_files();
	uv_vector_init(&this->queries, this->queries_buffer,
			QUERY_COUNT, sizeof(this->queries_buffer[0]));
	for (uint8_t i = 0; i < async_file_count; i++) {
		strncpy(this->files[i], async_files[i], sizeof(this->files[i]) - 1);
		this->files[i][sizeof(this->files[i]) - 1] = '\0';
	}
	uv_can_set_up(false);
	loadparam_step(NULL);

	system_nodeids_restore(&dev.system, &nodeids);

	if (load_cancelled) {
		// loadparam_step() already said the load was stopped
	}
	else if (!this->success) {
		ERRORSTR("Parameter loading stopped.\n");
	}
	else {
		printf("All %u parameter file(s) loaded.\n", (unsigned int) async_file_count);
	}
	fflush(stdout);
	load_cancelled = false;
	async_files_finished = true;
	uv_rtos_task_delete(NULL);
}


void loadparam_load_files_async(const char **files, uint8_t count) {
	if (count > LOADPARAM_FILES_MAX) {
		count = LOADPARAM_FILES_MAX;
	}
	for (uint8_t i = 0; i < count; i++) {
		strncpy(async_files[i], files[i], sizeof(async_files[i]) - 1);
		async_files[i][sizeof(async_files[i]) - 1] = '\0';
	}
	async_file_count = count;
	load_cancelled = false;
	// the UI reads the file being loaded from the moment this returns
	this->current_file = 0;
	// mark in-progress before the task starts so a caller can poll immediately
	async_files_finished = false;
	uv_rtos_task_create(&loadparam_files_task, "loadfiles_task",
			UV_RTOS_MIN_STACK_SIZE * 5, NULL, UV_RTOS_IDLE_PRIORITY + 1, NULL);
}


void loadparam_load_files_cancel(void) {
	if (!async_files_finished && !load_cancelled) {
		printf("Stopping the parameter load...\n");
		fflush(stdout);
		load_cancelled = true;
		// a prompt waiting for its answer would hold the load up until the user
		// typed one: answer it with an empty line, which every prompt of the load
		// takes as "go on" - and going on, everything now fails and stops
		if (uv_stdin_is_waiting()) {
			uv_stdin_feed("");
		}
	}
	else {
	}
}


// Implementation behind loadparam_load_device(). *sys_mode* selects whether the
// per-device EMCY suppress / store / reset steps run here (false, the default) or
// are left to the caller (true, the system load).
static bool loadparam_load_device_ex(device_st *device, const char *file,
		bool sys_mode) {
	bool ret = false;
	if ((device == NULL) || (file == NULL) || (strlen(file) == 0)) {
		ERRORSTR("ERROR: loadparam_load_device: no device or file given.\n");
	}
	else if (strlen(device->filepath) == 0) {
		ERRORSTR("ERROR: the device has no configuration package; assign a .uvdev\n"
				"file before loading parameters.\n");
	}
	else {
		// prepare the loadparam state for a single file. The file may carry a
		// ':<nodeid>' list picking the devices of a multi-device file.
		this->current_file = 0;
		this->dev_count = 0;
		this->sys_load_mode = sys_mode;
		loadparam_clear_files();
		loadparam_queries_reset();

		bool db_loaded = false;
		if (!loadparam_set_file(0, file)) {
			// already reported
		}
		else if (!(db_loaded = load_device_db(device))) {
			ERROR("Failed to load the database of '%s'.\n", device->filepath);
		}
		else {
			this->device_target = device->nodeid;
			uv_can_set_up(false);
			loadparam_step(NULL);
			db_deinit();
			ret = this->success;
		}
		this->device_target = 0;
		this->sys_load_mode = false;
	}
	return ret;
}


bool loadparam_load_device(device_st *device, const char *file) {
	return loadparam_load_device_ex(device, file, false);
}


uint8_t loadparam_list_file_devs(const char *path, loadparam_file_dev_st *dest,
		uint8_t max_count) {
	uint8_t count = 0;
	char *buffer = NULL;
	parser_node_st root = parser_read_file(path, &buffer);
	parser_node_st devs = parser_node_is_valid(root) ?
			parser_find_child(root, "DEVS") : root;
	if (parser_node_is_valid(devs) && (parser_get_type(devs) == PARSER_ARRAY)) {
		unsigned int size = parser_array_get_size(devs);
		for (unsigned int i = 0; (i < size) && (count < max_count); i++) {
			parser_node_st d = parser_array_at(devs, i);
			parser_node_st nid = parser_node_is_valid(d) ?
					parser_find_child(d, "NODEID") : d;
			unsigned long nodeid = 0;
			if (!parser_node_is_valid(nid)) {
				// no node id
			}
			else if (parser_get_type(nid) == PARSER_STRING) {
				char buf[16];
				parser_get_string(nid, buf, sizeof(buf));
				nodeid = strtoul(buf, NULL, 0);
			}
			else if (parser_get_type(nid) == PARSER_INT) {
				nodeid = (unsigned long) parser_get_int(nid);
			}
			else {
				// set by a query: not known before the load
			}
			if ((nodeid >= 1) && (nodeid <= 127)) {
				loadparam_file_dev_st *e = &dest[count++];
				memset(e, 0, sizeof(*e));
				e->nodeid = (uint8_t) nodeid;
				parser_node_st dn = parser_find_child(d, "DEVNAME");
				if (parser_node_is_valid(dn) &&
						(parser_get_type(dn) == PARSER_STRING)) {
					parser_get_string(dn, e->devname, sizeof(e->devname));
				}
			}
		}
	}
	free(buffer);
	return count;
}


/// @brief: Resolve the readable answer-keyed query form: return the child of
/// *qref* whose key matches the query's chosen answer text, or an invalid node
/// (with a warning) if no such key exists.
///
/// The returned node is a named member, so it is usable with all the generic
/// parser accessors (get_type/get_int/get_string/find_child) and with
/// array_get_size/array_at, unlike a bare array element from array_at.
static parser_node_st query_keyed_select(parser_node_st qref, query_st *q) {
	char *answer = q->answers[q->correct_answer];
	parser_node_st sel = parser_find_child(qref, answer);
	if (!parser_node_is_valid(sel)) {
		WARNING("Query '%s': chosen answer \"%s\" is not a key in its value "
				"object. Skipping this value.\n", q->name, answer);
	}
	return sel;
}


/// @brief: Gets and returns the query value. Integer values are returned,
/// string values are copied to *dest_str*.
///
/// @param dest_str: If *type* is PARSER_STRING, the resulting string is copied to this
/// @param array_obj: If *type* is PARSER_ARRAY, the resulting array node is copied to this
static int query_get(parser_node_st obj, char *dest_str, int dest_len,
		parser_node_st *array_obj) {
	int ret = 0;
	switch (parser_get_type(obj)) {
	case PARSER_OBJECT:
	{
		char name[32];
		parser_get_obj_name(obj, name, sizeof(name));
		// query object
		// For object types, search all object's children and if any child's
		// name matches with query name, fetch that value
		for (uint8_t i = 0; i < uv_vector_size(&this->queries); i++) {
			query_st *q = uv_vector_at(&this->queries, i);
			parser_node_st qref = parser_find_child(obj, q->name);
			if (parser_node_is_valid(qref)) {
				printf("Query %s answered: (%u) %s\n",
						q->name,
						q->correct_answer + 1,
						q->answers[q->correct_answer]);
				if (parser_get_type(qref) == PARSER_OBJECT) {
					// readable answer-keyed form: { "<answer>": <value>, ... }.
					// Resolve the chosen answer's value and parse it recursively;
					// the generic query_get handles int/string/array/nested query.
					parser_node_st sel = query_keyed_select(qref, q);
					if (parser_node_is_valid(sel)) {
						ret = query_get(sel, dest_str, dest_len, array_obj);
					}
				}
				else {
					// legacy positional-array form: indexed by the answer number
					switch(parser_array_get_type(qref, q->correct_answer)) {
					case PARSER_OBJECT:
					{
						parser_node_st newquery = parser_array_at(
								qref, q->correct_answer);
						// found new query inside query, parse it recursively
						ret = query_get(newquery, dest_str, dest_len, array_obj);
						break;
					}
					case PARSER_INT:
						ret = parser_array_get_int(qref, q->correct_answer);
						break;
					case PARSER_STRING:
						if (parser_array_get_size(qref) > q->correct_answer) {
							parser_array_get_string(qref,
									q->correct_answer,
									dest_str,
									dest_len);
						}
						break;
					case PARSER_ARRAY:
						*array_obj = parser_array_at(qref, q->correct_answer);
						break;
					default:
						break;
					}
				}
				break;
			}
		}
		break;
	}
	case PARSER_ARRAY:
		*array_obj = obj;
		break;
	case PARSER_INT:
		ret = parser_get_int(obj);
		break;
	case PARSER_STRING:
		if (dest_str && dest_len) {
			parser_get_string(obj, dest_str, dest_len);
		}
		break;
	default:
		break;
	}
	return ret;
}


/// @brief: Returns true if *str* holds nothing but an empty line, i.e. the user
/// only pressed enter.
static bool is_empty_line(const char *str) {
	return str[strspn(str, " \t\r\n")] == '\0';
}


/// @brief: Asks the user how the load should go on after writing the parameter
/// *info* failed with an SDO error (already logged by the caller). A single
/// refused parameter does not have to mean the rest of the file would fail, so
/// the user decides instead of the whole load being stopped outright.
///
/// The answer is read with uv_stdin_getline(), which blocks without halting the
/// scheduler, so the UI stays live and offers its log command line for it.
///
/// Answering 'f' (force continue) skips this parameter and every later one
/// which fails during the same load without asking again (see
/// loadparam_st.force_continue).
///
/// @return: true to skip this parameter and go on with the next one (an empty
/// line or 'f'), false to stop the whole parameter load ('q')
static bool loadparam_ask_sdo_continue(const char *info) {
	bool ret = true;
	bool answered = this->force_continue;

	if (load_cancelled) {
		// the user stopped the load
		ret = false;
		answered = true;
	}
	else if (answered) {
		printf("Force continue: skipping '%s'\n", info);
	}
	while (!answered) {
		PROMPT("\nWriting the parameter '%s' failed.\n"
				"Press ENTER (empty line) to skip it and continue loading the "
				"parameters,\n"
				"type 'f' to force continue, skipping this and any later failing "
				"parameter without asking,\n"
				"or type 'q' to quit the whole parameter load.\n\n",
				info);
		char str[128] = {};
		uv_stdin_getline(str, sizeof(str) - 1);
		const char *ans = str + strspn(str, " \t\r\n");
		if (load_cancelled) {
			// the user stopped the load while this was asked
			ret = false;
			answered = true;
		}
		else if (*ans == '\0') {
			printf("User selected: skip '%s' and continue\n", info);
			answered = true;
		}
		else if ((ans[0] == 'f' || ans[0] == 'F') &&
				is_empty_line(ans + 1)) {
			printf("User selected: force continue, skipping any failing "
					"parameter from now on\n");
			this->force_continue = true;
			answered = true;
		}
		else if ((ans[0] == 'q' || ans[0] == 'Q') &&
				is_empty_line(ans + 1)) {
			printf("User selected: quit the parameter load\n");
			ret = false;
			answered = true;
		}
		else {
			// neither answer: ask again rather than guess
		}
	}
	fflush(stdout);

	return ret;
}


// How an integer value from a parameter file meets the one the device holds,
// chosen with the parameter's "WRITE" key and inherited by the objects nested
// in it (see the CLAUDE.md's "Parameter file write modes").
typedef enum {
	// the value replaces what the device holds; the default
	LOADPARAM_WRITE_SET = 0,
	// the value's bits are added to what the device holds: it is read first,
	// ORed with the value and written back. Lets several files each add their
	// own bits to the same bit mask without knowing what the others added.
	LOADPARAM_WRITE_OR
} loadparam_write_e;


/// @brief: Reads the write mode named by *node* (a "WRITE" value) into *mode*.
/// Returns false, leaving *mode* as it was, for a name which is not one.
static bool write_mode_parse(parser_node_st node, loadparam_write_e *mode) {
	char str[16] = {};
	bool ret = true;
	query_get(node, str, sizeof(str), NULL);
	if (strcmp(str, "SET") == 0) {
		*mode = LOADPARAM_WRITE_SET;
	}
	else if (strcmp(str, "OR") == 0) {
		*mode = LOADPARAM_WRITE_OR;
	}
	else {
		ret = false;
	}
	return ret;
}


/// @brief: Applies *mode* to the integer *data* about to be written to
/// *mindex*[*sindex*] of the device being loaded: for LOADPARAM_WRITE_OR the
/// device's current value is read and ORed in. *old* receives the value read.
static uv_errors_e write_mode_apply(loadparam_write_e mode, uint16_t mindex,
		uint8_t sindex, canopen_object_type_e objtype, uint32_t *data,
		uint32_t *old) {
	uv_errors_e ret = ERR_NONE;
	*old = 0;
	if (mode == LOADPARAM_WRITE_OR) {
		ret = loadparam_sdo_read(db_get_nodeid(&dev.db), mindex, sindex,
				CANOPEN_SIZEOF(objtype), old);
		if (ret == ERR_NONE) {
			*data |= *old;
		}
	}
	return ret;
}


/// @brief: Writes the integer *d* to *mindex*[*sindex*] of the device being
/// loaded the *mode* way, logging it as *label* ("Writing 'X' (0x2100) [3]").
static uv_errors_e write_int(const char *label, loadparam_write_e mode,
		uint16_t mindex, uint8_t sindex, canopen_object_type_e objtype,
		uint32_t d) {
	uint32_t old = 0;
	uint32_t add = d;
	uv_errors_e ret = write_mode_apply(mode, mindex, sindex, objtype, &d, &old);
	if (mode == LOADPARAM_WRITE_OR) {
		LOG("%s |= 0x%x (0x%x -> 0x%x)", label, add, old, d);
	}
	else {
		LOG("%s = 0x%x", label, d);
	}
	if (ret == ERR_NONE) {
		ret = loadparam_sdo_write(db_get_nodeid(&dev.db), mindex, sindex,
				CANOPEN_SIZEOF(objtype), &d);
	}
	else {
		LOG_END();
		ERROR("Reading the current value to OR into failed (0x%x [%u])\n",
				mindex, sindex);
	}
	return ret;
}


static uv_errors_e load_param(parser_node_st param_obj,
							  uint16_t mindex,
							  canopen_object_type_e objtype,
							  const char *parent_info,
							  loadparam_write_e write_mode) {
	uv_errors_e ret = ERR_NONE;
	uint8_t sindex = 0;
	uint8_t sindex_offset = 0;

	parser_node_st val = parser_find_child(param_obj, "INFO");
	char info[128] = {};
	if (parent_info != NULL) {
		snprintf(info, sizeof(info), "%s: ", parent_info);
	}
	if (parser_node_is_valid(val)) {
		size_t len = strlen(info);
		parser_get_string(val, info + len, sizeof(info) - len);
	}


	val = parser_find_child(param_obj, "MAININDEX");
	if (parser_node_is_valid(val)) {
		mindex = query_get(val, NULL, 0, NULL);
	}


	val = parser_find_child(param_obj, "TYPE");
	if (parser_node_is_valid(val)) {
		char typestr[64];
		query_get(val, typestr, sizeof(typestr), NULL);
		objtype = db_str_to_type(typestr);
	}

	val = parser_find_child(param_obj, "SUBINDEX");
	if (parser_node_is_valid(val)) {
		sindex = query_get(val, NULL, 0, NULL);
	}
	// SUBINDEX_OFFSET is used for array objects to not start writing the data
	// to the first element in array.
	val = parser_find_child(param_obj, "SUBINDEX_OFFSET");
	if (parser_node_is_valid(val)) {
		sindex_offset = query_get(val, NULL, 0, NULL);
	}

	// WRITE: OR adds the value's bits to what the device holds instead of
	// replacing it. Applies to this object and everything nested in it.
	val = parser_find_child(param_obj, "WRITE");
	if (parser_node_is_valid(val) && !write_mode_parse(val, &write_mode)) {
		char str[16] = {};
		query_get(val, str, sizeof(str), NULL);
		LOG_END();
		ERROR("unknown WRITE mode '%s' in '%s' (SET or OR)\n", str, info);
		ret = ERR_ABORTED;
	}

	parser_node_st data = parser_find_child(param_obj, "DATA");

	parser_node_st query_array = parser_node_invalid();
	query_st *query = NULL;
	bool skip = false;
	if (!parser_node_is_valid(data)) {
		// DATA object not found. Check if any queries are defined
		for (uint16_t i = 0; i < uv_vector_size(&this->queries); i++) {
			query = uv_vector_at(&this->queries, i);
			parser_node_st obj = parser_find_child(param_obj, query->name);
			if (parser_node_is_valid(obj)) {
				// matching query found
				query_array = obj;
				break;
			}
		}
		if (!parser_node_is_valid(query_array)) {
			char name[64] = {};
			parser_get_obj_name(param_obj, name, sizeof(name));
			ERROR("no \"DATA\" or queries found in object '%s'\n",
				  name);
			ret = ERR_ABORTED;
		}
	}

	// If the query value uses the readable answer-keyed object form, resolve the
	// chosen answer's value into *data* so the regular DATA code paths below
	// handle it uniformly (the resolved pointer is a named member). A missing
	// answer key warns and skips writing this parameter.
	if (parser_node_is_valid(query_array) &&
			parser_get_type(query_array) == PARSER_OBJECT) {
		data = query_keyed_select(query_array, query);
		query_array = parser_node_invalid();
		if (!parser_node_is_valid(data)) {
			skip = true;
		}
	}

	// at this point either *data* or *query_array* should contain
	// object to load

	parser_types_e type = PARSER_UNSUPPORTED;
	if (parser_node_is_valid(data)) {
		type = parser_get_type(data);
	}
	else if (!skip) {
		type = parser_array_get_type(
				query_array, query->correct_answer);
		if (type == PARSER_OBJECT) {
			// set data to point to selected object. *load_param* is
			// then called for this object recursively.
			data = parser_array_at(query_array, query->correct_answer);
		}
		else {

		}
	}
	else {
		// answer key missing from keyed query value: nothing to load
	}


	if (ret == ERR_NONE && !skip) {
		if (type == PARSER_ARRAY) {
			parser_node_st array = parser_node_invalid();
			if (parser_node_is_valid(data)) {
				query_get(data, NULL, 0, &array);
			}
			else if (parser_node_is_valid(query_array)) {
				array = parser_array_at(query_array, query->correct_answer);
			}
			else {

			}
			// *array* refers to the array node
			for (uint32_t i = 0; i < parser_array_get_size(array); i++) {
				switch (parser_array_get_type(array, i)) {
					case PARSER_INT: {
						uint32_t d = parser_array_get_int(array, i);
						char label[192];
						snprintf(label, sizeof(label), "Writing '%s' (0x%x) [%u]",
								info, mindex, i + 1 + sindex_offset);
						uv_errors_e e = write_int(label, write_mode, mindex,
								(uint8_t) (i + 1 + sindex_offset), objtype, d);
						if (e == ERR_NONE) {
							// mark the successful CAN-bus write on the same line
							LOG_OK();
						}
						else {
							LOG_END();
							ERROR("Array loading failed for subindex %u\n",
								  i + 1 + sindex_offset);
							LOG_SDO_ERROR();
							if (!loadparam_ask_sdo_continue(info)) {
								ret |= e;
							}
						}
						break;
					}
						case PARSER_OBJECT: {
							parser_node_st obj = parser_array_at(array, i);
							// child objects are loaded recursively (they log and
							// confirm their own transfers)
							ret |= load_param(
									obj,
									mindex,
									objtype,
									info,
									write_mode);
						break;
						}
					default:
						LOG_END();
						ERROR("array of object type '%s' not supported\n",
								parser_type_to_str(
										parser_array_get_type(array, i)));
						fflush(stdout);
						break;
				}
				if (ret != ERR_NONE) {
					// the user chose to quit after a failed transfer (already
					// logged and asked about where it failed): stop the array
					break;
				}
			}
		}
		else if (type == PARSER_OBJECT) {
			// DATA was OBJECT type, which means it need to be parsed
			// recursively
			ret |= load_param(data, mindex, objtype, info, write_mode);
		}
		else if (type == PARSER_STRING) {
			char str[1024] = {};
			if (parser_node_is_valid(data)) {
				query_get(data, str, sizeof(str), NULL);
			}
			else if (parser_node_is_valid(query_array)) {
				char s[128] = {};
				parser_array_get_string(query_array,
						query->correct_answer, s, sizeof(s));
				strcpy(str, s);
			}
			else {

			}
			LOG("Writing '%s' (0x%x) = \"%s\"",
					info, mindex, str);
			uv_errors_e e = ERR_NONE;
			if (write_mode != LOADPARAM_WRITE_SET) {
				// there are no bits in a string to OR
				LOG_END();
				ERROR("WRITE: OR does not apply to the string '%s'; it is "
						"written as is\n", info);
			}
			e = loadparam_sdo_write(db_get_nodeid(&dev.db),
					mindex, sindex + sindex_offset, strlen(str) + 1, str);
			if (e != ERR_NONE) {
				LOG_END();
				ERROR("Loading string '%s' failed.\n", str);
				LOG_SDO_ERROR();
				if (!loadparam_ask_sdo_continue(info)) {
					ret |= e;
				}
			}
			else {
				// mark the successful CAN-bus write on the same line
				LOG_OK();
			}
		}
		else {
			// data is integer data
			uint32_t d = 0;
			if (parser_node_is_valid(data)) {
				d = query_get(data, NULL, 0, NULL);
			}
			else if (parser_node_is_valid(query_array)) {
				d = parser_array_get_int(query_array, query->correct_answer);
			}
			else {

			}
			char label[192];
			snprintf(label, sizeof(label), "Writing '%s' (0x%x)", info, mindex);
			uv_errors_e e = write_int(label, write_mode, mindex,
					(uint8_t) (sindex + sindex_offset), objtype, d);
			if (e != ERR_NONE) {
				LOG_END();
				ERROR("Parameter loading failed for subindex %u\n", sindex);
				LOG_SDO_ERROR();
				if (!loadparam_ask_sdo_continue(info)) {
					ret |= e;
				}
			}
			else {
				// mark the successful CAN-bus write on the same line
				LOG_OK();
			}
		}
	}
	else if (ret != ERR_NONE) {
		LOG_END();
		ERRORSTR("Parameter in a wrong format\n");
		if (strlen(info) != 0) {
			ERROR("Parameter info: '%s'\n\n", info);
		}
		else {
			ERRORSTR("'INFO' value not found from the parameter.\n\n");
		}
		fflush(stderr);
	}
	else {
		// skipped (e.g. missing answer key); already warned, nothing to do
	}


	return ret;
}



// Standard object-dictionary location of the "suppress EMCY messages" object,
// defined in the shared can_common.json. Writing 1 to it stops the device from
// emitting EMCY warning messages while its parameters are being changed.
//
// The subindex is part of the location: the main index holds more than one object
// ("HAL calibration request" at subindex 0), so an object matched by its main
// index alone is the wrong one -- and writing 1 to that one asks the device to
// calibrate instead of silencing it.
#define EMCY_SUPPRESS_INDEX		0x2020
#define EMCY_SUPPRESS_SUBINDEX	1

// Node ids are 7 bit, so this covers every node the suppress state is tracked for.
#define EMCY_SUPPRESS_NODE_COUNT	128


// Object dictionary location and type of the "suppress emcy messages" object in
// the loaded database, found by emcy_suppress_find(). When mindex is 0 the
// database has no such object.
//
// *guessed* marks a location which was not read from a database at all but taken
// from the standard EMCY_SUPPRESS_INDEX / EMCY_SUPPRESS_SUBINDEX location because
// there was no database to look it up in (see emcy_suppress_begin). A device
// without the object then answers the write with an SDO abort, which is an
// expected answer there rather than a failure.
typedef struct {
	uint16_t mindex;
	uint8_t sindex;
	canopen_object_type_e type;
	bool guessed;
} emcy_suppress_st;


// Copies *o*'s location and type into *out*.
static void emcy_suppress_set(emcy_suppress_st *out, const db_obj_st *o) {
	out->mindex = o->obj.main_index;
	out->sindex = o->obj.sub_index;
	out->type = o->obj.type;
	out->guessed = false;
}


// Searches the loaded database (dev.db) for the "suppress emcy messages" object.
// It is matched first at its standard location (EMCY_SUPPRESS_INDEX /
// EMCY_SUPPRESS_SUBINDEX, from can_common.json) and, failing that, loosely by
// name (case-insensitive, must mention both "suppress" and "emcy") so databases
// which keep it elsewhere still work. Fills *out* and returns true when found.
static bool emcy_suppress_find(emcy_suppress_st *out) {
	bool found = false;
	for (int32_t i = 0; (i < db_get_object_count(&dev.db)) && !found; i++) {
		db_obj_st *o = db_get_obj(&dev.db, i);
		if ((o->obj.main_index == EMCY_SUPPRESS_INDEX) &&
				(o->obj.sub_index == EMCY_SUPPRESS_SUBINDEX)) {
			emcy_suppress_set(out, o);
			found = true;
		}
	}
	for (int32_t i = 0; (i < db_get_object_count(&dev.db)) && !found; i++) {
		db_obj_st *o = db_get_obj(&dev.db, i);
		char *name = dbvalue_get_string(&o->name);
		if (name != NULL) {
			char low[128];
			uint16_t k = 0;
			for (; (name[k] != '\0') && (k < sizeof(low) - 1); k++) {
				low[k] = (char) tolower((unsigned char) name[k]);
			}
			low[k] = '\0';
			if ((strstr(low, "suppress") != NULL) &&
					(strstr(low, "emcy") != NULL)) {
				emcy_suppress_set(out, o);
				found = true;
			}
		}
	}
	return found;
}


// Writes *value* (0 or 1) to the "suppress emcy messages" object on *node* and
// returns how the transfer went, so the caller remembers only the nodes which
// really were silenced.
static uv_errors_e emcy_suppress_write(const emcy_suppress_st *s, uint8_t node,
		uint32_t value) {
	uint32_t v = value;
	// re-enabling has to happen also when the load was stopped, or the device
	// would be left silenced
	uv_errors_e e = loadparam_sdo_write_ex(node, s->mindex, s->sindex,
			CANOPEN_SIZEOF(s->type), &v, (value == 0));
	if (e == ERR_NONE) {
		printf("%s EMCY messages on node 0x%x\n",
				value ? "Suppressing" : "Re-enabling", (unsigned int) node);
	}
	else if (s->guessed) {
		// the location was a guess, so the device refusing it just means its
		// firmware predates the parameter. Its parameters load exactly as before;
		// they are only written with the EMCY messages left live.
		printf("Node 0x%x has no \"suppress emcy messages\" parameter; loading "
				"with EMCY messages enabled.\n", (unsigned int) node);
	}
	else {
		WARNING("Failed to %s EMCY messages on node 0x%x\n",
				value ? "suppress" : "re-enable", (unsigned int) node);
	}
	fflush(stdout);
	return e;
}


// The "suppress emcy messages" object this load writes with, looked up once by
// emcy_suppress_begin() in the loaded database or, with no database loaded, taken
// from its standard location. mindex is 0 only when a database was loaded and it
// defines no such object. Held for the whole load so every device can be
// suppressed before its own parameters are written (emcy_suppress_node, called
// from parse_dev) and so exactly the suppressed devices are re-enabled at the end
// (emcy_suppress_end). One load runs at a time, so a single set is enough.
static emcy_suppress_st load_emcy_suppress;
static bool emcy_suppressed[EMCY_SUPPRESS_NODE_COUNT];
// true once this load has told the user that the database has no such object, so
// a multi-device load says it once instead of per device
static bool emcy_suppress_warned;


// Starts the EMCY handling of one load: looks the object up and forgets the nodes
// the previous load suppressed.
//
// Not every load has a database to look the object up in: the raw parameter file
// path (loadparam_run_files) loads no object dictionary at all, since the file
// carries every index it writes and the node id it writes them to. Leaving those
// loads unsuppressed would mean the suppress never happens outside the .uvdev
// path, so the object is addressed where can_common.json puts it and the device
// itself gets to say whether it has it.
static void emcy_suppress_begin(void) {
	memset(emcy_suppressed, 0, sizeof(emcy_suppressed));
	memset(&load_emcy_suppress, 0, sizeof(load_emcy_suppress));
	emcy_suppress_warned = false;
	if (!emcy_suppress_find(&load_emcy_suppress) && !db_is_loaded(&dev.db)) {
		load_emcy_suppress.mindex = EMCY_SUPPRESS_INDEX;
		load_emcy_suppress.sindex = EMCY_SUPPRESS_SUBINDEX;
		load_emcy_suppress.type = CANOPEN_UNSIGNED8;
		load_emcy_suppress.guessed = true;
	}
}


// Suppresses the EMCY messages of *node*, unless this load already did so.
//
// mindex 0 means a database was loaded and it defines no such object (a database
// which was never loaded is covered by the standard location emcy_suppress_begin
// falls back to). That is only worth a warning, given once per load and here
// rather than in emcy_suppress_begin() so it is printed where it matters: right
// before the first device's parameters go in. The device cannot be silenced, but
// its parameters are perfectly loadable; the load just gets the device's EMCY
// warnings mixed into its output.
static void emcy_suppress_node(uint8_t node) {
	if (load_emcy_suppress.mindex == 0) {
		if (!emcy_suppress_warned) {
			WARNINGSTR("The device defines no \"suppress emcy messages\" parameter.\n"
					"Loading the parameters without suppressing EMCY messages: the "
					"device\n"
					"may emit EMCY warnings while its parameters are written.\n");
			fflush(stdout);
			emcy_suppress_warned = true;
		}
	}
	else if ((node != 0) && (node < EMCY_SUPPRESS_NODE_COUNT) &&
			!emcy_suppressed[node]) {
		// only a node which really was silenced is re-enabled at the end: a device
		// which refused the write was never suppressed, so clearing the flag on it
		// afterwards would write an object it has already said it does not have
		emcy_suppressed[node] =
				(emcy_suppress_write(&load_emcy_suppress, node, 1) == ERR_NONE);
	}
	else {
		// already suppressed, or there is no node to address
	}
}


// Re-enables the EMCY messages on every node this load suppressed them on. Called
// once all the parameters are written and before they are stored, so that the
// suppressed state is not what gets saved into the devices.
static void emcy_suppress_end(void) {
	for (uint16_t node = 0; node < EMCY_SUPPRESS_NODE_COUNT; node++) {
		if (emcy_suppressed[node]) {
			(void) emcy_suppress_write(&load_emcy_suppress, (uint8_t) node, 0);
			emcy_suppressed[node] = false;
		}
	}
}


/// @brief: Interprets the answer *str* to one of parse_dev's "continue or skip
/// this device" prompts. 'skipall' also sets loadparam_st.skip_file, so the
/// rest of the parameter file is skipped as well (checked before 'skip', which
/// it contains).
///
/// @return: true if the device should be skipped ('skip' or 'skipall')
static bool loadparam_answer_skips(const char *str) {
	bool ret = false;
	if (strstr(str, "skipall") != NULL) {
		printf("User selected: skip the rest of the parameter file\n");
		this->skip_file = true;
		ret = true;
	}
	else if (strstr(str, "skip") != NULL) {
		printf("User selected: skip device 0x%x\n", db_get_nodeid(&dev.db));
		ret = true;
	}
	else {
		// continue
	}
	fflush(stdout);
	return ret;
}


static uv_errors_e parse_dev(parser_node_st devnode) {
	uv_errors_e ret = ERR_NONE;
	parser_node_st obj = parser_find_child(devnode, "NODEID");
	parser_node_st query_array = parser_node_invalid();
	query_st *query = NULL;
	if (parser_node_is_valid(obj)) {
		uint8_t nodeid = 0;
		nodeid = query_get(obj, NULL, 0, NULL);
		printf("The NODEID set to 0x%x from the param file\n", nodeid);
		fflush(stdout);

		// The device is addressed with the node id from the parameter file,
		// unless a node id was selected outside the file for this single device.
		// For files holding more than one device such a node id cannot refer to
		// any single device of the file, so it is ignored altogether: otherwise
		// every device of the file would be written to that one node id and, with
		// the node id write below, one device's node id would be programmed into
		// another device, which then collides on the bus with the real owner of
		// that node id.
		uint8_t target_nodeid = nodeid;
		// A single node id in this file's own ':<nodeid>' postfix targets the
		// node as *forcenodeid* does, also for the extra files of the command
		// line (the primary file's has been selected globally already).
		bool forced_set = dev.system.forced_nodeid_set;
		uint8_t forced_nodeid = dev.system.forced_nodeid;
		bool forcenodeid = dev.system.forcenodeid;
		if (this->nodeid_filter_count[this->current_file] == 1) {
			forced_set = true;
			forced_nodeid = this->nodeid_filter[this->current_file][0];
			forcenodeid = true;
		}
		if (loadparam_filter_active()) {
			// the file's node id list selects which of its devices are loaded,
			// each to its own node id
			if (!loadparam_filter_has(nodeid)) {
				printf("Node 0x%x is not in the given node id list, skipping it.\n",
						(unsigned int) nodeid);
				fflush(stdout);
				return ERR_SKIPPED;
			}
			this->nodeid_filter_matched = true;
			// a load onto a single device (the UI's device tab) picks the
			// device out of the file and writes it to that device
			if ((this->device_target != 0) && (this->device_target != nodeid)) {
				target_nodeid = this->device_target;
				printf("Loading the parameters of node 0x%x to node 0x%x, without "
						"changing its node id.\n", (unsigned int) nodeid,
						(unsigned int) target_nodeid);
				fflush(stdout);
			}
		}
		else if (forced_set &&
				(this->file_dev_count == 1) &&
				(forced_nodeid != nodeid)) {
			target_nodeid = forced_nodeid;

			if (!forcenodeid) {
				// the node id merely selects the device to talk to, the device is
				// never reprogrammed
				WARNING("The selected node id (0x%x) differs from the node id in "
						"the parameter file (0x%x).\n"
						"Loading the parameters to device 0x%x without changing its "
						"node id.\n"
						"Use the 'forcenodeid' command to assign the node id from "
						"the parameter file to the device.\n",
						(unsigned int) target_nodeid,
						(unsigned int) nodeid,
						(unsigned int) target_nodeid);
				fflush(stdout);
			}
			else {
				// *forcenodeid* command: the user explicitly asked the device's
				// node id to be reprogrammed to the one found from the parameter
				// file. Confirm before doing so, since after the reset the device
				// no longer answers with the old node id, and any other device
				// already using the new node id starts to change its own node id
				// because of the collision.
				PROMPT("\n\n "
						"The node id of the device 0x%x will be changed to 0x%x.\n"
						"The change applies only after the settings have been saved "
						"and the device rebooted.\n"
						"Make sure that no other device on the bus uses the node id "
						"0x%x.\n\n"
						"Press ENTER (empty line) to continue loading the parameters,\n"
						"type 'skipall' to skip the rest of the parameter file,\n"
						"or type anything else to skip this device.\n\n",
						(unsigned int) target_nodeid,
						(unsigned int) nodeid,
						(unsigned int) nodeid);
				char str[128] = {};
				uv_stdin_getline(str, sizeof(str) - 1);
				if (!is_empty_line(str)) {
					if (strstr(str, "skipall") != NULL) {
						printf("User selected: skip the rest of the parameter file\n");
						this->skip_file = true;
					}
					else {
						printf("User selected: skip device 0x%x\n",
								(unsigned int) target_nodeid);
					}
					fflush(stdout);
					return ERR_SKIPPED;
				}
				printf("User selected: continue (change the node id 0x%x to 0x%x)\n",
						(unsigned int) target_nodeid,
						(unsigned int) nodeid);
				printf("Writing new NODEID 0x%x to device 0x%x\n",
						(unsigned int) nodeid,
						(unsigned int) target_nodeid);
				fflush(stdout);
				// note: The device keeps answering with the old node id until it is
				// reset, thus the parameters are still loaded to *target_nodeid*.
				if (loadparam_sdo_write(target_nodeid,
						CONFIG_CANOPEN_NODEID_INDEX,
						0,
						1,
						&nodeid) != ERR_NONE) {
					ERROR("Writing the new NODEID 0x%x failed.\n",
							(unsigned int) nodeid);
					LOG_SDO_ERROR();
					ret = ERR_ABORTED;
				}
			}
		}
		// force set so that this device's node id is used also when a node id was
		// selected outside the file for some other device
		db_set_nodeid_force(&dev.db, target_nodeid);
	}
	else {
		// NODEID not found, try to find queries
		// DATA object not found. Check if any queries are defined
		for (uint16_t i = 0; i < uv_vector_size(&this->queries); i++) {
			query = uv_vector_at(&this->queries, i);
			parser_node_st q = parser_find_child(devnode, query->name);
			if (parser_node_is_valid(q)) {
				// matching query found
				query_array = q;
				break;
			}
		}
		if (!parser_node_is_valid(query_array)) {
			ERRORSTR("no \"DATA\" or queries found in device\n");
			ret = ERR_ABORTED;
		}

		if (db_get_nodeid(&dev.db) == 0) {
			ERRORSTR("NODEID not set. Set it either from the param file "
					"or with --nodeid or --db commands.\n");
			ret = ERR_CANOPEN_NODE_ID_ENTRY_INVALID;
		}
	}

	// parse recursively queried object
	if (parser_node_is_valid(query_array)) {
		if (parser_get_type(query_array) == PARSER_OBJECT) {
			// readable answer-keyed form: select the device sub-object by the
			// chosen answer's text (query_keyed_select warns if the key is missing)
			devnode = query_keyed_select(query_array, query);
		}
		else {
			// legacy positional-array form
			devnode = parser_array_at(query_array, query->correct_answer);
		}
		if (parser_node_is_valid(devnode)) {
			ret = parse_dev(devnode);
		}
		else if (parser_get_type(query_array) != PARSER_OBJECT) {
			WARNING("Query '%s' didn't contain selected answer index %i,\n"
					"Skipping this device.\n",
					query->name,
					query->correct_answer);
		}
		else {
			// keyed form already warned via query_keyed_select
		}
	}
	else {
		obj = parser_find_child(devnode, "CAN IF VERSION");
		if (parser_node_is_valid(obj)) {
			uint16_t can_if = query_get(obj, NULL, 0, NULL);
			uint16_t dev_if = 0;
			parser_node_st mindex = parser_find_child(devnode, "CAN IF MINDEX");
			parser_node_st sindex = parser_find_child(devnode, "CAN IF SINDEX");
			if (parser_node_is_valid(mindex) &&
					parser_node_is_valid(sindex)) {
				LOG("Reading CAN IF from 0x%x", db_get_nodeid(&dev.db));
				if (loadparam_sdo_read(db_get_nodeid(&dev.db), parser_get_int(mindex),
						parser_get_int(sindex), CANOPEN_SIZEOF(CANOPEN_UNSIGNED16),
						&dev_if) == ERR_NONE) {
					// mark the successful CAN-bus read on the same line
					LOG_OK();
					ret = db_check_can_if_version(&dev.db,
							can_if, dev_if,
							"parameter file", "device", &this->skip_file);
				}
				else {
					LOG_END();
					LOG_SDO_ERROR();
					PROMPTSTR(
						   "Failed to read CAN interface from the device.\n"
							"The CAN IF VERSION object dictionary entry might not be defined.\n"
							"Press ENTER to continue, type 'skip' to skip this device\n"
							"or 'skipall' to skip the rest of the parameter file.\n\n");
					char str[128] = {};
					uv_stdin_getline(str, sizeof(str) - 1);
					if (loadparam_answer_skips(str)) {
						ret = ERR_SKIPPED;
					}
					else {
						printf("User selected: continue (CAN IF read failed)\n");
					}
				}
			}
			else {
				PROMPTSTR(
					   "\"CAN IF MINDEX\" or \"CAN IF SINDEX\" not found in the parameter file.\n\n"
					   "Press ENTER to continue, type 'skip' to skip this device\n"
					   "or 'skipall' to skip the rest of the parameter file.\n\n");
				char str[128] = {};
				uv_stdin_getline(str, sizeof(str) - 1);
				if (loadparam_answer_skips(str)) {
					ret = ERR_SKIPPED;
				}
				else {
					printf("User selected: continue (CAN IF MINDEX/SINDEX missing)\n");
				}
			}

		}
		else {
			PROMPT(
				   "Parameter file didn't contain CAN interface version number for device 0x%x.\n"
					"Undefined behaviour might occur while loading the parameters.\n\n"
					"Press ENTER to continue, type 'skip' to skip this device\n"
					"or 'skipall' to skip the rest of the parameter file.\n\n",
					db_get_nodeid(&dev.db));
			char str[128] = {};
			uv_stdin_getline(str, sizeof(str) - 1);
			if (loadparam_answer_skips(str)) {
				ret = ERR_SKIPPED;
			}
			else {
				printf("User selected: continue (no CAN IF version for device 0x%x)\n",
						db_get_nodeid(&dev.db));
			}
		}

		if (ret == ERR_NONE) {
			// add this dev to modified dev list
			bool match = false;
			for (uint8_t i = 0; i < this->dev_count; i++) {
				if (this->modified_dev_nodeids[i] == db_get_nodeid(&dev.db)) {
					match = true;
					break;
				}
			}
			if (!match) {
				this->modified_dev_nodeids[this->dev_count++] = db_get_nodeid(&dev.db);
			}

			// Suppress this device's EMCY messages before the first parameter is
			// written to it, so changing the parameters does not make it emit EMCY
			// warnings. The node id is only known here: the parameter file selects
			// it (see above), so the load cannot address the right device from
			// loadparam_step, before the file has been read. Every suppressed device
			// is re-enabled once the whole load is done (loadparam_step).
			// In system-load mode the caller suppresses (and later clears) EMCY on
			// every device of the system itself, so skip it here.
			if (!this->sys_load_mode) {
				emcy_suppress_node(db_get_nodeid(&dev.db));
			}

			obj = parser_find_child(devnode, "PARAMS");
			if (parser_node_is_valid(obj) && parser_get_type(obj) == PARSER_ARRAY) {
				parser_node_st arr = obj;
				unsigned int count = parser_array_get_size(arr);
				if (count != 0) {
					printf("Found %u params. Downloading them to the target device 0x%x.\n",
							parser_array_get_size(arr),
							db_get_nodeid(&dev.db));
					fflush(stdout);
					obj = parser_array_at(arr, 0);
					for (int32_t i = 0; i < (int32_t) parser_array_get_size(arr); i++) {
						if (parser_get_type(obj) == PARSER_OBJECT) {
							ret |= load_param(obj, 0, CANOPEN_UNDEFINED, NULL,
								LOADPARAM_WRITE_SET);
						}
						else {
							LOG_END();
							ERROR("PARAMS array contained something else\n"
									"than objects at index %i\n", i + 1);
							ret |= ERR_ABORTED;
						}

						if (ret != ERR_NONE) {
							// a transfer failed: stop downloading further params
							break;
						}

						parser_get_next_sibling(obj, &obj);
					}
					LOG_END();
				}
				else {
					printf("PARAMS array empty, moving to operator specific parameters.\n");
				}
			}
			else {
				ERRORSTR("Couldn't find array type object 'PARAMS' from the parameter file.\n");
				fflush(stdout);
				ret = ERR_ABORTED;
			}

			obj = parser_find_child(devnode, "OPERATORS");
			parser_node_st opdb_mindex_obj = parser_find_child(devnode, "OPDB_MAININDEX");
			parser_node_st current_op_obj = parser_find_child(devnode, "CURRENT_OP");
			parser_node_st opdb_type_obj = parser_find_child(devnode, "OPDB_TYPE");

			if (parser_node_is_valid(obj) && parser_get_type(obj) == PARSER_ARRAY &&
					parser_get_type(opdb_mindex_obj) == PARSER_INT &&
					parser_get_type(current_op_obj) == PARSER_INT &&
					parser_get_type(opdb_type_obj) == PARSER_STRING) {

				parser_node_st operators = obj;
				uint32_t opdb_mindex = parser_get_int(opdb_mindex_obj);
				canopen_object_type_e opdb_type = db_paramval_to_type(opdb_type_obj);

				// check how many ops dev has. Skipped (leaving ret set) when the
				// PARAMS above already failed, so no further bus traffic is sent.
				uint16_t devopcount = 1;
				if (ret == ERR_NONE) {
					ret |= loadparam_sdo_read(db_get_nodeid(&dev.db),
							opdb_mindex + 1, 0, sizeof(devopcount), &devopcount);
				}

				// copy as many times as necessary to have all the operators
				uint8_t op_count = parser_array_get_size(operators);
				for (uint32_t i = devopcount; (i < op_count) && (ret == ERR_NONE); i++) {
					printf("Creating new operator by copying operator %u\n", 1);
					fflush(stdout);
					uint32_t data = 1;
					ret |= loadparam_sdo_write(db_get_nodeid(&dev.db),
							opdb_mindex, 3, CANOPEN_SIZEOF(opdb_type), &data);
					// wait for the device to copy the operators
					uv_rtos_task_delay(300);
				}

				// cycle through all the operators
				for (uint32_t i = 0; (i < op_count) && (ret == ERR_NONE); i++) {
					uint32_t data = i + 1;
					LOG("Changing active operator to op %u...", data);
					ret |= loadparam_sdo_write(db_get_nodeid(&dev.db), opdb_mindex,
							1, CANOPEN_SIZEOF(opdb_type), &data);
					if (ret == ERR_NONE) {
						// mark the successful CAN-bus write on the same line
						LOG_OK();
					}
					// wait for the device to switch operator before loading params
					uv_rtos_task_delay(500);
					LOG("Loading parameters for operator %u", data);

					parser_node_st op = parser_array_at(operators, i);
					obj = parser_array_at(op, 0);
					// cycle through all this operators parameters
					for (uint32_t j = 0; (j < parser_array_get_size(op)) &&
							(ret == ERR_NONE); j++) {
						if (parser_get_type(obj) == PARSER_OBJECT) {
							ret |= load_param(obj, 0, CANOPEN_UNDEFINED, NULL,
								LOADPARAM_WRITE_SET);
						}
						else {
							LOG_END();
							ERROR("OPERATORS array contained something else\n"
									"than object at operator %u, parameter index %u\n",
									i + 1, j + 1);
						}

						parser_get_next_sibling(obj, &obj);
					}
					LOG_END();
					// only store if every parameter of this operator was written
					if (ret == ERR_NONE) {
						LOG("Saving the parameters for op %u...", i + 1);
						ret |= loadparam_sdo_store_params(db_get_nodeid(&dev.db),
								MEMORY_ALL_PARAMS);
						if (ret != ERR_NONE) {
							LOG_END();
							ERROR("Error encountered when storing the parameters for op %u\n", i + 1);
							LOG_SDO_ERROR();
						}
						else {
							// mark the successful CAN-bus store on the same line
							LOG_OK();
						}
						// wait for the parameters to be saved
						uv_rtos_task_delay(100);
					}
				}

				// restore the current operator only if all operators loaded ok
				if (ret == ERR_NONE) {
					// todo: load the current op
					uint32_t data = parser_get_int(current_op_obj) + 1;
					printf("Setting the current operator to op %i\n", data);
					fflush(stdout);
					ret |= loadparam_sdo_write(db_get_nodeid(&dev.db), opdb_mindex, 1,
							 CANOPEN_SIZEOF(opdb_type), &data);
					uv_rtos_task_delay(300);
				}
			}
			else {
				if (!parser_node_is_valid(opdb_mindex_obj)) {
					ERRORSTR("OPDB_MAININDEX filed not found\n");
				}
				if (parser_node_is_valid(opdb_type_obj))
				ERRORSTR("OPERATORS array not found from the parameter file.\n\n");
				fflush(stdout);
			}
		}

	}


	return ret;
}


void loadparam_step(void *ptr) {
	this->finished = false;
	this->success = false;
	this->file_invalid = false;
	this->force_continue = false;

	// NOTE: the file list (this->files) is prepared by the caller. The
	// command-line entry (loadparam_run_files) collects the primary file and any
	// extra non-option files; the single-device/system loaders set a single file.

	uv_errors_e e = ERR_NONE;

	// Look up the "suppress emcy messages" object of the database now, so each
	// device can be silenced before its own parameters are written (parse_dev
	// does that once it knows which node the file addresses). A database without
	// the object only gets a warning there; the parameters are loaded either way.
	// In system-load mode the caller suppresses (and later clears) EMCY on every
	// device itself, so skip the per-device suppress here.
	if (!this->sys_load_mode) {
		emcy_suppress_begin();
	}

	while (strlen(this->files[this->current_file]) != 0) {
		char *file = this->files[this->current_file];
		this->skip_file = false;
		this->nodeid_filter_matched = false;
		// the file's format is selected by it's extension
		parser_formats_e format = parser_format_from_filename(file);
		char *buffer = NULL;
		parser_node_st root = parser_read_file(file, &buffer);

		if (!parser_node_is_valid(root)) {
			// The file is missing, or it is not a structurally valid document.
			// Loading anything out of it would write an arbitrary subset of the
			// parameters onto the device (the reader answers every lookup, with
			// nonsense, on a broken document), so stop here and leave the device
			// as it is rather than half-configure it.
			ERROR("ERROR: the parameter file '%s' cannot be used:\n"
					"  %s.\n"
					"No parameters were written. Save the file again with "
					"--saveparam\n"
					"(or the UI's \"Save system configuration to file\").\n",
					file, parser_last_error());
			fflush(stdout);
			this->file_invalid = true;
			e = ERR_ABORTED;
		}
		else {
			printf("Opened file '%s'. Size: %u bytes, format: %s.\n",
					file, (unsigned int) strlen(buffer),
					parser_format_to_str(format));
			fflush(stdout);

			// QUERIES array can hold queries that affect the param values.
			// A query is referenced inside a value by its NAME. Two forms
			// are supported for selecting the value by the chosen answer:
			//   legacy positional array, indexed by the answer number:
			//       "DATA": { "valve": [2000, 3500] }
			//   readable answer-keyed object, keyed by the answer text:
			//       "DATA": { "valve": { "Danfoss": 2000, "Sauer": 3500 } }
			// The keyed form is self-documenting and order-independent. If
			// the chosen answer's key is missing, that value is skipped with
			// a warning.
			parser_node_st obj = parser_find_child(root, "QUERIES");
			if (parser_node_is_valid(obj) &&
					parser_get_type(obj) == PARSER_ARRAY) {
				parser_node_st queries = obj;
				for (uint16_t i = 0; i < parser_array_get_size(queries); i++) {
					obj = parser_array_at(queries, i);
					query_st q;
					strcpy(q.name, "UNKNOWN");
					bool valid = true;
					parser_node_st name = parser_find_child(obj, "NAME");
					if (parser_node_is_valid(name)) {
						parser_get_string(name, q.name, sizeof(q.name));
					}
					else {
						valid = false;
					}
					parser_node_st question = parser_find_child(obj, "QUESTION");
					if (parser_node_is_valid(question)) {
						parser_get_string(question, q.question, sizeof(q.question));
					}
					else {
						valid = false;
					}
					parser_node_st answers = parser_find_child(obj, "ANSWERS");
					if (parser_node_is_valid(answers) &&
							parser_get_type(answers) == PARSER_ARRAY) {
						q.answer_count = parser_array_get_size(answers);
						for (uint16_t i = 0; i < q.answer_count; i++) {
							parser_array_get_string(answers,
									i, q.answers[i], sizeof(q.answers[i]));
						}

					}
					else {
						valid = false;
					}

					if (valid == false) {
						ERROR("ERROR in query '%s'. All values not implemented.\n\n",
								q.name);
					}
					else {
						bool already_answered = false;
						// check if query with this name was already asked
						for (uint32_t i = 0; i < uv_vector_size(&this->queries); i++) {
							query_st *qu = uv_vector_at(&this->queries, i);
							if (strcmp(qu->name, q.name) == 0) {
								already_answered = true;
								printf("Query '%s' was already answered with an answer no %i.\n",
										qu->name,
										qu->correct_answer + 1);
								break;
							}
						}
						if (already_answered == false) {
							// uv_stdin_getline() blocks for real user input
							// without halting the scheduler (so the GUI stays
							// live and can feed the answer via its log command
							// line)
							while (true) {
								PROMPT("\n\n "
										"User input requested: \n"
										"  ** %s **:\n",
										q.question);
								for (uint8_t i = 0; i < q.answer_count; i++) {
									PROMPT("    (%i): %s\n", i + 1, q.answers[i]);
								}

								char ans_str[128] = {};
								int32_t ans = 0;
								uv_stdin_getline(ans_str, sizeof(ans_str) - 1);
								if (sscanf(ans_str, " %d", &ans) < 1) {
									ans = 1;
								}

								if (ans < 1 || ans > q.answer_count) {
									PROMPTSTR("Answer out of bounds. Defaulting to 1.\n");
								}
								else {
									printf("Query '%s': selected (%i) %s\n",
											q.name, ans, q.answers[ans - 1]);
									q.correct_answer = ans - 1;
									break;
								}
							}

							uv_vector_push_back(&this->queries, &q);
						}
					}
				}
			}

			obj = parser_find_child(root, "DEVS");
			if (parser_node_is_valid(obj) &&
					parser_get_type(obj) == PARSER_ARRAY) {
				// new protocol where each device's settings are stored in a DEVS-array
				this->file_dev_count = parser_array_get_size(obj);
				if (loadparam_filter_active()) {
					char ids[256];
					loadparam_filter_str(ids, sizeof(ids));
					printf("The parameter file contains %u device(s). Loading only "
							"the ones with node id %s.\n",
							(unsigned int) this->file_dev_count, ids);
					fflush(stdout);
				}
				else if ((this->file_dev_count > 1) &&
						dev.system.forced_nodeid_set) {
					// a single node id cannot refer to any one device of a
					// multi-device file, see parse_dev
					WARNING("The parameter file contains %u devices.\n"
							"The selected node id 0x%x is ignored, each device is "
							"addressed with the node id from the parameter file.\n",
							(unsigned int) this->file_dev_count,
							(unsigned int) dev.system.forced_nodeid);
					fflush(stdout);
				}
				for (uint16_t i = 0; i < parser_array_get_size(obj); i++) {
					parser_node_st devnode = parser_array_at(obj, i);
					if (parser_node_is_valid(devnode)) {
						uv_errors_e de = parse_dev(devnode);
						if (de != ERR_SKIPPED) {
							e |= de;
						}
						else {
							// the user skipped this device: go on with the
							// next one, unless they skipped the whole file
						}
					}
					else {
						ERROR("Parsing DEVS array with index %i resulted in an invalid node\n", i);
					}
					if (e != ERR_NONE) {
						// a transfer to this device failed: stop the load
						break;
					}
					else if (this->skip_file) {
						if ((i + 1) < parser_array_get_size(obj)) {
							printf("Skipping the remaining %u device(s) of '%s'.\n",
									(unsigned int) (parser_array_get_size(obj) - i - 1),
									file);
							fflush(stdout);
						}
						break;
					}
					else {
						// next device
					}
				}
			}
			else {
				// deprecated database protocol, where only one device was
				// supported
				this->file_dev_count = 1;
				e = parse_dev(root);
				if (e == ERR_SKIPPED) {
					// the user skipped the file's only device, or it was not in
					// the node id list
					e = ERR_NONE;
				}
			}

			if ((e == ERR_NONE) && !this->skip_file &&
					loadparam_filter_active() && !this->nodeid_filter_matched) {
				char ids[256];
				loadparam_filter_str(ids, sizeof(ids));
				WARNING("No device with node id %s was found in '%s'.\n",
						ids, file);
				fflush(stdout);
			}

			if (e != ERR_NONE) {
				ERRORSTR("Error when fetching operator settings.\n"
						"Loading the parameters might have failed\n");
				fflush(stderr);
			}
		}
		free(buffer);
		this->current_file++;
		if (e != ERR_NONE) {
			// a CANopen transfer failed: stop processing further files
			break;
		}
	}

	// all parameters have been written: clear the "suppress emcy messages" flag
	// again on every device it was set on. Done before the parameters are stored
	// and the devices reset, so the flag is not persisted as suppressed.
	emcy_suppress_end();

	uv_errors_e ret = ERR_NONE;
	if (load_cancelled) {
		LOG_END();
		ERRORSTR("\nParameter loading was stopped by the user.\n"
				"The target device(s) may be left partially programmed and were\n"
				"NOT stored or reset.\n\n");
		fflush(stdout);
		ret = ERR_ABORTED;
	}
	else if (this->file_invalid) {
		// The parameter file could not be read at all, so nothing was written to
		// begin with: say that instead of blaming the bus, and do not claim the
		// device might be half programmed.
		LOG_END();
		ERRORSTR("\nERROR: Parameter loading stopped: the parameter file could "
				"not be read.\n"
				"Nothing was written to the device(s).\n\n");
		fflush(stdout);
	}
	else if (e != ERR_NONE) {
		// A CANopen read/write failed (after the SDO client's retries). Stop the
		// whole load: the target device(s) are only partially programmed, so do
		// not store the parameters or reset them.
		LOG_END();
		ERRORSTR("\nERROR: Parameter loading stopped due to a CANopen "
				"communication error.\n"
				"The target device(s) may be left partially programmed and were\n"
				"NOT stored or reset.\n\n");
		fflush(stdout);
	}
	// save the params to all devices, then reset them. Skipped in system-load
	// mode: there the caller stores and resets every device together once all
	// devices have been written.
	else if (!this->sys_load_mode) {
		for (uint8_t i = 0; i < this->dev_count; i++) {
			uint8_t nodeid = this->modified_dev_nodeids[i];
			LOG("Saving the parameters to dev 0x%x...", nodeid);
			ret |= loadparam_sdo_store_params(nodeid,
					MEMORY_ALL_PARAMS);
			if (ret == ERR_NONE) {
				// mark the successful CAN-bus store on the same line
				LOG_OK();
			}
			else {
				LOG_END();
			}
			uv_rtos_task_delay(300);
			if (ret == ERR_NONE) {
				printf("Resetting the device 0x%x...", nodeid);
				fflush(stdout);
				uv_canopen_nmt_master_send_cmd(nodeid,
						CANOPEN_NMT_CMD_RESET_NODE);
				// the reset is a fire-and-forget NMT broadcast; confirm it was
				// sent on the same line
				printf(PRINT_BOLDGREEN " OK\n" PRINT_RESET);
				fflush(stdout);
			}
			else {
				printf(PRINT_YELLOW
					   "The device 0x%x was not reset due to errors. \n"
						"Manual reset is necessary.\n\n"
					   PRINT_RESET,
						nodeid);
				fflush(stdout);
			}
		}
	}

	// the load succeeded only if no parameter transfer and no store/reset failed
	this->success = (e == ERR_NONE) && (ret == ERR_NONE);
	this->finished = true;
}


bool loadparam_can_if_mismatch(device_st *device,
		uint32_t *file_if, uint32_t *dev_if) {
	uint32_t fif = 0;
	uint32_t did = 0;
	bool file_known = false;

	if ((device != NULL) && (strlen(device->param_file) != 0)) {
		// read into a heap buffer (this runs on the UI thread, so avoid a
		// large variable-length array on the stack)
		char *buffer = NULL;
		parser_node_st root = parser_read_file(device->param_file, &buffer);
		if (!parser_node_is_valid(root)) {
			// say so here already: this check runs before the load is started,
			// so it is the first place the user can be told the file is broken
			WARNING("The parameter file '%s' cannot be used: %s.\n",
					device->param_file, parser_last_error());
			fflush(stdout);
		}
		else {
			// the param file stores its CAN IF VERSION inside the DEVS array
			// (one object per device); fall back to the top level for the
			// deprecated single-device format
			parser_node_st devobj = parser_node_invalid();
			parser_node_st devs = parser_find_child(root, "DEVS");
			if (parser_node_is_valid(devs) &&
					(parser_get_type(devs) == PARSER_ARRAY)) {
				int32_t cnt = parser_array_get_size(devs);
				// prefer the entry matching this device's node id
				for (int32_t i = 0; (i < cnt) && !parser_node_is_valid(devobj); i++) {
					parser_node_st d = parser_array_at(devs, i);
					parser_node_st nid = parser_find_child(d, "NODEID");
					if (parser_node_is_valid(nid) && ((uint8_t) parser_get_int(nid)
							== device->nodeid)) {
						devobj = d;
					}
				}
				if (!parser_node_is_valid(devobj) && (cnt > 0)) {
					devobj = parser_array_at(devs, 0);
				}
			}
			else {
				devobj = root;
			}

			if (parser_node_is_valid(devobj)) {
				parser_node_st cif = parser_find_child(devobj, "CAN IF VERSION");
				if (parser_get_type(cif) == PARSER_INT) {
					fif = parser_get_int(cif);
					file_known = true;
				}
			}
		}
		free(buffer);
	}

	// read the device's current CAN IF version over the bus
	did = find_read_device_revision(device);

	if (file_if != NULL) {
		*file_if = fif;
	}
	if (dev_if != NULL) {
		*dev_if = did;
	}

	// only a mismatch when both values are known and they differ
	return file_known && (did != 0) && (fif != did);
}


// Loads *device*'s database, looks up its EMCY-suppress object and writes *value*
// (1 = suppress, 0 = re-enable) to it on the device. *out*, when not NULL,
// receives the object's location so the caller can write it again later without
// reloading the database. Returns true when the device has the object.
static bool loadparam_emcy_suppress_device(device_st *device, uint32_t value,
		emcy_suppress_st *out) {
	bool ret = false;
	if ((device != NULL) && (strlen(device->filepath) != 0) &&
			(device->nodeid != 0) && load_device_db(device)) {
		emcy_suppress_st s = { };
		if (emcy_suppress_find(&s)) {
			(void) emcy_suppress_write(&s, device->nodeid, value);
			if (out != NULL) {
				*out = s;
			}
			ret = true;
		}
		else {
			// nothing to suppress with: say so and let the load go on, the device's
			// parameters are loadable regardless
			WARNING("Device '%s' (node 0x%x) defines no \"suppress emcy messages\" "
					"parameter.\nIts parameters are loaded without suppressing EMCY "
					"messages.\n",
					device->name, (unsigned int) device->nodeid);
			fflush(stdout);
		}
		db_deinit();
	}
	return ret;
}


// Sets the log frame title (no-op when the UI is not compiled in).
static void loadparam_set_title(const char *title) {
#if CONFIG_UI
	uvui_set_log_title(title);
#else
	(void) title;
#endif
}

static void loadparam_reset_title(void) {
#if CONFIG_UI
	uvui_reset_log_title();
#endif
}


// Target list for the asynchronous system parameter load.
static device_st *async_sys_devs[SYSTEM_DEV_MAX_COUNT];
static uint8_t async_sys_count;
static volatile bool async_sys_finished = true;


bool loadparam_load_system_is_finished(void) {
	return async_sys_finished;
}


void loadparam_system(device_st **devices, uint8_t count) {
	uint8_t n = (count < SYSTEM_DEV_MAX_COUNT) ? count : SYSTEM_DEV_MAX_COUNT;
	emcy_suppress_st emcy[SYSTEM_DEV_MAX_COUNT] = { };
	bool has_emcy[SYSTEM_DEV_MAX_COUNT] = { };
	bool written[SYSTEM_DEV_MAX_COUNT] = { };
	bool load[SYSTEM_DEV_MAX_COUNT] = { };
	uint8_t total = 0;

	uv_can_set_up(false);

	// Phase 1: suppress EMCY messages on every device before any parameter is
	// written, so no device emits EMCY warnings while another is being changed.
	// This is also where a device without bundled parameters drops out of the load.
	loadparam_set_title("Loading system: suppressing EMCY messages...");
	printf("Suppressing EMCY messages on all devices...\n");
	fflush(stdout);
	for (uint8_t i = 0; i < n; i++) {
		device_st *d = devices[i];
		if (d == NULL) {
			// nothing to load
		}
		else if (strlen(d->param_file) == 0) {
			WARNING("Device '%s' (node 0x%x) has no bundled parameters; "
					"skipping.\n", d->name, (unsigned int) d->nodeid);
			fflush(stdout);
		}
		else {
			load[i] = true;
			total++;
			has_emcy[i] = loadparam_emcy_suppress_device(d, 1, &emcy[i]);
		}
	}

	// Phase 2: write each device's parameters in turn (system-load mode skips the
	// per-device EMCY handling, store and reset done in the phases below). When a
	// device fails the user chooses whether the remaining devices are still loaded;
	// either way only the devices written so far are stored/reset below.
	bool aborted = false;
	uint8_t ok = 0;
	loadparam_sequence_begin();
	for (uint8_t i = 0; (i < n) && !aborted; i++) {
		device_st *d = devices[i];
		if (load[i]) {
			char title[256];
			const char *dname = (strlen(d->devname) > 0) ? d->devname : d->name;
			snprintf(title, sizeof(title),
					"Loading system: parameters to device %u/%u (%s)",
					(unsigned int) (i + 1), (unsigned int) n, dname);
			loadparam_set_title(title);
			printf("\nLoading parameters to node 0x%x from '%s'\n",
					(unsigned int) d->nodeid, d->param_file);
			fflush(stdout);
			written[i] = loadparam_load_device_ex(d, d->param_file, true);
			if (written[i]) {
				ok++;
			}
			else {
				ERROR("Loading the parameters to node 0x%x failed.\n",
						(unsigned int) d->nodeid);
				fflush(stdout);
				uint8_t remaining = (uint8_t) (n - i - 1);
				if ((remaining == 0) ||
						!loadparam_ask_continue(d->nodeid, remaining)) {
					aborted = true;
				}
			}
		}
	}
	loadparam_sequence_end();
	if (aborted) {
		ERRORSTR("System load stopped. The devices which were already written "
				"are stored and reset below.\n");
		fflush(stdout);
	}

	// Phase 3: re-enable EMCY messages now that all parameters are written, so the
	// suppressed state is not stored persistently in the next phase.
	for (uint8_t i = 0; i < n; i++) {
		device_st *d = devices[i];
		if ((d != NULL) && has_emcy[i]) {
			(void) emcy_suppress_write(&emcy[i], d->nodeid, 0);
		}
	}

	// Phase 4: store the parameters on every written device.
	loadparam_set_title("Loading system: storing parameters...");
	for (uint8_t i = 0; i < n; i++) {
		device_st *d = devices[i];
		if ((d != NULL) && written[i]) {
			printf("Saving the parameters to dev 0x%x...\n",
					(unsigned int) d->nodeid);
			fflush(stdout);
			loadparam_sdo_store_params(d->nodeid, MEMORY_ALL_PARAMS);
			uv_rtos_task_delay(300);
		}
	}

	// Phase 5: reset every written device, as close to simultaneously as the bus
	// allows, so they all come back up together.
	loadparam_set_title("Loading system: resetting devices...");
	printf("Resetting all devices...\n");
	fflush(stdout);
	for (uint8_t i = 0; i < n; i++) {
		device_st *d = devices[i];
		if ((d != NULL) && written[i]) {
			uv_canopen_nmt_master_send_cmd(d->nodeid, CANOPEN_NMT_CMD_RESET_NODE);
		}
	}

	printf("\nLoaded parameters to %u/%u device(s).%s\n",
			(unsigned int) ok, (unsigned int) total,
			aborted ? " The load was aborted by the user." : "");
	fflush(stdout);

	loadparam_reset_title();
}


/// @brief: Task body running loadparam_system() off the UI thread.
static void loadparam_system_task(void *ptr) {
	loadparam_system(async_sys_devs, async_sys_count);
	async_sys_finished = true;
	uv_rtos_task_delete(NULL);
}


void loadparam_load_system_async(device_st **devices, uint8_t count) {
	if (count > SYSTEM_DEV_MAX_COUNT) {
		count = SYSTEM_DEV_MAX_COUNT;
	}
	for (uint8_t i = 0; i < count; i++) {
		async_sys_devs[i] = devices[i];
	}
	async_sys_count = count;
	// mark in-progress before the task starts so a caller can poll immediately
	async_sys_finished = false;
	uv_rtos_task_create(&loadparam_system_task, "loadsys_task",
			UV_RTOS_MIN_STACK_SIZE * 5, NULL, UV_RTOS_IDLE_PRIORITY + 1, NULL);
}
