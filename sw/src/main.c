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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <signal.h>
#include <unistd.h>
#include <sys/time.h>
#include <uv_rtos.h>
#include "main.h"
#include "help.h"
#include "commands.h"
#include "credentials.h"
#include "simrun.h"
#include "remotecan.h"
#if CONFIG_TARGET_WEB
#include "weblogin.h"
#endif


struct _dev_st dev;
#define this (&dev)

// Backs the LOG()/LOG_END()/LOG_OK() macros (see main.h): tracks whether a
// progress log line is currently open so LOG_OK() only appends " OK" when there
// is a live line to append to.
bool log_line_live = false;



const canopen_object_st obj_dict[] = {

};

unsigned int obj_dict_len(void) {
	return (sizeof(obj_dict) / sizeof(canopen_object_st));
}


#if CONFIG_TARGET_LINUX && !CONFIG_TARGET_WEB
/// @brief: The CAN interfaces tried, in order, when --can / -c is not given
static const char *default_can_channels[] = { "can0", "vcan0", "uvremote0" };

/// @brief: Set by init() when the default CAN interface was not can0: either
/// can0 did not exist and another one was taken, or none of them existed.
/// Reported by default_can_warn() once the command line shows whether the user
/// chose the interface themselves.
static bool default_can_fallback = false;


/// @brief: Picks the first of default_can_channels[] which exists, can0 when
/// none of them does.
static void default_can_select(void) {
	bool found = false;
	for (unsigned int i = 0;
			i < sizeof(default_can_channels) / sizeof(default_can_channels[0]);
			i++) {
		char path[128];
		snprintf(path, sizeof(path), "/sys/class/net/%s",
				default_can_channels[i]);
		if (access(path, F_OK) == 0) {
			strcpy(this->can_channel, default_can_channels[i]);
			found = true;
			break;
		}
		else {
		}
	}
	if (!found) {
		strcpy(this->can_channel, default_can_channels[0]);
	}
	else {
	}
	default_can_fallback = !found ||
			(strcmp(this->can_channel, default_can_channels[0]) != 0);
}


/// @brief: Warns about the default CAN interface not being can0, unless the
/// user selected the interface with --can / -c. Printed even without
/// --silent's verbose output, as uvcan would otherwise talk to an unexpected bus.
static void default_can_warn(void) {
	if (default_can_fallback && !commands_can_given()) {
		if (strcmp(this->can_channel, default_can_channels[0]) != 0) {
			fprintf(stderr, PRINT_BOLDYELLOW "Warning: CAN interface '%s' does not exist, "
					"using '%s' instead. Select the interface with --can / -c.\n"
					PRINT_RESET, default_can_channels[0], this->can_channel);
		}
		else {
			fprintf(stderr, PRINT_BOLDYELLOW "Warning: none of the CAN interfaces "
					"can0, vcan0 or uvremote0 exists. Select the interface "
					"with --can / -c.\n" PRINT_RESET);
		}
	}
	else {
	}
}
#endif


void init(void *me) {
	// initialize the default settings

	strcpy(this->can_channel, "can0");
#if CONFIG_TARGET_LINUX && !CONFIG_TARGET_WEB
	// can0 if it exists, else vcan0, else uvremote0
	default_can_select();
#endif
	char cmd[256];
#if CONFIG_TARGET_LINUX && !CONFIG_TARGET_WEB
	// get the net dev baudrate. If dev was not available, baudrate will be 0.
	sprintf(cmd, "ip -det link show %s 2> /dev/null | grep bitrate | awk '{print $2}'",
			this->can_channel);
	FILE *fp = popen(cmd, "r");
	if (fgets(cmd, sizeof(cmd), fp)) {
		this->baudrate = strtol(cmd, NULL, 0);
	}
#endif
	// if baudrate was not set on the device, initialize it to 250000
	if (this->baudrate == 0) {
		this->baudrate = 250000;
	}
	strcpy(this->srcdest, ".");
	strcpy(this->incdest, ".");

	uv_can_set_baudrate(this->can_channel, this->baudrate);
	uv_vector_init(&this->tasks, this->task_buffer, TASKS_LEN, sizeof(task_st));

	system_reset(&this->system);
}


/// @brief: Function which is registered as FreeRTOS task function for each task.
void task_step(void *ptr) {
	task_st *task = (task_st*) ptr;

	// wait until mutex is locked
	uv_mutex_lock(&task->mutex);
	// this task has now execution order
	task->started = true;
	task->step(&dev);
	// task finished, unlock mutex and delete the task
	uv_mutex_unlock(&task->mutex);
	uv_rtos_task_delete(NULL);
}


#if CONFIG_TARGET_WEB
/// @brief: FreeRTOS task function of a task on the web build: runs it, once
static void web_task(void *ptr) {
	task_st *task = (task_st*) ptr;
	task->step(&dev);
	uv_rtos_task_delete(NULL);
}
#endif


