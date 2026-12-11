# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project Overview

**uvcan** is a Linux command-line tool for CANopen device management built by Usevolt Oy. It handles firmware loading, parameter read/write, CAN bus monitoring, SDO operations, and C code generation from device database files. Licensed under GPLv3.

## Build Commands

```bash
# Install dependencies (first time)
sudo apt-get install pkg-config libncurses-dev libglfw3-dev libglew-dev \
    libgl-dev libfreetype-dev libreadline-dev libmosquitto-dev

# Build
make

# Clean and rebuild
make clean && make

# Build both shippable packages (Windows .zip + Linux tarball) plus the
# self-update binary and manifest, all into ../prod
make package

# Push what ../prod holds to the file server's public shelf
make publish
```

The binary is output as `./uvcan`. Build artifacts go to `release/`. Version is derived from git tags/commits automatically.

`./install.sh` does the same from scratch: it installs those dependencies (adding
the -dev packages only when the run actually builds), builds uvcan if no binary
is there yet, and installs it into `~/.local` along with the `.uvsys` / `.uvdev`
desktop integration (MIME types, file icons and the handler entry). It also
installs esptool v5+ with pipx for `--loadesp32`, unless one is already on the
PATH (the distributions' own esptool is too old). `--system`
installs machine-wide, `--build` forces a rebuild and `--no-deps` skips the apt
step.

## Versions and self-update

uvcan's version is `<build id>-g<hash>` (`300-g1905`), the same shape the
firmware projects use; a build from a modified tree gets a `-dirty` suffix.
`--version` prints it together with the bare build id, which is
`__UV_PROGRAM_VERSION`, i.e. `git rev-list --count HEAD`. That id is what is
compared when looking for an update, because it grows with every commit for the
life of the project, tag or no tag. Tags are not part of the version: a
`git describe` name counts commits since the nearest tag and restarts at every
release, so it cannot be compared at all.

uvcan is published on the file server's **public** shelf,
`https://files.usevolt.fi/pub/uvcan/` — served to anyone with no credentials,
because uvcan is free software and a freshly downloaded one has no account to
log in with. `pub` is a reserved fleet name: the Caddyfile answers `/pub/`
itself, ahead of the generated per-fleet blocks, and `uvfleetctl` refuses to
grant it to an account (see the uv3b_iotbrkr checkout). Nothing secret may go
there.

- `--checkupdate` reads `latest.json` from that path and reports what it finds.
  The UI makes the same check once in the background when it opens, when the
  Settings tab's "Check updates on start up" is ticked (stored in
  `account.conf` as `check_updates`, on by default). A newer build is logged in
  yellow and offered in a dialog; accepting it installs it on a task of its own.
  A failed check is silent.
- `--update` downloads the published binary, verifies it against the size and
  SHA-256 in the manifest, and `rename()`s it over the running one — a running
  executable cannot be written to (`ETXTBSY`) but can be renamed away from. The
  binary it replaces is kept as `uvcan.old`. The running process keeps running
  from the file it started with, so it has to be restarted.
- There is no signature on the manifest. The checksum and the binary come from
  the same origin, so it guards against a corrupt download and not against a
  compromised server.

`make package` builds the packages, copies the binary under its published name
and writes `latest.json`; `make publish` uploads them with `uvupload`. A
`-dirty` build is refused: what is published has to be a commit anybody can
check out again.

A machine that has no uvcan yet installs one with:

```bash
curl -fsSL https://files.usevolt.fi/pub/uvcan/get-uvcan.sh | sh
```

`packaging/get-uvcan.sh` reads `latest.json`, downloads the Linux package it
names, and runs the `install.sh` inside it. Arguments reach install.sh, so
`| sh -s -- --system` installs machine-wide. This is why the manifest carries
`package` and `package_sha256` as well as the bare binary the updater uses: the
shelf keeps every release, and the newest by filename is not the newest by build
number.

### Version notes

Every build carries its own release notes: the subject line of every commit made
after the last published package, shown by the Settings tab's "Version notes"
button (the Software panel) in a window of its own. Nothing is fetched -- the
shelf holds no notes and a user who has just updated has no repository -- so the
notes are compiled in.

