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


#include "system.h"
#include "main.h"
#include "uvdev.h"
#include "db.h"
#include "archive.h"
#include <string.h>
#include <ctype.h>
#include <fcntl.h>
#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include "parser.h"
#include "ui/uv_uifileedit.h"
#include "commands.h"
#include "joystick.h"

// Platform null device, used to silence a child command's stdout.
#if CONFIG_TARGET_WIN
#define NULL_DEVICE		"NUL"
#else
#define NULL_DEVICE		"/dev/null"
#endif


/// @brief: Derives a human readable name from a file path by taking the file
/// name and stripping any directory prefix and file extension.
static void name_from_path(const char *filepath, char *dest, size_t dest_len) {
	// find the start of the file name (after the last '/')
	const char *base = strrchr(filepath, '/');
	base = (base != NULL) ? base + 1 : filepath;

	strncpy(dest, base, dest_len - 1);
	dest[dest_len - 1] = '\0';

	// strip the file extension, if any
	char *dot = strrchr(dest, '.');
	if (dot != NULL) {
		*dot = '\0';
	}
}


void system_reset(system_st *this) {
	memset(this, 0, sizeof(*this));
}


// The temporary directories this run created: the ones the loaded .uvsys packages
// were extracted into, plus whatever system_mktempdir() was asked for elsewhere
// (the packages the server files window downloads). The extraction dirs hold the
// .uvdev files backing the loaded devices (device->filepath points into them), so
// they must outlive the devices. Because loading a system file appends to (rather
// than replaces) the device list, several may be alive at once; they are all
// removed at program exit.
#define SYSFILE_TMPDIR_MAX		16
static char sysfile_tmpdirs[SYSFILE_TMPDIR_MAX][1024];
static uint8_t sysfile_tmpdir_count;


// Removes a single extraction directory (best effort).
static void sysfile_rmdir(const char *dir) {
	archive_rmtree(dir);
}


// Removes every tracked extraction directory. Registered with atexit().
static void sysfile_remove_all_tmpdirs(void) {
	for (uint8_t i = 0; i < sysfile_tmpdir_count; i++) {
		sysfile_rmdir(sysfile_tmpdirs[i]);
	}
	sysfile_tmpdir_count = 0;
}


// Remembers a newly created extraction directory so it is cleaned up at exit.
static void sysfile_track_tmpdir(const char *dir) {
	if (sysfile_tmpdir_count < SYSFILE_TMPDIR_MAX) {
		strncpy(sysfile_tmpdirs[sysfile_tmpdir_count], dir, 1023);
		sysfile_tmpdirs[sysfile_tmpdir_count][1023] = '\0';
		sysfile_tmpdir_count++;
	}
}


// the working directory uvcan was started in
static char start_dir[1024];
// the path the file dialogs were last pointed at with system_set_dialog_dir()
static char dialog_dir[1024];


void system_save_start_dir(void) {
	if (getcwd(start_dir, sizeof(start_dir)) == NULL) {
		start_dir[0] = '\0';
	}
	else {
	}
}


const char *system_get_start_dir(void) {
	return start_dir;
}


void system_set_dialog_dir(const char *path) {
	snprintf(dialog_dir, sizeof(dialog_dir), "%s", (path != NULL) ? path : "");
	uv_uifiledialog_set_default_dir(path);
}


const char *system_get_dialog_dir(void) {
	return dialog_dir;
}


void system_init_tmp_cleanup(void) {
	// clean exits (the UI closing, exit(0)) remove the active extraction dirs
	atexit(&sysfile_remove_all_tmpdirs);

	// sweep leftover extraction dirs from an earlier run that skipped atexit
	// (a crash, or the HAL's _exit()-based SIGINT handler)
	archive_sweep_stale_tmpdirs();
}


void system_remove_tmpdirs(void) {
	sysfile_remove_all_tmpdirs();
}


bool system_mktempdir(const char *prefix, char *dest, size_t dest_len) {
	bool ret = archive_mktempdir(prefix, dest, dest_len);
	if (ret) {
		sysfile_track_tmpdir(dest);
	}
	else {
	}
	return ret;
}


// Returns the NODEID of a system manifest's DEVS entry *obj*. It is stored as a
// hexadecimal string ("0x7"), but a plain integer is accepted too. 0 when the
// entry has none.
static uint8_t sysfile_entry_nodeid(parser_node_st obj) {
	uint8_t nodeid = 0;
	parser_node_st nid = parser_find_child(obj, "NODEID");
	if (!parser_node_is_valid(nid)) {
		// no node id
	}
	else if (parser_get_type(nid) == PARSER_STRING) {
		char buf[16];
		parser_get_string(nid, buf, sizeof(buf));
		nodeid = (uint8_t) strtoul(buf, NULL, 0);
	}
	else if (parser_get_type(nid) == PARSER_INT) {
		nodeid = (uint8_t) parser_get_int(nid);
	}
	else {
		// unknown form: leave nodeid at 0
	}
	return nodeid;
}