void add_task(void (*step_callback)(void*)) {
	task_st task;
	// create and lock mutex for this task
	uv_mutex_init(&task.mutex);
	uv_mutex_lock(&task.mutex);
	task.step = step_callback;
	task.started = false;
	uv_vector_push_back(&this->tasks, &task);
}


void step(void *me) {
	// cycle trough tasks and give each of them execution turn
	for (int i = 0; i < uv_vector_size(&this->tasks); i++) {
		task_st *task = (task_st*) uv_vector_at(&this->tasks, i);
		uv_mutex_unlock(&task->mutex);
		// taking the mutex back before the task has got it would skip the task
		while (!task->started) {
			uv_rtos_task_delay(1);
		}
		// wait until task mutex can be locked again, task should now be finished
		uv_mutex_lock(&task->mutex);
	}

	// every command has now run. --sim leaves its simulators running: stay alive
	// monitoring them (this returns at once without --sim) so they keep running
	// until the user stops them with Ctrl-C, which also kills them.
	sim_monitor();

	uv_deinit();

	if (!uv_rtos_idle_task_set()) {
		db_deinit();
		PRINT("Finished\n");
		exit(0);
	}
	PRINT("step done\n");
	while(1) {
		uv_rtos_task_delay(1);
	}
}



#if !CONFIG_TARGET_WIN
/// @brief: How long the cleanup below may take before the process kills itself
/// anyway. Long enough for the normal work (each simulator is given half a
/// second to exit on SIGTERM before it is killed, and the temp dirs are removed
/// with "rm -rf"), short enough that a cleanup which will never finish does not
/// leave the user with a closed window and a program that never ends.
#define CLEANUP_DEADLINE_S		5

/// @brief: SIGINT/SIGTERM handler that removes the temporary directories we
/// extracted (.uvsys / .uvdev packages, and the running simulators' dirs) before
/// the process dies. The HAL installs its own SIGINT handler in uv_init() that
/// _exit()s — bypassing the atexit cleanup — so without this, every Ctrl-C leaks
/// the extraction dirs under /tmp. We override the HAL handler after uv_init(),
/// do the cleanup, then perform the same deadlock-safe teardown (uv_deinit() +
/// _exit(), not exit(), to avoid the stdio-lock deadlock the HAL guards against).
static void cleanup_signal_callb(int signum) {
	const char msg[] = "Caught signal, cleaning up and terminating\n";
	if (write(STDERR_FILENO, msg, sizeof(msg) - 1)) {
		// best effort; nothing to do if the message cannot be written
	}

	// Arm a deadline before touching anything: the cleanup below is not
	// async-signal-safe. It waits for child processes and shells out through
	// system() / popen(), so it can block on a lock (malloc, stdio, glibc's own
	// system() lock) that the thread this handler interrupted already holds, or
	// on a command that never answers - "pkexec ip link del", say, when the
	// remote CAN bridge's interface needs a password nobody is there to type.
	// A handler that blocks here wedges the whole program: the FreeRTOS Posix
	// port runs one task thread at a time, so the interrupted task never yields
	// and every other thread - the UI thread, whose own _exit() fallback is what
	// otherwise saves the window-close path - stays parked. The window closes,
	// this message is printed and the process never ends.
	//
	// So take SIGALRM back from the scheduler tick, put it on its default action
	// (terminate the process) and re-arm the timer as a one-shot: whatever the
	// cleanup blocks on, the process is gone CLEANUP_DEADLINE_S seconds from
	// here. Stopping the tick also stops the task switching that would otherwise
	// re-enter the scheduler from inside this handler; nothing below needs it.
	// All the calls are async-signal-safe.
	//
	// SIGALRM is ignored first, which also discards a tick already pending: with
	// the default action that one would end the process before the cleanup.
	signal(SIGALRM, SIG_IGN);
	struct itimerval deadline = { { 0, 0 }, { CLEANUP_DEADLINE_S, 0 } };
	setitimer(ITIMER_REAL, &deadline, NULL);
	signal(SIGALRM, SIG_DFL);
	// This usually runs on the main thread, where the FreeRTOS port blocks every
	// signal but SIGINT, as it does on every task but the running one - and on
	// that one too while it has interrupts disabled. The deadline needs a thread
	// which takes it no matter what the others are stuck on: this one.
	sigset_t alarm_set;
	sigemptyset(&alarm_set);
	sigaddset(&alarm_set, SIGALRM);
	pthread_sigmask(SIG_UNBLOCK, &alarm_set, NULL);

	simrun_kill_all();
	system_remove_tmpdirs();
	// the device at the far end of a remote CAN bridge is told first, while
	// the bridge still knows which one it is
	remotecan_release_from_signal();
	// the remote CAN bridge's network interface is on this machine, not in a
	// temporary directory, but it is ours to take away just the same
	remotecan_shutdown();
	// Deliberately do NOT call uv_deinit()/uv_ui_destroy() here: it makes Xlib and
	// GLFW calls, which are not async-signal-safe and — because Xlib is not thread
	// safe — can deadlock against the UI thread that may be mid-render, leaving the
	// process alive so Ctrl-C (and the window-close path, which routes here) never
	// terminates it. _exit() closes the X connection and the server destroys the
	// window automatically, so the on-screen window still goes away.
	_exit(signum);
}
#endif