`packaging/gen-version-notes.sh` writes them into
`release/generated/versionnotes_gen.h` on every build, `src/versionnotes.c` is
the only file that includes it, and `src/ui/versionnotes_win.c` is the window.
The range comes from `../prod/latest.json`, the manifest of the last published
package: its `name` field names the commit that package was built from, so the
notes are what `git log <that commit>..HEAD` gives, and the build numbers are
the fallback when the clone does not have that commit. The header is only
replaced when its content changes, so an ordinary rebuild does not recompile
anything.

`prod/` is not tracked, so a fresh clone has no manifest and cannot know what was
last published. It then lists the newest 20 commits and reports the build they
start from as 0, which the window says as "the newest changes" rather than naming
a build. On the machine that publishes -- the only one whose builds are shipped
-- the manifest is there, and it is still the previous release's while the new
packages are being built, which is what makes `make package` produce notes
covering exactly what it is about to publish.

**Commit subject lines are public.** Because the notes are the subject lines
verbatim, every commit's first line ends up in front of uvcan users. Write it
for them: say what changed in terms a user would recognise, keep it
self-contained, and leave out internal names of customers, machines, people,
hosts or credentials, and anything that should not be published. Implementation
detail belongs in the commit body, which is never shown.

`src/http.c` holds the curl plumbing shared by `remotefiles.c` (the per-fleet,
authenticated file panel) and `selfupdate.c` (the public, unauthenticated
updater). Every request is made through a curl **config file** rather than a
command line, so nothing user- or server-supplied reaches a shell and no
credentials appear in the process arguments. Redirects are never followed.
The Windows and web builds run no curl: they read the same config and make the
requests with WinHTTP and `fetch()`.
Each run gets config and status files of its own (`http_call_tag()`), because
requests are made from several tasks at once.

### Server files panel

The device tab's "Server files" window (`src/ui/serverfiles_win.c`) logs in
when it opens, which is `GET /fleets.json` and nothing more, and shows a tab per
fleet. A fleet's files are fetched only when its tab is first shown, by a
background task (`remotefiles_list_fleet_async()`), and the tab reads
"Loading..." until they arrive. Opening the window again lists the tabs afresh
(the login forgets the old listings).

- A fleet is listed from its file index, `GET /<fleet>/.uvindex.json`: the
  fleet's whole tree in one document, written by the file server's `uvfilesctl`
  on every upload (see uv3b_iotbrkr). When the server answers 404, or the index
  cannot be read, the fleet is walked instead, a level of its directory listings
  per curl run, as before the indexes existed.
- The listings are kept per fleet (`rf_lists[]`). A listing is built in a store
  of its own and moved in, in a critical section, only while the generation it
  started in is still current; logins, logouts and
  `remotefiles_forget_lists()` bump the generation. The tree holds pointers into
  the products, so no fleet's array may move while it is READY.
- `--serverfiles` lists every fleet the same way and prints for each whether
  it came from the index or the walk, with the time it took.

## Windows build

`make win` cross-compiles `uvcan.exe` with mingw-w64 (it shares `release/` with
the other targets: `make clean` in between). The static libraries it links are
in `thirdparty_win/`, built by `thirdparty_win/build.sh`: GLFW, FreeType, and
libmosquitto with OpenSSL for the Fleet tab's broker connection. The file server
is reached with WinHTTP (`src/http.c`), on a native thread which the calling
task polls. There is no SocketCAN, so no Remote CAN and no virtual CAN buses.

- libmosquitto is patched (`thirdparty_win/mosquitto-win-tls-connect.patch`,
  applied by `build.sh`): as released it writes the TLS handshake before the
  non-blocking connect has finished, Windows answers that with WSAENOTCONN,
  OpenSSL takes it for fatal, and the connect failed as "No error". The patch
  waits for the socket to become writable and reports a failed connect with
  its own error.
- The package ships `PCANBasic.dll` but not PEAK's PCAN-USB driver under it.
  `src/pcandrv.c` checks for `PCAN_USB.SYS`; when it is missing the UI logs it
  and offers, in a dialog at start-up, to open PEAK's download page.

## Web browser build