static void device_assign_file(device_st *device, const char *filepath,
		uint8_t nodeid);


// Parses the DEVS array of an already-loaded system manifest (*manifest* is the
// manifest root) and adds one device per entry (or updates the one already at the
// entry's node id, so that no two devices share one), each from its UVDEV package
// (extracted under *tmpdir*) and initialized with the entry's NODEID. The entry's
// PARAM file (if any) is recorded on the device. Returns true when a valid DEVS
// array was found (even if empty).
static bool system_parse_sysfile(system_st *this, parser_node_st manifest,
		const char *tmpdir) {
	bool ret = false;
	parser_node_st devs = parser_find_child(manifest, "DEVS");
	if (!parser_node_is_valid(devs) || (parser_get_type(devs) != PARSER_ARRAY)) {
		PRINT("ERROR: the system file has no DEVS array.\n");
	}
	else {
		// the date the system file was saved on; files saved by an older uvcan
		// have none
		this->date[0] = '\0';
		parser_node_st date = parser_find_child(manifest, "DATE");
		if (parser_node_is_valid(date) && (parser_get_type(date) == PARSER_STRING)) {
			parser_get_string(date, this->date, sizeof(this->date));
		}
		printf("System file saved on %s\n",
				(strlen(this->date) != 0) ? this->date : "an unknown date");
		this->sysfile_dev_count = 0;
		for (uint8_t i = 0; i < this->dev_count; i++) {
			this->devs[i].in_sysfile = false;
		}

		unsigned int count = parser_array_get_size(devs);
		for (unsigned int i = 0; i < count; i++) {
			parser_node_st obj = parser_array_at(devs, i);
			if (!parser_node_is_valid(obj)) {
				continue;
			}

			// 0 means "read the default from the UVDEV package"
			uint8_t nodeid = sysfile_entry_nodeid(obj);

			// UVDEV package file name, relative to the extracted system package
			parser_node_st ud = parser_find_child(obj, "UVDEV");
			if (!parser_node_is_valid(ud) || (parser_get_type(ud) != PARSER_STRING)) {
				PRINT("System file device %u has no UVDEV package; skipping it.\n",
						i);
				continue;
			}
			char uvdev_name[512];
			parser_get_string(ud, uvdev_name, sizeof(uvdev_name));
			char uvdev_path[1600];
			snprintf(uvdev_path, sizeof(uvdev_path), "%s/%s", tmpdir, uvdev_name);

			if (nodeid == 0) {
				// needed for finding the device which is already at that node id
				nodeid = system_read_file_nodeid(uvdev_path);
			}

			device_st *added = system_find_device(this, nodeid);
			if (added != NULL) {
				// the node id is already in the system, e.g. found on the bus: give
				// that device the file's package. Its live state is kept.
				device_assign_file(added, uvdev_path, nodeid);
				added->thirdparty = false;
			}
			// otherwise add the device exactly like --dev does
			else if (system_add_device(this, uvdev_path, nodeid)) {
				added = &this->devs[this->dev_count - 1];
			}
			else {
				// the system is full
			}

			if (added != NULL) {
				added->in_sysfile = true;
				// record the saved parameter file (PARAM) for this device, if any,
				// so the UI can later offer to load it onto the online device
				added->param_file[0] = '\0';
				parser_node_st pf = parser_find_child(obj, "PARAM");
				if (parser_node_is_valid(pf) &&
						(parser_get_type(pf) == PARSER_STRING)) {
					char param_name[512];
					parser_get_string(pf, param_name, sizeof(param_name));
					snprintf(added->param_file, sizeof(added->param_file),
							"%s/%s", tmpdir, param_name);
				}
				printf("Loaded device '%s' (node 0x%x, version %s) from the "
						"system file.\n", uvdev_name, (unsigned int) added->nodeid,
						(strlen(added->conf_version) != 0) ?
								added->conf_version : "unknown");
				// remember the file's contents for the system tab
				if (this->sysfile_dev_count < SYSTEM_DEV_MAX_COUNT) {
					sysfile_dev_st *sd =
							&this->sysfile_devs[this->sysfile_dev_count++];
					snprintf(sd->uvdev, sizeof(sd->uvdev), "%.*s",
							(int) sizeof(sd->uvdev) - 1, uvdev_name);
					snprintf(sd->devname, sizeof(sd->devname), "%s",
							added->devname);
					snprintf(sd->version, sizeof(sd->version), "%s",
							added->conf_version);
					sd->nodeid = added->nodeid;
				}
				else {
				}
			}
			else {
				// keep going: a later entry may belong to a device already present
				PRINT("System is full; ignoring device '%s'.\n", uvdev_name);
			}
		}
		ret = true;
	}
	return ret;
}