int main(int argc, char *argv[]) {

	init(this);

	// keep the argument vector reachable from the command callbacks (see cmd_help)
	this->argc = argc;
	this->argv = argv;

	// remove our own temp dir on a clean exit, and sweep stale ones left by a
	// previous run that crashed or was killed
	system_init_tmp_cleanup();

	// the "Add parameter files" chooser opens in the directory uvcan was started
	// in; remembered before anything changes the working directory
	system_save_start_dir();

	// kill any device simulators we launch (and remove their temp dirs) on exit
	simrun_init();

	// load the stored account credentials before parsing options, so --user / --pwd
	// (and the UI's Account panel) start from the current values and override them
	credentials_init();
#if CONFIG_TARGET_WEB
	// a page starts with nothing stored: the account is the one its login
	// form was given
	weblogin_apply();
#endif

	// one slot per command plus the zero terminator which getopt_long expects
	struct option opts[commands_count() + 1];
	memset(opts, 0, sizeof(opts));
	char optstr[512] = "";
	int i;
	for (i = 0; i < commands_count(); i++) {
		opts[i].name = commands[i].cmd_long;
		opts[i].has_arg = commands[i].args;
		opts[i].flag = 0;
		opts[i].val = commands[i].cmd_short ? commands[i].cmd_short : i;
		if (opts[i].val >= 'a') {
			sprintf(optstr + strlen(optstr), "%c", opts[i].val);
			if (opts[i].has_arg == ARG_REQUIRE) {
				strcat(optstr, ":");
			}
			else if (opts[i].has_arg == ARG_OPTIONAL) {
				strcat(optstr, "::");
			}
			else {

			}
		}
	}

	bool error = false;
	char c = 'c';
	while ((c = getopt_long(argc, argv, optstr, opts, NULL)) != -1) {
		if (c != '?') {
			// execute command callback
			for (int i = 0; i < commands_count(); i++) {
				if (commands[i].cmd_short == c ||
						(commands[i].cmd_short == 0 && i == c)) {
					if (!commands[i].callback(optarg)) {
						printf("command '%s' returned with FALSE, terminating.\n",
								commands[i].cmd_long);
						error = true;
						break;
					}
				}
			}
		}
		if (error) {
			break;
		}
	}
#if CONFIG_TARGET_LINUX && !CONFIG_TARGET_WEB
	default_can_warn();
#endif

	if (optind < argc) {
		this->argv_count = argc - optind;
		this->nonopt_argv = &(argv[optind]);
	}
	else {
		this->argv_count = 0;
	}

	if (!error) {
#if CONFIG_TARGET_WEB
		// A page runs for as long as it is open, and the only command it is
		// given is --ui: its tasks just run, with no hand over between them and
		// no end of the program to reach. step()'s hand over could not be used
		// as such anyway: it relies on the task it wakes up running during its
		// one tick delay, which with the browser's cooperative scheduling is not
		// a given.
		for (int i = 0; i < uv_vector_size(&this->tasks); i++) {
			uv_rtos_task_create(&web_task, "task", UV_RTOS_MIN_STACK_SIZE * 5,
				uv_vector_at(&this->tasks, i), UV_RTOS_IDLE_PRIORITY + 1, NULL);
		}
#else
		// register an own FreeRTOS task for all application tasks
		for (int i = 0; i < uv_vector_size(&this->tasks); i++) {
			// each task gets a small portion of memory
			uv_rtos_task_create(&task_step, "task", UV_RTOS_MIN_STACK_SIZE * 5,
				uv_vector_at(&this->tasks, i), UV_RTOS_IDLE_PRIORITY + 1, NULL);
		}
		// register main step task
		uv_rtos_task_create(&step, "Step", UV_RTOS_MIN_STACK_SIZE, this,
				UV_RTOS_IDLE_PRIORITY + 1, NULL);
#endif

		uv_init(&dev);

#if !CONFIG_TARGET_WIN
		// uv_init() installed the HAL's SIGINT handler, which _exit()s and so
		// skips the atexit temp-dir cleanup. Override it (and also catch SIGTERM)
		// so an interrupted/terminated run removes its extraction dirs first.
		signal(SIGINT, cleanup_signal_callb);
		signal(SIGTERM, cleanup_signal_callb);
#endif

		uv_rtos_start_scheduler();
	}

	// a command which returned false ends up here (a successful run exits from
	// step()), so report the failure to whoever called us: makefiles and scripts
	// which package or flash with uvcan have to notice it
	return error ? EXIT_FAILURE : EXIT_SUCCESS;
}
