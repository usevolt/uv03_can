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
#include <string.h>
#include <time.h>
#include "parser.h"
#include "saveparam.h"
#include "uvstdin.h"
#include "main.h"
#include "db.h"
#include "system.h"
#include "uvdev.h"
#if CONFIG_TARGET_WIN
#include "uv_win_compat.h"
#else
#include <libgen.h>
#endif

#define this (&dev.saveparam)


// <windows.h> (via the FreeRTOS Win32 port) defines ERROR as 0; undef it so
// this colored-print macro can be defined without a redefinition warning.
#undef ERROR
#define ERROR(str, ...) printf(PRINT_BOLDRED str PRINT_RESET, __VA_ARGS__)
#define ERRORSTR(str) printf(PRINT_BOLDRED str PRINT_RESET)
#define WARNING(str, ...) printf(PRINT_BOLDYELLOW str PRINT_RESET, __VA_ARGS__)
#define WARNINGSTR(str) printf(PRINT_BOLDYELLOW str PRINT_RESET)


void saveparam_step(void *dev);




bool cmd_saveparamall(const char *arg) {
	bool ret = cmd_saveparam(arg);
	this->all = true;
	return ret;
}


bool cmd_saveparam(const char *arg) {
	bool ret = true;
	this->all = false;

	if (!arg) {
		ERRORSTR("ERROR: Give filepath to the file where the parameters are stored.\n");
	}
	else if (!db_is_loaded(&dev.db) && system_get_dev_count(&dev.system) == 0) {
		ERRORSTR("ERROR: Load a database with --db, or provide one or more device\n"
				"packages with --dev, in order to use the --saveparam command.\n");
	}
	else {
		printf("Parameter file '%s' selected\n", arg);
		strcpy(this->file, arg);
		if (db_is_loaded(&dev.db)) {
			this->nodeid = db_get_nodeid(&dev.db);
		}
		add_task(saveparam_step);
		uv_can_set_up(false);
	}

	return ret;
}