bool system_set_file(system_st *this, const char *filepath) {
	bool ret = false;

	// NOTE: the existing devices are intentionally NOT cleared. The system file's
	// devices are merged, by node id, into whatever is already loaded.

	// .uvsys is a plain zip archive; extract it into a fresh temporary directory
	char tmpdir[1024];
	bool extracted = false;
	if (!archive_mktempdir("uvcan_uvsys", tmpdir, sizeof(tmpdir))) {
		PRINT("Failed to create a temporary directory for '%s'.\n", filepath);
	}
	else {
		extracted = true;
		if (!archive_extract(filepath, tmpdir)) {
			PRINT("Failed to extract '%s'. Is it a valid .uvsys package and is "
					"the extraction tool (unzip / tar) available?\n", filepath);
		}
		else {
			// read the system manifest. It can be written either in JSON or
			// in YAML, i.e. as uvsys.json, uvsys.yaml or uvsys.yml
			char manifest_path[1100];
			if (!parser_find_file(tmpdir, "uvsys",
					manifest_path, sizeof(manifest_path))) {
				PRINT("Package '%s' does not contain a uvsys.json manifest.\n",
						filepath);
			}
			else {
				char *data = NULL;
				parser_node_st manifest = parser_read_file(manifest_path, &data);
				if (parser_node_is_valid(manifest)) {
					ret = system_parse_sysfile(this, manifest, tmpdir);
				}
				else {
					PRINT("Failed to read the manifest '%s' of '%s'.\n",
							manifest_path, filepath);
				}
				free(data);
			}
		}
	}

	if (ret) {
		// keep the extraction alive (the device files live in it) and record the
		// system; the extraction is removed at program exit
		sysfile_track_tmpdir(tmpdir);
		strncpy(this->filepath, filepath, sizeof(this->filepath) - 1);
		this->filepath[sizeof(this->filepath) - 1] = '\0';
		name_from_path(filepath, this->name, sizeof(this->name));
		this->loaded = true;
		snprintf(this->extract_dir, sizeof(this->extract_dir), "%s", tmpdir);
		// a joystick configuration in the package replaces the one in use; the
		// UI (or *joystick*) starts the driver with it
		if (joystick_load_from_dir(tmpdir)) {
			PRINT("Loaded the joystick configuration from the system file.\n");
		}
		// The system package's own directory is where the user keeps this system's
		// files, so the UI's file dialogs should start there. It is the only hint
		// available when uvcan was started by double-clicking the .uvsys file: the
		// file manager runs it with a working directory of its own choosing.
		system_set_dialog_dir(filepath);
	}
	else if (extracted) {
		// nothing usable was loaded: drop the just-created extraction
		sysfile_rmdir(tmpdir);
	}
	else {
		// extraction directory was never created; nothing to clean up
	}

	return ret;
}


// The directory system_read_sysfile_params() extracted into last. Each call
// removes it and extracts into a fresh one, which takes over its slot in
// sysfile_tmpdirs, so reading system files over and over neither piles up
// directories nor runs out of slots, and nothing of an earlier package is left
// behind to be mistaken for the new one's. Removed at exit with the rest.
static char sysfile_params_dir[1024];


// Replaces the directory of system_read_sysfile_params() with a fresh one.
static bool sysfile_params_newdir(void) {
	char newdir[1024];
	bool ret = archive_mktempdir("uvcan_uvsys", newdir, sizeof(newdir));
	if (!ret) {
		// keep the old directory and its slot; the read fails
	}
	else if (strlen(sysfile_params_dir) == 0) {
		sysfile_track_tmpdir(newdir);
	}
	else {
		sysfile_rmdir(sysfile_params_dir);
		for (uint8_t i = 0; i < sysfile_tmpdir_count; i++) {
			if (strcmp(sysfile_tmpdirs[i], sysfile_params_dir) == 0) {
				snprintf(sysfile_tmpdirs[i], sizeof(sysfile_tmpdirs[i]), "%s",
						newdir);
			}
		}
	}
	if (ret) {
		snprintf(sysfile_params_dir, sizeof(sysfile_params_dir), "%s", newdir);
	}
	return ret;
}