`make web` builds the Fleet tab for a web browser, into
`release/web/`: `uvcan.js` + `uvcan.wasm` (Emscripten 6.0.12; `emcc` from the
PATH, else from `~/emsdk` or `EMSDK=` -- `./install.sh --web` installs it, and
a source build's `./install.sh` does too), the pages `web/index.html` and
`web/app.html` with their stylesheet, the web app manifest and its icons, and
the two Liberation fonts. It shares `release/` with the other targets, so build
it from a clean tree. `make package` builds it as well, into `../prod/web/`,
and `make publish` uploads that to the public shelf (`uvupload -d web pub`),
which the file server answers at `https://files.usevolt.fi/uvcan/` (see the
uv3b_iotbrkr Caddyfile).

`index.html` is the login page. It checks the account the way uvcan itself
does -- `GET /fleets.json` with Basic credentials and an `X-Uvcan-Web: 1`
header, which makes the server answer a wrong password without the challenge
that would open the browser's own login dialog -- and then moves on to
`app.html`, handing the account over in the tab's sessionStorage. `app.html`
empties that as it reads it (without one it goes back to the login page),
loads the program and starts it with `--ui`. Being a page of its own, Back
leaves it and ends uvcan rather than leaving it running out of sight.
`src/web/weblogin.c` takes the account into the credentials, and the Settings
tab's usual start-up connect logs in with it.

On a phone: one finger is the UI's and two pinch-zoom the page (a press which
becomes a pinch is dragged off before it is let go, so it does not click). A
touch on a text field focuses a hidden `<input>` placed over it, which is what
brings up the on-screen keyboard; the text fields report where they are as they
draw (`uv_ui_web_text_field()`). The first touch asks for fullscreen, which
hides the address bar on Android; an iPhone hides it only for the page added to
the home screen (`manifest.webmanifest`).

It is the Linux build as far as the sources go (`CONFIG_TARGET_LINUX`), with
`CONFIG_TARGET_WEB` for what a page does differently:

- **FreeRTOS** runs on `hal/uv_hal/freertos/portable/ThirdParty/GCC/Emscripten`:
  every task is an Emscripten fiber, they take turns on the page's one thread
  (no preemption), and the browser gets the thread whenever only the idle task
  is ready -- and at least every 50 ms. A task which spins without ever
  blocking or yielding freezes the page. Hence `-sASYNCIFY`, and `-O2`: an
  unoptimised Asyncify build is large and slow.
- **The UI** draws on a canvas, `hal/uv_hal/src_web/uv_ui_canvas.c`, with the
  browser's own text rendering. The 1200 x 720 display is scaled to the page.
- **Fleet tab only**: there is no CAN bus for the System tab, and the account
  comes from the login form, so the Settings tab is not shown either (it is
  still stepped, which is what connects the account).
- **No CAN**: `hal/uv_hal/src_web/uv_can.c` reports no interface. The Remote
  CAN button and its filters are left out of the Fleet tab, and `main()` runs the `--ui` task directly,
  without `step()`'s hand over (which relies on preemption).
- **MQTT** goes over a WebSocket: `src/web/mosquitto_web.c` is a small MQTT
  3.1.1 client behind the part of libmosquitto's interface `src/mqtt.c` uses.
  The Fleet URL is the broker's WebSocket address, `wss://<host>/mqtt`.
- **HTTP** is `fetch()`: `src/http.c` reads the curl config its callers write
  and makes the requests itself.
- **The log strip** gets the program's output from the page
  (`Module.uvLogQueue`), not from a pipe.
- **Remote UI** is `src/web/remoteui_web.c`: the device's display on a canvas
  of its own size in an overlay over the page, with a Close button (and Esc).
  It decodes the stream like `src/ui/remoteui_win.c` and asks for fonts and
  images the same way; the canvas keeps its pixels, which is what
  FRAME_BEGIN_KEEP needs. Presses, drags and the wheel go to the device.
- **Remove Device** in the Fleet tab hides a device only until it next
  announces itself (every 5 s while it is online), in every build.

## Architecture

### HAL Submodule

`hal/` is a git submodule containing the Usevolt Hardware Abstraction Layer (`uv_hal`). It provides the CANopen stack, FreeRTOS (POSIX port), JSON parsing, CAN interface, and memory management. The HAL is shared across embedded targets (LPC1549, LPC4078) and host platforms (Linux, Windows). **Do not modify HAL code for uvcan-specific changes.**

### Application Structure

The application uses a global `struct _dev_st dev` instance (defined via `CONFIG_APP_ST` in `uv_hal_config.h`). Modules access it through `#define this (&dev)`. FreeRTOS runs on a POSIX port with a 50 MB heap.