/// @brief: fetches the CANopen parameter from the device and writes it into
/// the document
static uv_errors_e param_add_obj(parser_writer_st *dest, db_obj_st *obj, char *info_str) {
	uv_errors_e ret = ERR_NONE;
	char bfr[20240] = {};
	parser_writer_st writer;
	// we create the object as a document of it's own. Since a document itself
	// wraps the data inside an object, we dont need to create an additional
	// object for the data
	parser_writer_init(&writer, bfr, sizeof(bfr), dest->format);
	if (info_str != NULL && strlen(info_str) != 0) {
		parser_writer_add_string(&writer, "INFO", info_str);
	}
	parser_writer_add_int_hex(&writer, "MAININDEX", obj->obj.main_index);
	if (CANOPEN_IS_INTEGER(obj->obj.type)) {
		parser_writer_add_int(&writer, "SUBINDEX", obj->obj.sub_index);
	}
	char type[64];
	db_type_to_str(obj->obj.type, type);
	parser_writer_add_string(&writer, "TYPE", type);

	LOG("Reading %s (0x%x)...",
			info_str,
			obj->obj.main_index);

	if (CANOPEN_IS_ARRAY(obj->obj.type)) {
		uint32_t arr_len = 0;
		// fetch the array length
		ret = uv_canopen_sdo_read(db_get_nodeid(&dev.db),
				obj->obj.main_index, 0, CANOPEN_SIZEOF(obj->obj.type), &arr_len);
		if (ret == ERR_NONE) {
			// fetch all the elements
			parser_writer_begin_array(&writer, "DATA");
			db_array_child_st *child = obj->child_ptr;
			for (uint32_t i = 0; i < arr_len; i++) {
				uint32_t data = 0;
				ret = uv_canopen_sdo_read(db_get_nodeid(&dev.db),
						obj->obj.main_index, i + 1, CANOPEN_SIZEOF(obj->obj.type), &data);
				if (ret != ERR_NONE) {
					break;
				}
				else {
					LOG("Reading %s (0x%x) [%u/%u]...",
							info_str, obj->obj.main_index, i + 1, arr_len);
					uv_errors_e e = parser_writer_begin_object(&writer, NULL);
					// arrays defined without "data" entries in the database
					// have no children, i.e. no per-element names
					if (child) {
						e |= parser_writer_add_string(&writer, "INFO",
												 dbvalue_get_string(&child->name));
					}
					e |= parser_writer_add_int(&writer, "SUBINDEX", i + 1);
					if ((child &&
							child->numsys == DB_OBJ_NUMSYS_HEX) ||
							(!child &&
								obj->numsys == DB_OBJ_NUMSYS_HEX)) {
						e |= parser_writer_add_int_hex(&writer, "DATA", data);
					}
					else {
						e |= parser_writer_add_int(&writer, "DATA", data);
					}
					e |= parser_writer_end_object(&writer);
					if (e != ERR_NONE) {
						ERROR("Parameter '%s' too large to fit to buffer",
							  info_str);
					}
					if (child) {
						// stop after the last element the database defines
						child = child->next_sibling;
						if (!child) {
							break;
						}
					}
				}
			}
			parser_writer_end_array(&writer);
		}
	}
	else if (CANOPEN_IS_STRING(obj->obj.type)) {
		// string type objects are of variable length. Try to read the maximum length,
		// The INITIATE_DOMAIN_UPLOAD request should scale the read length
		// to the string size.
		unsigned int size = 65536;
		char *str = malloc(size);
		memset(str, 0, size);
		ret = uv_canopen_sdo_read(db_get_nodeid(&dev.db), obj->obj.main_index,
				0, size, str);
		if (ret == ERR_NONE) {
			parser_writer_add_string(&writer, "DATA", str);
		}
		free(str);
	}
	else {
		// expedited objects
		int32_t data = 0;
		ret = uv_canopen_sdo_read(db_get_nodeid(&dev.db), obj->obj.main_index,
				obj->obj.sub_index, CANOPEN_SIZEOF(obj->obj.type), &data);
		if (ret == ERR_NONE) {
			if (obj->numsys == DB_OBJ_NUMSYS_HEX) {
				parser_writer_add_int_hex(&writer, "DATA", data);
			}
			else {
				// write the received data to the document
				parser_writer_add_int(&writer, "DATA", data);
			}
		}
	}
	ret |= parser_writer_end(&writer);
	// append the temp document to the destination if everything was successful
	if (ret == ERR_NONE) {
		if (!parser_writer_array_append_doc(dest, bfr)) {
			ret |= ERR_ABORTED;
		}
	}

	if (ret != ERR_NONE) {
		LOG_END();
		ERROR("Error in obj 0x%x\n", obj->obj.main_index);
		LOG_SDO_ERROR();
	}
	else {
		// mark the successful CAN-bus read on the same line
		LOG_OK();
	}

	return ret;
}