uint8_t system_read_sysfile_params(const char *filepath,
		sysfile_param_st *dest, uint8_t max_count) {
	uint8_t count = 0;
	if (!sysfile_params_newdir()) {
		PRINT("Failed to create a temporary directory for '%s'.\n", filepath);
	}
	else if (!archive_extract(filepath, sysfile_params_dir)) {
		PRINT("Failed to extract '%s'. Is it a valid .uvsys package and is "
				"the extraction tool (unzip / tar) available?\n", filepath);
	}
	else {
		const char *tmpdir = sysfile_params_dir;
		char manifest_path[1100];
		if (!parser_find_file(tmpdir, "uvsys",
				manifest_path, sizeof(manifest_path))) {
			PRINT("Package '%s' does not contain a uvsys.json manifest.\n",
					filepath);
		}
		else {
			char *data = NULL;
			parser_node_st manifest = parser_read_file(manifest_path, &data);
			parser_node_st devs = parser_node_is_valid(manifest) ?
					parser_find_child(manifest, "DEVS") : manifest;
			if (!parser_node_is_valid(devs) ||
					(parser_get_type(devs) != PARSER_ARRAY)) {
				PRINT("Failed to read the device list of '%s'.\n", filepath);
			}
			else {
				unsigned int size = parser_array_get_size(devs);
				for (unsigned int i = 0; (i < size) && (count < max_count); i++) {
					parser_node_st obj = parser_array_at(devs, i);
					parser_node_st pf = parser_node_is_valid(obj) ?
							parser_find_child(obj, "PARAM") : obj;
					if (parser_node_is_valid(pf) &&
							(parser_get_type(pf) == PARSER_STRING)) {
						sysfile_param_st *e = &dest[count];
						memset(e, 0, sizeof(*e));
						e->nodeid = sysfile_entry_nodeid(obj);
						parser_get_string(pf, e->param_name,
								sizeof(e->param_name));
						snprintf(e->param_file, sizeof(e->param_file), "%s/%s",
								tmpdir, e->param_name);
						parser_node_st ud = parser_find_child(obj, "UVDEV");
						if (parser_node_is_valid(ud) &&
								(parser_get_type(ud) == PARSER_STRING)) {
							parser_get_string(ud, e->uvdev, sizeof(e->uvdev));
						}
						count++;
					}
					else {
						// a device saved without parameters
					}
				}
			}
			free(data);
		}
	}
	return count;
}


/// @brief: Normalizes an object name to its macro form (uppercase, spaces to
/// underscores), matching how the exporter derives index macro names.
static void normalize_objname(const char *name, char *dest, size_t len) {
	size_t i = 0;
	for (; (name[i] != '\0') && (i < len - 1); i++) {
		dest[i] = isspace((unsigned char) name[i]) ?
				'_' : toupper((unsigned char) name[i]);
	}
	dest[i] = '\0';
}


/// @brief: Reads the DEV_NAME object's default value from the currently loaded
/// database (dev.db) into *dest*, resolving it through the defines when it names
/// one. Leaves *dest* empty when no DEV_NAME object is found.
static void read_devname(char *dest, size_t len) {
	dest[0] = '\0';
	for (int32_t i = 0; i < db_get_object_count(&dev.db); i++) {
		db_obj_st *obj = db_get_obj(&dev.db, i);
		char norm[128];
		normalize_objname(dbvalue_get_string(&obj->name), norm, sizeof(norm));
		if (strcmp(norm, "DEV_NAME") == 0) {
			char *def = dbvalue_get_string(&obj->string_def);
			db_define_st *d = (def != NULL) ? db_define_find(&dev.db, def) : NULL;
			if ((d != NULL) && (d->type == DB_DEFINE_STRING)) {
				// the default names a string define, e.g. "DEV_NAME_PREFIX"
				strncpy(dest, d->str, len - 1);
			}
			else if (def != NULL) {
				// the default is a literal string
				strncpy(dest, def, len - 1);
			}
			else {
				// no default; leave empty
			}
			dest[len - 1] = '\0';
			break;
		}
	}
}