**Command system** (`src/commands.c`): GNU getopt-based. Each command is a `commands_st` struct with long/short options and a callback. Commands are processed sequentially from the command line. Commands that need ongoing execution register tasks via `add_task()`.

**Task system** (`src/main.c`): Up to 5 concurrent tasks with mutex-based round-robin execution. Commands register step callbacks that run each cycle.

**Help** (`src/help.c`): `--help` lists every command; given the name of one
(`--help loadparam`, `--help=loadparam`, `-h loadparam`, `--help --loadparam`,
case-insensitive, short names accepted) it prints only that command's entry.
getopt does not attach a space-separated value to an optional-argument option,
so the name is taken from the next unconsumed token -- but only when it really
names a command, which is what keeps `--loadbin fw.bin --help` printing the full
listing instead of erroring on the file name. The listing is marked up: the
option names are printed bold, and so are the `*name*` / `**name**` command
references the descriptions are written with (the asterisks themselves are
dropped). Write new descriptions with those markers.

### Node id selection

Every command which talks to a device gets its node id from one of three places,
in this order: the `<file>:<nodeid>` postfix of the argument, a `--nodeid` /
`--forcenodeid` option, or the device's own node id (from its `.uvdev` package or
the `.uvsys` system file).

- `--dev`, `--loadbin` (and the whole `loadbin` family), `--loadmedia` and
  `--loadparam` all take the postfix, split by the shared
  `cmdline_parse_nodeid_arg()`. For the load commands
  `cmdline_load_arg_nodeid()` resolves the argument and its postfix together, in
  both the attached and the space-separated form, for raw files as well as for
  `.uvdev` / `.uvsys` packages. `--loadparam params.json:0xd` means the same as
  `--forcenodeid 0xd --loadparam params.json`; an argument holding nothing but
  the postfix (`--loadbin :0x22`) selects the node and operates on the devices
  already loaded with `--dev` / `--sys`.
- A raw `--loadparam` file also takes a chained list, split by
  `cmdline_parse_nodeid_list()`: `--loadparam params.yml:0xd:0x7` loads only the
  file's devices whose `NODEID` is 0xd or 0x7, each to its own node id; the rest
  are skipped (`loadparam_filter_active()`). A single node id filters the same way
  on a file holding several devices, and keeps its `--forcenodeid` meaning on a
  single-device file. Each extra file of the command line takes its own list
  (`loadparam_st.nodeid_filter`). A list of two or more is refused for `.uvsys`
  / `.uvdev` packages and for the `--dev` / `--sys` devices.
- The selection lives in `system_st` (`forced_nodeid_set` / `forced_nodeid` /
  `forcenodeid`) and is captured into `system_nodeids_st` by
  `system_nodeids_save()`. The command callbacks all run while the command line
  is parsed but the work runs later from their tasks, so each load command saves
  the selection in effect at its own place on the command line and restores it
  for the duration of its dispatch. That is what makes the node ids positional.
- `--nodeid` only selects the node to talk to. `--forcenodeid` in addition
  overrides the node id a device package or system file carries:
  `system_apply_forced_nodeid()` writes it into the devices which `loadbin`,
  `loadmedia` and `loadparam` are about to operate on. A single node id cannot
  name one of several devices, so an operation spanning more than one device
  reports that the forced node id is ignored and drops the selection rather than
  writing every device to that one node.
- `--forcenodeid` also lets a raw `--loadparam` file reprogram the device's node
  id from the file's `NODEID` (after a confirmation prompt). A device's *bundled*
  parameters never do: `load_device_db()` targets the device's own node id and
  clears the flag.
- The selection stops at the command line. `ui_task()` calls
  `system_clear_forced_nodeid()` before the UI opens, so a device the user picks
  there is always addressed by its own node id.

### Key Modules