/// @brief: Reads all parameters of the currently loaded database (dev.db) from
/// the device on the bus and writes them as a single object into the open DEVS
/// array of *json*. Returns the accumulated error status.
static uv_errors_e save_device(parser_writer_st *writer) {
	uv_errors_e e = ERR_NONE;

	int16_t can_if = -1;
	// CAN IF
	bool if_found = false;
	db_obj_st *if_obj = NULL;
	for (uint16_t i = 0; i < db_get_object_count(&dev.db); i++) {
		if_obj = db_get_obj(&dev.db, i);
		if (if_obj->obj_type == DB_OBJ_TYPE_IF_VERSION) {
			if (uv_canopen_sdo_read(db_get_nodeid(&dev.db), if_obj->obj.main_index, if_obj->obj.sub_index,
					CANOPEN_SIZEOF(if_obj->obj.type), &can_if) == ERR_NONE) {
				uv_errors_e e = db_check_can_if_version(&dev.db,
						db_get_revision_number(&dev.db), can_if,
						"database", "device", NULL);
				if (e == ERR_NONE) {
					if_found = true;
				}
			}
			else {
				LOG_SDO_ERROR();
				PROMPTSTR("ALERT: Could not read CAN interface version\n"
						"number from device.\n"
						"Press anything to continue...\n\n");
				uv_stdin_getchar();
				printf("User acknowledged: CAN IF version read failed\n");
			}
			break;
		}
	}
	if (!if_found) {
		PROMPTSTR("ALERT: CAN interface version number not defined.\n"
				"The database of device software does not define\n"
				"CAN interface version number. Parameter saving might result\n"
				"in undefined behaviour.\n\n"
				"Press anything to continue...\n\n");
		uv_stdin_getchar();
		printf("User acknowledged: CAN IF version not defined\n");
	}


	e |= parser_writer_begin_object(writer, NULL);

	if (if_found) {
		e |= parser_writer_add_int(writer, "CAN IF VERSION", can_if);
		e |= parser_writer_add_int_hex(writer, "CAN IF MINDEX", if_obj->obj.main_index);
		e |= parser_writer_add_int(writer, "CAN IF SINDEX", if_obj->obj.sub_index);
		e |= parser_writer_add_string(writer, "CAN IF TYPE", if_obj->type_str);
	}

	// the time the parameters were saved, in this computer's local time
	char date[32] = "";
	time_t now = time(NULL);
	struct tm *tm = localtime(&now);
	if (tm != NULL) {
		strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", tm);
	}
	e |= parser_writer_add_string(writer, "DATE", date);

	e |= parser_writer_add_int_hex(writer, "NODEID", db_get_nodeid(&dev.db));

	char devname[256] = { };
	uv_canopen_sdo_read(db_get_nodeid(&dev.db),
			CONFIG_CANOPEN_DEVNAME_INDEX, 0,
			sizeof(devname), devname);
	e |= parser_writer_add_string(writer, "DEVNAME", devname);

	e |= parser_writer_begin_array(writer, "PARAMS");

	db_obj_st obj;

	// CANopen fields that are not found from the database file. Each read stops
	// the chain on the first failure (e != ERR_NONE) so a CANopen error aborts the
	// save instead of producing a half-read file.
	if (this->all) {
		// nodeid
		if (e == ERR_NONE) {
			obj.obj.main_index = CONFIG_CANOPEN_NODEID_INDEX;
			obj.obj.sub_index = 0;
			obj.obj.type = CANOPEN_UNSIGNED8;
			e |= param_add_obj(writer, &obj, "nodeid");
		}

		if (e == ERR_NONE) {
			obj.obj.main_index = CONFIG_CANOPEN_BAUDRATE_INDEX;
			obj.obj.sub_index = 0;
			obj.obj.type = CANOPEN_UNSIGNED32;
			e |= param_add_obj(writer, &obj, "baudrate");
		}

		// heartbeat producer time ms
		if (e == ERR_NONE) {
			obj.obj.main_index = CONFIG_CANOPEN_PRODUCER_HEARTBEAT_INDEX;
			obj.obj.sub_index = 0;
			obj.obj.type = CANOPEN_UNSIGNED16;
			e |= param_add_obj(writer, &obj, "heartbeat producer");
		}

		// heartbeat consumer is not a mandatory field on the device, so a read
		// failure here must not abort the save: its result is intentionally
		// ignored rather than accumulated into *e*.
		if (e == ERR_NONE) {
			obj.obj.main_index = CONFIG_CANOPEN_CONSUMER_HEARTBEAT_INDEX;
			obj.obj.type = CANOPEN_ARRAY32;
			(void) param_add_obj(writer, &obj, "heartbeat consumer");
		}

		// rxpdo's
		for (uint32_t i = 0; (i < db_get_rxpdo_count(&dev.db)) &&
				(e == ERR_NONE); i++) {
			obj.obj.main_index = CONFIG_CANOPEN_RXPDO_COM_INDEX + i;
			obj.obj.type = CANOPEN_ARRAY32;
			char str[64];
			sprintf(str, "rxpdo %i com", i);
			e |= param_add_obj(writer, &obj, str);

			if (e == ERR_NONE) {
				obj.obj.main_index = CONFIG_CANOPEN_RXPDO_MAP_INDEX + i;
				obj.obj.type = CANOPEN_ARRAY32;
				sprintf(str, "rxpdo %i map", i);
				e |= param_add_obj(writer, &obj, str);
			}
		}

		// txpdo's
		for (uint32_t i = 0; (i < db_get_txpdo_count(&dev.db)) &&
				(e == ERR_NONE); i++) {
			obj.obj.main_index = CONFIG_CANOPEN_TXPDO_COM_INDEX + i;
			obj.obj.type = CANOPEN_ARRAY32;
			char str[64];
			sprintf(str, "txpdo %i com", i);
			e |= param_add_obj(writer, &obj, str);

			if (e == ERR_NONE) {
				obj.obj.main_index = CONFIG_CANOPEN_TXPDO_MAP_INDEX + i;
				obj.obj.type = CANOPEN_ARRAY32;
				sprintf(str, "txpdo %i map", i);
				e |= param_add_obj(writer, &obj, str);
			}
		}
	}

	// fetch the active operator and the operator count
	uint32_t current_op = 0;
	uint32_t op_count = 0;
	db_obj_st *opdb_obj = NULL;
	for (uint32_t i = 0; (i < db_get_object_count(&dev.db)) &&
			(e == ERR_NONE); i++) {
		db_obj_st *o = db_get_obj(&dev.db, i);
		if (o->obj_type == DB_OBJ_TYPE_CURRENT_OP) {
			e |= uv_canopen_sdo_read(db_get_nodeid(&dev.db), o->obj.main_index,
					o->obj.sub_index, CANOPEN_SIZEOF(o->obj.type), &current_op);
		}
		else if (o->obj_type == DB_OBJ_TYPE_OP_COUNT) {
			e |= uv_canopen_sdo_read(db_get_nodeid(&dev.db), o->obj.main_index,
					o->obj.sub_index, CANOPEN_SIZEOF(o->obj.type), &op_count);
		}
		else if (o->obj_type == DB_OBJ_TYPE_OPDB) {
			opdb_obj = o;
		}
		else {

		}
	}

	if (op_count > 0 && opdb_obj != NULL) {
		// end PARAMS array
		e |= parser_writer_end_array(writer);

		// multiple operators found on the device. group all the parameters
		// operator-wise in an array of objects.
		e |= parser_writer_begin_array(writer, "OPERATORS");

		for (uint32_t i = 0; (i < op_count) && (e == ERR_NONE); i++) {
			// change the operator on the device
			uint32_t val = i + 1;
			LOG("Changing active operator to op %u...", val);
			e |= uv_canopen_sdo_write(db_get_nodeid(&dev.db), opdb_obj->obj.main_index,
					1, CANOPEN_SIZEOF(opdb_obj->obj.type), &val);
			if (e == ERR_NONE) {
				// mark the successful CAN-bus write on the same line
				LOG_OK();
			}
			// wait for the device to switch the operator before reading params
			uv_rtos_task_delay(500);
			LOG("Saving parameters for operator %u", val);

			e |= parser_writer_begin_array(writer, NULL);
			for (int32_t i = 0; (i < db_get_object_count(&dev.db)) &&
					(e == ERR_NONE); i++) {
				obj = *db_get_obj(&dev.db, i);
				char *objname = dbvalue_get_string(&obj.name);
				if (obj.obj_type == DB_OBJ_TYPE_NONVOL_PARAM) {
					if (dev.argv_count != 0) {
						// if additional arguments are given, these are parsed as main indexes or names
						// for the parameters that are saved
						for (uint16_t i = 0; i < dev.argv_count; i++) {
							uint16_t mindex = strtol(dev.nonopt_argv[i], NULL, 0);
							char *name = dev.nonopt_argv[i];
							if ((strcmp(objname, name) == 0) ||
									(mindex == obj.obj.main_index)) {
								e |= param_add_obj(writer, &obj, objname);
								break;
							}
						}
					}
					else {
						// no additional arguments given, just save all nonvol parameters
						e |= param_add_obj(writer, &obj, objname);
					}
				}
			}
			// end PARAMS array on OP
			e |= parser_writer_end_array(writer);
		}
		// end OPERATORS array
		e |= parser_writer_end_array(writer);

		// add current op field
		e |= parser_writer_add_int(writer, "CURRENT_OP", current_op);

		// add opdb information
		e |= parser_writer_add_int(writer, "OPDB_MAININDEX", opdb_obj->obj.main_index);
		char str[128];
		db_type_to_str(opdb_obj->obj.type, str);
		e |= parser_writer_add_string(writer, "OPDB_TYPE", str);

		// lastly set the current operator back to the default one on the device.
		// Skipped on error: a failed bus would not accept it anyway.
		if (e == ERR_NONE) {
			uint32_t val = current_op + 1;
			e |= uv_canopen_sdo_write(db_get_nodeid(&dev.db), opdb_obj->obj.main_index,
					1, CANOPEN_SIZEOF(opdb_obj->obj.type), &val);
		}
	}
	else {
		// current_op and op_count parameters could not be found.
		// Thus just load all the parameters as-is.
		for (int32_t i = 0; (i < db_get_object_count(&dev.db)) &&
				(e == ERR_NONE); i++) {
			obj = *db_get_obj(&dev.db, i);

			if (obj.obj_type == DB_OBJ_TYPE_NONVOL_PARAM) {
				char *objname = dbvalue_get_string(&obj.name);
				if (dev.argv_count != 0) {
					// if additional arguments are given, these are parsed as main indexes or names
					// for the parameters that are saved
					for (uint16_t i = 0; i < dev.argv_count; i++) {
						if ((strcmp(objname, dev.nonopt_argv[i]) == 0) ||
								(strtol(dev.nonopt_argv[i], NULL, 0) == obj.obj.main_index)) {
							e |= param_add_obj(writer, &obj, objname);
						}
					}
				}
				else {
					// no additional arguments given, just save all nonvol parameters
					e |= param_add_obj(writer, &obj, objname);
				}
			}
		}
		// end PARAMS array
		e |= parser_writer_end_array(writer);
	}

	// end DEV object
	e |= parser_writer_end_object(writer);

	if (opdb_obj == NULL || op_count == 0) {
		WARNINGSTR("\nWARNING: Operator database parameter or operator count parameter not\n"
				"found on the device. All parameters were saved in PARAMS array.\n\n");
		fflush(stdout);
	}

	return e;
}