/// @brief: Loads the database of the .uvdev package at *filepath* into dev.db so
/// its identification fields can be read. The database's "content" includes are
/// resolved relative to the package root, so the load runs with the working
/// directory temporarily changed into the extracted package (mirroring the
/// firmware build). cmd_db's progress output is suppressed. Returns true on
/// success; the caller must db_deinit() once the fields have been read.
/// *version_out* receives the package version, *has_media_out* whether it
/// bundles a media directory and *has_esp32_out* whether it bundles ESP32
/// firmware; all may be NULL.
static bool load_uvdev_database(const char *filepath, char *version_out,
		size_t version_len, bool *has_media_out, bool *has_esp32_out) {
	bool ret = false;
	uvdev_st pkg;
	if (uvdev_open(&pkg, filepath)) {
		if ((version_out != NULL) && (version_len != 0)) {
			strncpy(version_out, pkg.version, version_len - 1);
			version_out[version_len - 1] = '\0';
		}
		// whether the package bundles a media directory (read from the manifest,
		// independent of whether the database below loads)
		if (has_media_out != NULL) {
			*has_media_out = (strlen(pkg.media) != 0);
		}
		if (has_esp32_out != NULL) {
			*has_esp32_out = (pkg.esp32_count != 0);
		}
		char cwd[1024] = {};
		if ((strlen(pkg.database) != 0) &&
				(getcwd(cwd, sizeof(cwd)) != NULL) &&
				(chdir(pkg.dir) == 0)) {
			// silence cmd_db's progress prints, irrelevant here
			fflush(stdout);
			int saved = dup(STDOUT_FILENO);
			int devnull = open(NULL_DEVICE, O_WRONLY);
			if (devnull >= 0) {
				dup2(devnull, STDOUT_FILENO);
			}

			ret = cmd_db(pkg.database);

			fflush(stdout);
			if (devnull >= 0) {
				dup2(saved, STDOUT_FILENO);
				close(devnull);
			}
			close(saved);
			if (chdir(cwd)) {
				// best effort; the original cwd should always be restorable
			}
		}
		uvdev_close(&pkg);
	}
	return ret;
}


/// @brief: Assigns *filepath* to *device*, deriving its file-based name and
/// reading the node id, CAN revision number, vendor id, product code and
/// DEV_NAME from the configuration file's DATABASE. When *nodeid* is non-zero it
/// overrides the node id read from the file.
static void device_assign_file(device_st *device, const char *filepath,
		uint8_t nodeid) {
	strncpy(device->filepath, filepath, sizeof(device->filepath) - 1);
	device->filepath[sizeof(device->filepath) - 1] = '\0';
	name_from_path(filepath, device->name, sizeof(device->name));

	device->devname[0] = '\0';
	device->revision = 0;
	device->vendor_id = 0;
	device->product_code = 0;
	device->nodeid = nodeid;
	device->default_nodeid = 0;
	device->has_media = false;
	device->has_esp32 = false;
	device->conf_version[0] = '\0';
	device->if_version_mindex = 0;
	device->if_version_sindex = 0;
	device->if_version_size = 0;
	// the device's own revision is read over the bus; reset it so it is re-read
	device->dev_revision = 0;

	if (load_uvdev_database(filepath, device->conf_version,
			sizeof(device->conf_version), &device->has_media,
			&device->has_esp32)) {
		device->revision = db_get_revision_number(&dev.db);
		device->vendor_id = db_get_vendor_id(&dev.db);
		device->product_code = db_get_product_code(&dev.db);
		// always record the file's default node id (for the "Default Node-ID"
		// display); only adopt it as the device's actual node id when the caller
		// did not pass an explicit one to keep
		device->default_nodeid = db_get_nodeid(&dev.db);
		if (nodeid == 0) {
			device->nodeid = db_get_nodeid(&dev.db);
		}
		read_devname(device->devname, sizeof(device->devname));
		// capture the CAN IF VERSION object's location so the device's own
		// revision can be read over the bus later (see find_read_device_revision)
		for (int32_t i = 0; i < db_get_object_count(&dev.db); i++) {
			db_obj_st *obj = db_get_obj(&dev.db, i);
			if (obj->obj_type == DB_OBJ_TYPE_IF_VERSION) {
				device->if_version_mindex = obj->obj.main_index;
				device->if_version_sindex = obj->obj.sub_index;
				device->if_version_size = CANOPEN_SIZEOF(obj->obj.type);
				break;
			}
		}
		// unload so the rest of the program still sees "no database loaded"
		// (e.g. saveparam's per-device .uvdev handling)
		db_deinit();
	}

	device->loaded = true;
}


bool system_add_device(system_st *this, const char *filepath, uint8_t nodeid) {
	bool ret = true;
	if (system_is_full(this)) {
		ret = false;
	}
	else {
		device_st *device = &this->devs[this->dev_count];
		memset(device, 0, sizeof(*device));
		device_assign_file(device, filepath, nodeid);
		this->dev_count++;
	}
	return ret;
}


device_st *system_find_device(system_st *this, uint8_t nodeid) {
	device_st *ret = NULL;
	if (nodeid != 0) {
		for (uint8_t i = 0; (i < this->dev_count) && (ret == NULL); i++) {
			if (this->devs[i].nodeid == nodeid) {
				ret = &this->devs[i];
			}
			else {
			}
		}
	}
	else {
	}
	return ret;
}