| Module | File | Purpose |
|--------|------|---------|
| parser | `src/parser.c` | Common JSON/YAML interface; every file uvcan reads or writes goes through it |
| db | `src/db.c` (largest, ~1700 LOC) | CANopen device database parsing, object dictionary management, up to 512 objects |
| loadparam | `src/loadparam.c` | Write parameters to devices via SDO, multi-device support with query/answer flow |
| saveparam | `src/saveparam.c` | Read parameters from devices and save to files |
| savesys | `src/savesys.c` | Writes the system to a .uvsys package: `--savesys` and the device tab's "Save system configuration" both call `savesys_save()` |
| export | `src/export.c` | Generate C header/source files from device database |
| load | `src/load.c` | Firmware flashing via multiple bootloader protocols (standard, segmented, legacy UV) |
| listen | `src/listen.c` | CAN bus message monitoring |
| terminal | `src/terminal.c` | Interactive terminal via SDO reply protocol |
| sdo | `src/sdo.c` | Direct SDO read/write operations |
| loadmedia | `src/loadmedia.c` | Media file upload via UV media protocol |
| loadesp32 | `src/loadesp32.c` | Flashes a package's ESP32 module firmware with esptool (`--loadesp32`, device tab "Flash ESP32 firmware") |
| makeuvdev | `src/makeuvdev.c` | Assembles a .uvdev device package out of a build's artifacts |
| versionnotes | `src/versionnotes.c` | This build's release notes, compiled in from git (see *Version notes*) |
| fleet | `src/fleet.c` | The remote fleet session shared by the CLI and the UI: login, device lookup/info, remote UI session, session pump (see *Remote fleet*) |
| fleetcmd | `src/fleetcmd.c` | `--login`, `--remotelist`, `--remoteui`, `--remotecan` |
| joystick | `src/joystick.c`, `src/jsdriver.c` | The joystick driver: a virtual game controller fed from the devices' TXPDOs (see *Joystick driver*) |
| web | `src/web/` | The web browser build's own parts (see *Web browser build*) |

### Remote fleet

Devices with the remote (ESP32/MQTT) module are reached through the fleet
broker. `src/fleet.c` holds everything about that which is not the broker
client (`mqtt.c`) or the CAN bridge (`remotecan.c`) themselves, and both ends
use it: the UI's Account panel and Fleet tab, and the command line options.

- `--login` logs in to the file server and the broker with the stored account
  (`--user` / `--pwd`, `account.conf`). The other remote options log in by
  themselves when no session is open, so it is only needed to check the account.
- `--remotelist [seconds]` lists every device of the account's fleets. A device
  is only known once it publishes (its heartbeat comes every 5 s), so it listens
  for a while first, 7 s by default.
- `--remoteui <device>` mirrors a device's display in its own window and blocks
  until the window is closed or the device ends the session.
- `--remotecan <device>` bridges a device's bus to the netdev `uvremote0` and
  blocks until Ctrl-C or the device ends the session. A second uvcan reaches the
  remote bus with `-c uvremote0` (e.g. `--terminal`, `--loadparam`).

A device is named as `--remotelist` shows it: `<fleet>/<client id>`, a client id,
the device's own name or its identification name (the latter three
case-insensitive). The UI's Fleet tab
calls the same `fleet_ui_start()` / `fleet_ui_stop()` / `fleet_remove_dev()` /
`fleet_dev_info()` and pumps the sessions with `fleet_step()`; the Account panel
logs in with `fleet_login()` on a task of its own.

**Identification names.** The client id is the device's MAC, and the name in its
heartbeat is the same for every device of a kind ("UV0D Display"), so the
machine operator can give a device a name of its own -- the uvcan conf's
`dev_name`, which the device asks for when it joins WiFi with the default
still in place. The device tells it in a REMOTE `NAME` message
(`REMOTE_MSG_TYPE_NAME`, fixed `REMOTE_DEV_NAME_MAX_LEN` bytes, empty while it is
the default) when its broker session opens and whenever it changes, and in
answer to `NAME_REQ`. `mqtt.c` sends `NAME_REQ` from `mqtt_ui_step()` to an
online device that has not said its name, three times at most 10 s apart, and
again after the device reboots (its heartbeat uptime goes back). Firmware from
before the message drops the request as an unknown type and never answers, so
`mqtt_get_dev_ident_known()` stays false for it. The Fleet tab titles a device
tab with the name, or the client id when there is none, and shows both in the
tab; each fleet tab reads `<fleet> (<devices online>)`, online meaning heard from
within `MQTT_DEV_ONLINE_S` (15 s, three heartbeats). The counts are relabelled
in place every UI step rather than rebuilding the tabs.

### Joystick driver