/// @brief: Loads the database from the .uvdev package at *uvdev_path* into
/// dev.db, then saves that device into the open DEVS array of *json*. The
/// package's database "content" includes are resolved relative to the package
/// root, so the load is performed with the working directory temporarily
/// changed into the extracted package, mirroring how the database is loaded
/// during the firmware build.
static uv_errors_e save_device_from_uvdev(parser_writer_st *writer, const char *uvdev_path,
		uint8_t nodeid) {
	uv_errors_e ret = ERR_NONE;
	uvdev_st pkg;

	if (!uvdev_open(&pkg, uvdev_path)) {
		ret = ERR_ABORTED;
	}
	else if (strlen(pkg.database) == 0) {
		ERROR("Device package '%s' has no DATABASE entry in its uvdev.json "
				"manifest.\n", uvdev_path);
		uvdev_close(&pkg);
		ret = ERR_ABORTED;
	}
	else {
		char cwd[1024] = {};
		bool loaded = false;
		if (getcwd(cwd, sizeof(cwd)) != NULL &&
				chdir(pkg.dir) == 0) {
			loaded = cmd_db(pkg.database);
			// override the package's default node id with the device's actual
			// one (e.g. one given on the command line or discovered on the bus)
			if (loaded && (nodeid != 0)) {
				db_set_nodeid_force(&dev.db, nodeid);
			}
			// restore the original working directory before writing anything
			if (chdir(cwd)) {
				// ignore; cwd should always be restorable
			}
		}
		else {
			ERROR("Failed to enter the extracted package directory for '%s'.\n",
					uvdev_path);
		}

		if (loaded) {
			printf("Saving parameters for device '%s' (node 0x%x)\n",
					uvdev_path, db_get_nodeid(&dev.db));
			ret = save_device(writer);
		}
		else {
			ERROR("Failed to load the database '%s' from package '%s'.\n",
					pkg.database, uvdev_path);
			ret = ERR_ABORTED;
		}
		uvdev_close(&pkg);
	}

	return ret;
}