device_st *system_set_cmdline_dev_nodeid(system_st *this, uint8_t nodeid) {
	device_st *ret = NULL;
	if ((this->last_cmdline_dev != 0) &&
			(this->last_cmdline_dev <= this->dev_count)) {
		ret = &this->devs[this->last_cmdline_dev - 1];
		ret->nodeid = nodeid;
	}
	return ret;
}


void system_nodeids_save(system_st *this, system_nodeids_st *dest) {
	dest->count = this->dev_count;
	for (uint8_t i = 0; i < this->dev_count; i++) {
		dest->nodeids[i] = this->devs[i].nodeid;
	}
	db_get_nodeid_state(&dev.db, &dest->db_nodeid, &dest->db_nodeid_set,
			&dest->db_nodeid_forced);
	dest->forced_nodeid_set = this->forced_nodeid_set;
	dest->forced_nodeid = this->forced_nodeid;
	dest->forcenodeid = this->forcenodeid;
}


void system_nodeids_restore(system_st *this, const system_nodeids_st *src) {
	uint8_t count = (src->count < this->dev_count) ? src->count : this->dev_count;
	for (uint8_t i = 0; i < count; i++) {
		this->devs[i].nodeid = src->nodeids[i];
	}
	db_set_nodeid_state(&dev.db, src->db_nodeid, src->db_nodeid_set,
			src->db_nodeid_forced);
	this->forced_nodeid_set = src->forced_nodeid_set;
	this->forced_nodeid = src->forced_nodeid;
	this->forcenodeid = src->forcenodeid;
}


void system_apply_forced_nodeid(system_st *this, uint8_t start, uint8_t end,
		bool sysfile_only) {
	uint8_t count = 0;
	device_st *device = NULL;
	for (uint8_t i = start; i < end; i++) {
		if (!sysfile_only || this->devs[i].in_sysfile) {
			device = &this->devs[i];
			count++;
		}
		else {
		}
	}
	if (this->forcenodeid && (count > 0)) {
		if (count > 1) {
			printf(PRINT_BOLDYELLOW
					"WARNING: the node id forced on the command line (0x%x) cannot "
					"name any one of the %u devices; ignoring it. Each device is "
					"addressed with its own node id.\n" PRINT_RESET,
					(unsigned int) this->forced_nodeid,
					(unsigned int) count);
			fflush(stdout);
			// really drop the selection, so that nothing further down (e.g.
			// *loadparam* reprogramming a device's node id from its parameter
			// file) still acts on it. The command's own save/restore puts the
			// selection back once it is done.
			this->forced_nodeid_set = false;
			this->forcenodeid = false;
		}
		else {
			device->nodeid = this->forced_nodeid;
		}
	}
}


device_st *system_add_empty_device(system_st *this) {
	device_st *ret = NULL;
	if (!system_is_full(this)) {
		ret = &this->devs[this->dev_count];
		memset(ret, 0, sizeof(*ret));
		snprintf(ret->name, sizeof(ret->name), "Device %u",
				(unsigned int) (this->dev_count + 1));
		ret->loaded = false;
		this->dev_count++;
	}
	return ret;
}


device_st *system_add_found_device(system_st *this, uint8_t nodeid,
		uint32_t vendor_id, uint32_t product_code) {
	device_st *ret = NULL;
	if (!system_is_full(this)) {
		ret = &this->devs[this->dev_count];
		memset(ret, 0, sizeof(*ret));
		// no configuration file: the path stays empty and the user can assign
		// one later from the device tab
		ret->filepath[0] = '\0';
		snprintf(ret->name, sizeof(ret->name), "Node 0x%x",
				(unsigned int) nodeid);
		ret->nodeid = nodeid;
		ret->vendor_id = vendor_id;
		ret->product_code = product_code;
		// the device was just discovered on the bus; the caller (find_devices)
		// refines this to the device's actual NMT state right after
		ret->state = DEV_STATE_OP;
		// treat as loaded so the device tab shows the discovered identity (node
		// id, vendor id, product code) even though no file is attached yet
		ret->loaded = true;
		this->dev_count++;
	}
	return ret;
}


void system_clear_devices(system_st *this) {
	memset(this->devs, 0, sizeof(this->devs));
	this->dev_count = 0;
	this->last_cmdline_dev = 0;
}