The System tab's "Configure joystick driver" button (it reads "Edit joystick
driver" once a configuration is in use, and is disabled until a system file
with at least one device package is loaded) opens `src/ui/joystick_win.c`: a
row for each of the 8 axes and 32 buttons of a virtual game controller, each
with a list button picking the CAN-bus device and a button opening the list of
that device's inputs and outputs, plus the axis range (MIN / MAX) or the button
threshold and an invert box. The list holds only the values the device sends in
its TXPDOs (`joystick_catalog_build()` reads them from the device's package,
resolving `"CANOPEN_TXPDOn_ID + <dev>_NODEID"` with the device's node id): the
driver never sends anything on the bus, it picks the values out of the PDOs as
they go by (`joystick_can_rx()`, called from the heartbeat monitor in
`find.c`). A value not heard from for a second lets its axis centre and its
button go.

- The controller is a uinput device on Linux and vJoy device 1 on Windows
  (`src/jsdriver.c`; `vJoyInterface.dll` is loaded at run time, so the build
  needs no SDK). `install.sh` installs the udev rule giving the user logged in
  access to `/dev/uinput` (`/etc/udev/rules.d/60-uvcan-uinput.rules`).
- The configuration is `joystick.json` inside the .uvsys package, next to the
  manifest (found by name, the manifest does not list it). Each binding carries
  `COBID`, `OFFSET` and `TYPE`, which are what the value is decoded with, so a
  file works without the device's package; `NODEID` / `MAININDEX` / `SUBINDEX`
  name the object, `DEVICE` / `OBJECT` are for the reader. The format is
  documented in `inc/joystick.h`.
- Loading a .uvsys with one takes it into use (`system_set_file()`), and the UI
  starts the driver from `joystick_step()` on its next cycle. Saving the window
  restarts the driver and writes the file into the loaded .uvsys in place
  (`joystick_save_to_system()`: `zip` on Linux, the archive written anew with
  bsdtar on Windows). `--savesys` and "Save system configuration to file" carry
  it along too.
- `--joystick` runs the driver from the command line until Ctrl-C, with the
  configuration of the `--sys` file given before it or of
  `--joystick=<file>`.

### File formats: JSON and YAML

Every file uvcan reads or writes -- device databases (`--db`, including their
`content` includes), parameter files (`--loadparam` / `--saveparam`) and the
manifests inside `.uvdev` / `.uvsys` packages -- can be written in either JSON
or YAML. The format is chosen by the file's extension: `.yaml` and `.yml` are
parsed and written as YAML, everything else as JSON.

Modules never call `uv_json*` or `uv_yaml*` directly; they use the common
interface in `inc/parser.h`:

- `parser_read_file(path, &buffer)` reads a file, picks the format from the
  extension and returns the root `parser_node_st`. The caller `free()`s the buffer.
- `parser_find_child` / `_get_child` / `_get_type` / `_get_int` / `_get_string` /
  `_array_at` / `_array_get_size` ... mirror the `uv_jsonreader_*` API. A node is
  a small by-value struct; check it with `parser_node_is_valid()` instead of `!= NULL`.
- `parser_writer_*` mirrors `uv_jsonwriter_*`. `parser_write_file()` writes the
  result and pretty-prints JSON output with `jq`.
- `parser_find_file(dir, "uvdev", ...)` locates a package manifest written in
  any of the supported formats.

Both readers check the document's structure before handing the root out: a JSON
document has to be an object at the root with every brace and bracket closed and
nothing but whitespace after it. `uv_jsonreader` itself validates nothing, so a
truncated file would otherwise be "read" without complaint and then answer every
lookup with nonsense — a parameter file whose last brace is missing would load an
arbitrary subset of the parameters onto a device. A rejected document gives an
invalid node; `parser_last_error()` then tells why, as a sentence fit for an
error message.

Notes on the two formats: in both of them uvcan stores hexadecimal values as
quoted strings (`"MAININDEX": "0x2100"` / `MAININDEX: "0x2100"`) and the string
values are quoted as well; only the YAML keys are left unquoted. `parser_get_type`
reports a string which is a valid hexadecimal value as `PARSER_INT`, so a value
like `"0x2100"` reads back as an integer in both formats. (In JSON the reader
does the same for any quoted number.) A hand-written YAML file may also use
native unquoted hex (`MAININDEX: 0x2100`) — that is read as an integer too.

### Parameter file query value formats

`loadparam` files may declare a `QUERIES` array of interactive prompts; the chosen
answer then selects which value a parameter receives. A query is referenced inside
a value by its `NAME`, in one of two interchangeable forms (detected by value type):

- **Positional array** (legacy), indexed by the answer number — must stay aligned with `ANSWERS`:
  `"DATA": { "valve": [2000, 3500] }`
- **Answer-keyed object** (readable), keyed by the answer text — self-documenting and order-independent:
  `"DATA": { "valve": { "Danfoss": 2000, "Sauer": 3500 } }`

A query is asked once per load: a query whose `NAME` was already answered
earlier in the same load is not asked again, and its answer applies to every
file of the load -- the files given to one `--loadparam`, the Settings tab's
parameter file list, or the devices of a system load.

Prefer the keyed form for new files. If the chosen answer's key is missing from a
keyed object, that value is skipped with a warning. Both forms work anywhere a
query is referenced (`DATA`, `MAININDEX`, `TYPE`, `SUBINDEX`, `NODEID`, and
device-selecting queries).

### Parameter file write modes

An integer parameter normally replaces what the device holds. `WRITE: OR`
(`"WRITE": "OR"`) instead reads the device's current value over SDO, ORs the
file's value into it and writes the result back, so several files can each add
their own bits to one bit mask without knowing what the others added -- e.g.
every valve file adding the outputs it names to a uv07 NOUT's `OUT_MAPPING`:

```yaml
- INFO: NOUT6_MODECONF
  MAININDEX: "0x22b5"
  TYPE: CANOPEN_ARRAY16
  WRITE: OR
  DATA:
    - INFO: OUT_MAPPING
      SUBINDEX: 4
      DATA: "0x8"  # AOUT
```

`WRITE` is inherited by the objects nested in the one it is on, and a nested
`WRITE: SET` (the default) turns it off again. The log shows both values:
`Writing 'NOUT6_MODECONF: OUT_MAPPING' (0x22b5) |= 0x10 (0x7 -> 0x17)`. A
string is written as is, with an error. Whichever file sets the mask's base
value has to be loaded before the ones ORing into it, and loading an ORing
file never takes bits away.

### Creating .uvdev packages

`--makeuvdev <file.uvdev>` writes a device package out of a project's build
artifacts, i.e. it is what a project's `make publish` calls. The package is a
plain zip archive holding a `uvdev.json` manifest plus the files it names:

| Manifest key | Option | |
|---|---|---|
| `DATABASE` | `--db` | mandatory; the object dictionary file **and** every file it pulls in with a `"content"` reference |
| `FIRMWARE` | `--firmware` | mandatory |
| `LINUX_BIN` | `--linuxbin` | optional, the desktop simulator executable |
| `BOOTLOADER` | `--bootloader` | optional |
| `MEDIA` | `--media` | optional, a media file or a directory of them; can be given more than once |
| | `--mediadir` | optional, the name the media directory gets in the package (default `media`); the device stores its media under package-relative names, so this is the prefix the firmware asks its media by (e.g. `media_hd` for a high-resolution build) |
| `ESP32` | `--esp32` | optional, `<offset>=<file>`, can be given more than once; the images go into `esp32/` and the key is an object mapping each flash offset to its image, like the `flash_files` of esptool's `flasher_args.json`. `--loadesp32` (and the device tab) flash them |
| `VERSION` | `--fwversion` | optional, usually the `git describe` version the firmware was built with |

The `"content"` files are not searched for again: `db` records each of them as
it reads the database, so exactly the files the database was parsed from end up
in the package. They keep the paths they have relative to the project root (the
parent directory of the database's own directory, which is what the top level
`"content"` references are resolved against), so the references still resolve
when the database is read back from the package. A file outside that root
cannot be packaged and is reported as an error.

### Configuration

`inc/uv_hal_config.h` contains all HAL feature flags and the `PRINT()` macro (stderr output, suppressed with `--silent`). CAN defaults: channel `can0`, or `vcan0` / `uvremote0` (the first which exists) when there is no `can0`, with a warning unless `--can` / `-c` is given; baudrate 250000.

### Conventions

- C11 with GCC on Linux
- Headers in `inc/`, sources in `src/`
- Module pattern: each module has a `_st` struct in its header, instance stored in `dev`, init/step functions
- `PRINT(...)` macro for user-facing output (respects silent mode)
- No test framework; manual testing via CLI