bool saveparam_save_device(device_st *device, const char *file) {
	bool ret = false;
	if ((device == NULL) || (file == NULL) || (strlen(file) == 0)) {
		ERRORSTR("ERROR: saveparam_save_device: no device or file given.\n");
	}
	else if (strlen(device->filepath) == 0) {
		ERRORSTR("ERROR: the device has no configuration package, cannot read its\n"
				"object dictionary to save parameters. Assign a .uvdev file first.\n");
	}
	else {
		uv_can_set_up(false);
		// build the whole document in memory first; only write the output file
		// once every parameter was read without a CANopen error.
		static char param_buffer[65536 * 16] = {};
		parser_writer_st writer;
		// the output format follows the extension of the output file
		parser_formats_e format = parser_format_from_filename(file);
		uv_errors_e e = ERR_NONE;
		e |= parser_writer_init(&writer, param_buffer, sizeof(param_buffer), format);
		e |= parser_writer_begin_array(&writer, "DEVS");
		e |= save_device_from_uvdev(&writer, device->filepath, device->nodeid);
		e |= parser_writer_end_array(&writer);
		e |= parser_writer_end(&writer);
		LOG_END();

		if (e != ERR_NONE) {
			// a CANopen read failed (after retries). Stop without writing a
			// partial parameter file.
			ERRORSTR("ERROR: Parameter saving stopped: a CANopen read failed.\n"
					"No output file was written.\n");
			fflush(stdout);
		}
		else {
			if (!parser_write_file(file, param_buffer, format)) {
				ERROR("Failed creating the output file '%s'\n", file);
			}
			else {
				printf("All parameters stored successfully to '%s'\n", file);
				ret = true;
			}
			fflush(stdout);
		}
	}
	return ret;
}