bool system_remove_device(system_st *this, device_st *device) {
	bool ret = false;
	// locate the device inside the array so we know how many entries trail it
	uint8_t index = this->dev_count;
	for (uint8_t i = 0; i < this->dev_count; i++) {
		if (&this->devs[i] == device) {
			index = i;
			break;
		}
	}
	if (index < this->dev_count) {
		// shift the trailing devices down over the removed slot
		uint8_t trailing = this->dev_count - index - 1;
		if (trailing > 0) {
			memmove(&this->devs[index], &this->devs[index + 1],
					trailing * sizeof(this->devs[0]));
		}
		this->dev_count--;
		memset(&this->devs[this->dev_count], 0, sizeof(this->devs[0]));
		ret = true;
	}
	return ret;
}


void system_set_device_file(device_st *device, const char *filepath) {
	// A device that is live on the CAN bus (discovered by --find / "Search
	// devices", or otherwise seen) already knows its real node id. Assigning a
	// configuration file to it must NOT change that node id, even when the file's
	// DATABASE defines a default one — the file's default is only shown as the
	// "Default Node-ID" label. The node id is taken from the file only when the
	// device is offline (this also covers freshly created devices, which start
	// offline): those are devices we are configuring before they exist on the bus.
	uint8_t nodeid = (device->state != DEV_STATE_OFFLINE) ? device->nodeid : 0;
	device_assign_file(device, filepath, nodeid);
}


bool system_load_device_database(const device_st *device) {
	return (device != NULL) && (strlen(device->filepath) != 0) &&
			load_uvdev_database(device->filepath, NULL, 0, NULL, NULL);
}


uint8_t system_read_file_nodeid(const char *filepath) {
	uint8_t ret = 0;
	if ((filepath != NULL) && (strlen(filepath) != 0) &&
			load_uvdev_database(filepath, NULL, 0, NULL, NULL)) {
		ret = db_get_nodeid(&dev.db);
		// unload so the rest of the program still sees "no database loaded"
		db_deinit();
	}
	return ret;
}


bool path_ends_with(const char *path, const char *suffix) {
	bool ret = false;
	if ((path != NULL) && (suffix != NULL)) {
		size_t pl = strlen(path);
		size_t sl = strlen(suffix);
		if (sl <= pl) {
			ret = true;
			const char *p = path + (pl - sl);
			for (size_t i = 0; i < sl; i++) {
				if (tolower((unsigned char) p[i]) !=
						tolower((unsigned char) suffix[i])) {
					ret = false;
					break;
				}
			}
		}
	}
	return ret;
}


const char *cmdline_load_arg(const char *stored) {
	const char *ret = NULL;
	if ((stored != NULL) && (strlen(stored) != 0)) {
		// the file was attached to the option (e.g. "--loadbin=fw.bin")
		ret = stored;
	}
	else if (dev.argv_count > 0) {
		// fall back to the first non-option token so the space-separated form
		// ("--loadbin fw.bin") keeps working now that the option's argument is
		// optional (getopt does not attach a space-separated value to an
		// optional-argument long option)
		ret = dev.nonopt_argv[0];
	}
	else {
		// no file given at all: operate on the already-loaded --dev/--sys devices
	}
	return ret;
}


void system_clear_forced_nodeid(system_st *this) {
	this->forced_nodeid_set = false;
	this->forced_nodeid = 0;
	this->forcenodeid = false;
}


bool cmdline_load_arg_nodeid(const char *stored, char *path, size_t path_len,
		const char **file_out) {
	bool ret = true;
	const char *arg = cmdline_load_arg(stored);

	*file_out = NULL;
	path[0] = '\0';
	if (arg != NULL) {
		uint8_t nodeid = 0;
		if (!cmdline_parse_nodeid_arg(arg, path, path_len, &nodeid)) {
			printf(PRINT_BOLDRED
					"ERROR: invalid node id in '%s'; it must be in the range "
					"1..127 (0x1..0x7f).\n" PRINT_RESET, arg);
			ret = false;
		}
		else {
			if (nodeid != 0) {
				// the ':<nodeid>' suffix selects the node the same way the
				// *forcenodeid* command does
				commands_select_nodeid(nodeid, true);
				printf("Selected Node ID 0x%x\n", (unsigned int) nodeid);
			}
			if (strlen(path) != 0) {
				*file_out = path;
			}
			else {
				// nothing but the node id was given: operate on the devices
				// already loaded with --dev / --sys
			}
		}
	}
	else {
		// no file given at all
	}

	return ret;
}


bool cmd_system(const char *arg) {
	bool ret = system_set_file(&dev.system, arg);
	if (ret) {
		PRINT("System configuration file set to '%s'\n", arg);
	}
	return ret;
}


bool cmdline_parse_nodeid_arg(const char *arg, char *path, size_t path_len,
		uint8_t *nodeid_out) {
	bool ret = true;
	*nodeid_out = 0;
	// the node id, if any, follows the last colon; searching from the end keeps
	// a Windows drive-letter colon (e.g. "C:\...") from being mistaken for it
	const char *colon = strrchr(arg, ':');
	const char *path_end = arg + strlen(arg);
	if ((colon != NULL) && (colon[1] != '\0')) {
		char *numend = NULL;
		unsigned long parsed = strtoul(colon + 1, &numend, 0);
		if (*numend == '\0') {
			// the suffix is fully numeric: treat it as an explicit node id
			path_end = colon;
			if ((parsed >= 1) && (parsed <= 127)) {
				*nodeid_out = (uint8_t) parsed;
			}
			else {
				ret = false;
			}
		}
		else {
			// not a number: the colon belongs to the path, no node id given
		}
	}
	else {
		// no colon, or nothing after it: the whole argument is the path
	}

	size_t len = (size_t) (path_end - arg);
	if (len >= path_len) {
		len = path_len - 1;
	}
	memcpy(path, arg, len);
	path[len] = '\0';

	return ret;
}


bool cmdline_parse_nodeid_list(const char *arg, char *path, size_t path_len,
		uint8_t *nodeids, uint8_t max, uint8_t *count) {
	bool ret = true;
	uint8_t found[128] = { };
	uint8_t n = 0;
	*count = 0;

	// peel the numeric ':<nodeid>' suffixes off the end one at a time; the first
	// one which is not a number (e.g. a Windows drive letter's "C:\...") ends the
	// list and belongs to the path
	size_t len = strlen(arg);
	bool done = false;
	while (!done && ret) {
		const char *colon = NULL;
		for (size_t i = len; i > 0; i--) {
			if (arg[i - 1] == ':') {
				colon = &arg[i - 1];
				break;
			}
		}
		if ((colon == NULL) || ((size_t) (colon - arg) + 1 == len)) {
			// no colon, or nothing after it
			done = true;
		}
		else {
			char num[16] = { };
			size_t numlen = len - (size_t) (colon - arg) - 1;
			if (numlen >= sizeof(num)) {
				// too long to be a node id: part of the path
				done = true;
			}
			else {
				memcpy(num, colon + 1, numlen);
				char *numend = NULL;
				unsigned long parsed = strtoul(num, &numend, 0);
				if ((*numend != '\0') || (numend == num)) {
					// not a number: the colon belongs to the path
					done = true;
				}
				else if ((parsed < 1) || (parsed > 127)) {
					ret = false;
				}
				else {
					if (found[parsed] == 0) {
						if (n < max) {
							// collected last to first, reversed below
							nodeids[n++] = (uint8_t) parsed;
							found[parsed] = 1;
						}
						else {
							ret = false;
						}
					}
					len = (size_t) (colon - arg);
				}
			}
		}
	}

	if (ret) {
		for (uint8_t i = 0; i < n / 2; i++) {
			uint8_t t = nodeids[i];
			nodeids[i] = nodeids[n - 1 - i];
			nodeids[n - 1 - i] = t;
		}
		*count = n;
		if (len >= path_len) {
			len = path_len - 1;
		}
		memcpy(path, arg, len);
		path[len] = '\0';
	}
	else {
		path[0] = '\0';
	}

	return ret;
}


bool cmd_device(const char *arg) {
	char path[1024];
	uint8_t nodeid;

	if (!cmdline_parse_nodeid_arg(arg, path, sizeof(path), &nodeid)) {
		// an explicit node id was given but it is out of range
		PRINT(PRINT_BOLDRED
				"ERROR: invalid node id in device '%s'; it must be in the range "
				"1..127 (0x1..0x7f). Ignoring this device.\n"
				PRINT_RESET, arg);
	}
	else if (system_add_device(&dev.system, path, nodeid)) {
		// as with --sys, start the UI's file dialogs next to the given file
		system_set_dialog_dir(path);
		// a node id given after this device (with -n / --forcenodeid) belongs to it
		dev.system.last_cmdline_dev = dev.system.dev_count;
		if (nodeid != 0) {
			PRINT("Added device configuration file '%s' with node id 0x%x\n",
					path, nodeid);
		}
		else {
			PRINT("Added device configuration file '%s' "
					"(node id read from file)\n", path);
		}
	}
	else {
		// Warn but keep going so that any following commands (e.g. --ui) still
		// run; the extra device is simply ignored.
		PRINT("Ignoring device '%s': a system can hold at most %d devices.\n",
				path, SYSTEM_DEV_MAX_COUNT);
	}
	return true;
}