// Arguments for the asynchronous single-device save task.
static device_st *async_save_device;
static char async_save_file[1024];

/// @brief: Task body running saveparam_save_device() off the UI thread.
static void saveparam_device_task(void *ptr) {
	saveparam_save_device(async_save_device, async_save_file);
	this->finished = true;
	uv_rtos_task_delete(NULL);
}

void saveparam_save_device_async(device_st *device, const char *file) {
	async_save_device = device;
	strncpy(async_save_file, (file != NULL) ? file : "",
			sizeof(async_save_file) - 1);
	async_save_file[sizeof(async_save_file) - 1] = '\0';
	// mark in-progress before the task starts so a caller can poll immediately
	this->finished = false;
	uv_rtos_task_create(&saveparam_device_task, "saveparam_task",
			UV_RTOS_MIN_STACK_SIZE * 5, NULL, UV_RTOS_IDLE_PRIORITY + 1, NULL);
}


void saveparam_step(void *ptr) {
	this->finished = false;
	this->progress = 0;
	fflush(stdout);

	// build the whole document in memory first; only write the output file once
	// every parameter was read without a CANopen error.
	// large enough to hold all devices of a system in one document
	static char param_buffer[65536 * 16] = {};
	parser_writer_st writer;
	// the output format follows the extension of the output file
	parser_formats_e format = parser_format_from_filename(this->file);
	uv_errors_e e = ERR_NONE;
	e |= parser_writer_init(&writer, param_buffer, sizeof(param_buffer), format);

	e |= parser_writer_begin_array(&writer, "DEVS");

	if (db_is_loaded(&dev.db)) {
		// a single database was given with --db: save just that device
		e |= save_device(&writer);
	}
	else {
		// no --db given: save every device package provided with --dev,
		// each into its own object in the DEVS array. A read failure on one
		// device stops the whole save.
		for (uint8_t i = 0; i < system_get_dev_count(&dev.system); i++) {
			device_st *d = system_get_dev(&dev.system, i);
			e |= save_device_from_uvdev(&writer, d->filepath, d->nodeid);
			if (e != ERR_NONE) {
				break;
			}
		}
	}

	// end DEVS array
	e |= parser_writer_end_array(&writer);

	// end the whole document
	e |= parser_writer_end(&writer);

	LOG_END();

	if (e != ERR_NONE) {
		// a CANopen read failed (after retries). Stop without writing a partial
		// parameter file so the user does not mistake it for a complete backup.
		ERRORSTR("ERROR: Parameter saving stopped: a CANopen read failed.\n"
				"No output file was written.\n\n");
		fflush(stdout);
	}
	else {
		if (!parser_write_file(this->file, param_buffer, format)) {
			ERROR("Failed creating the output file '%s'\n", this->file);
			fflush(stdout);
		}
		else {
			printf("All parameters stored successfully to '%s'\n", this->file);
			fflush(stdout);
		}
	}
	this->finished = true;
}







