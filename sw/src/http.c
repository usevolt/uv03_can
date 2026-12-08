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

#include "http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#if !CONFIG_TARGET_WIN
// fork()/waitpid(), for the progress-logged download
#include <sys/wait.h>
#endif
#include <uv_rtos.h>


// How often a running download's progress is logged, and how many percentage
// points it has to have advanced since the last line for another one to be
// worth printing. The log is read line by line (in the terminal and in the UI's
// log view), so a line per quarter second would bury everything else in it.
#define HTTP_PROGRESS_MS		250
#define HTTP_PROGRESS_STEP		5


void uvhttp_tmp_path(char *out, size_t len, const char *tag,
		const char *suffix) {
#if CONFIG_TARGET_WIN
	// Windows has no /tmp: TEMP is where a user's temporary files belong, and
	// the working directory is the fallback when it is not set.
	const char *dir = getenv("TEMP");
	if ((dir == NULL) || (dir[0] == '\0')) {
		dir = ".";
	}
	else {
	}
	snprintf(out, len, "%s\\uvcan_%s_%d_%s", dir, tag, (int) getpid(), suffix);
#else
	snprintf(out, len, "/tmp/uvcan_%s_%d_%s", tag, (int) getpid(), suffix);
#endif
}


bool uvhttp_write_file(const char *path, const char *content) {
	bool ret = false;
	FILE *f = fopen(path, "w");
	if (f != NULL) {
		fputs(content, f);
		fclose(f);
		chmod(path, 0600);
		ret = true;
	}
	return ret;
}


char *uvhttp_read_file(const char *path) {
	char *ret = NULL;
	FILE *f = fopen(path, "rb");
	if (f != NULL) {
		fseek(f, 0, SEEK_END);
		long size = ftell(f);
		rewind(f);
		if (size >= 0) {
			ret = malloc((size_t) size + 1);
			if (ret != NULL) {
				size_t rd = fread(ret, 1, (size_t) size, f);
				ret[rd] = '\0';
			}
		}
		fclose(f);
	}
	return ret;
}


void uvhttp_cfg_sanitize(char *dst, size_t dstlen, const char *src) {
	size_t d = 0;
	if ((dst != NULL) && (dstlen > 0)) {
		if (src != NULL) {
			for (size_t i = 0; (src[i] != '\0') && (d + 1 < dstlen); i++) {
				char c = src[i];
				if ((c != '"') && (c != '\r') && (c != '\n')) {
					dst[d++] = c;
				}
				else {
				}
			}
		}
		else {
		}
		dst[d] = '\0';
	}
	else {
	}
}


int uvhttp_cfg_common(char *dst, size_t dstlen, int timeout_s,
		const char *user, const char *pass) {
	int n = snprintf(dst, dstlen,
			"silent\nshow-error\n"
			// No `location`, so a redirect is never followed: a request may
			// carry credentials, and following one would hand them to wherever
			// the answer happens to point. A caller that knows its URL is
			// https can pin that too, by appending its own `proto` line.
			"connect-timeout = 15\nmax-time = %d\n",
			timeout_s);
	if ((user != NULL) && (pass != NULL) && ((size_t) n < dstlen)) {
		char u[512];
		char p[512];
		uvhttp_cfg_sanitize(u, sizeof(u), user);
		uvhttp_cfg_sanitize(p, sizeof(p), pass);
		n += snprintf(&dst[n], dstlen - (size_t) n, "user = \"%s:%s\"\n", u, p);
	}
	else {
		// an unauthenticated request: the public part of the server wants no
		// credentials, and sending them anyway would be handing them to a path
		// that never asked
	}
	return n;
}


#if !CONFIG_TARGET_WEB

// Logs one progress line for a transfer that has *got* of *expected* bytes
// (*expected* 0 when the size is not known in advance).
static void http_log_progress(uint64_t got, uint64_t expected) {
	if (expected > 0) {
		printf("  %3u %%   %llu / %llu KB\n",
				(unsigned int) ((got * 100u) / expected),
				(unsigned long long) (got / 1024u),
				(unsigned long long) (expected / 1024u));
	}
	else {
		printf("  %llu KB\n", (unsigned long long) (got / 1024u));
	}
	fflush(stdout);
}

#endif


#if !CONFIG_TARGET_WEB && !CONFIG_TARGET_WIN

// Runs `curl -K <cfg_path>` and returns the HTTP status code curl reports via
// its write-out, or 0 when curl could not be run. The command line contains
// only our fixed temp paths, so nothing user- or server-supplied reaches the
// shell.
static long http_run_curl(const char *cfg_path, const char *tag) {
	long code = 0;
	char code_path[256];
	uvhttp_tmp_path(code_path, sizeof(code_path), tag, "code");

	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "curl -K '%s' > '%s' 2>/dev/null",
			cfg_path, code_path);
	int rc = system(cmd);
	if (rc != -1) {
		char *body = uvhttp_read_file(code_path);
		if (body != NULL) {
			code = strtol(body, NULL, 10);
			free(body);
		}
	}
	remove(code_path);
	return code;
}


// As http_run_curl(), logging the transfer's progress to stdout while it runs.
//
// curl is started with fork() and execvp() rather than through the shell, so
// that its stdout (which carries the write-out status code) can be sent to the
// code file while its stderr stays where the program's own output goes. Its own
// progress meter is left off on purpose: it redraws one line with carriage
// returns, which the line-based log capture would turn into one enormous line.
// The progress below is measured from the size the destination file has reached
// instead, which is what the user is waiting for anyway.
static long http_run_curl_logged(const char *cfg_path, const char *tag,
		const char *dest_path, uint64_t expected) {
	long code = 0;
	char code_path[256];
	uvhttp_tmp_path(code_path, sizeof(code_path), tag, "code");
	remove(code_path);

	pid_t pid = fork();
	if (pid == 0) {
		// curl's stdout is the status code, and nothing else: the parent reads
		// this file once curl is done
		if (freopen(code_path, "w", stdout) == NULL) {
			_exit(127);
		}
		char *argv[] = { "curl", "-K", (char*) cfg_path, NULL };
		execvp("curl", argv);
		// no curl on this machine; the parent sees the empty code file and
		// reports it as "could not reach the server"
		_exit(127);
	}
	else if (pid > 0) {
		unsigned int logged_pct = 0;
		uint64_t logged_got = 0;
		int rc;
		do {
			// the FreeRTOS scheduler tick interrupts the wait; keep waiting
			// rather than leaving a zombie behind
			rc = waitpid(pid, NULL, WNOHANG);
			if (rc == 0) {
				uv_rtos_task_delay(HTTP_PROGRESS_MS);
				struct stat st;
				if (stat(dest_path, &st) == 0) {
					uint64_t got = (uint64_t) st.st_size;
					if (expected > 0) {
						unsigned int pct = (unsigned int) ((got * 100u) / expected);
						if (pct >= (logged_pct + HTTP_PROGRESS_STEP)) {
							http_log_progress(got, expected);
							logged_pct = pct;
						}
					}
					else if (got >= (logged_got + 1024u * 1024u)) {
						// nothing to measure against: a line per megabyte then
						http_log_progress(got, 0);
						logged_got = got;
					}
					else {
					}
				}
			}
			else {
			}
		} while ((rc == 0) || ((rc == -1) && (errno == EINTR)));

		char *body = uvhttp_read_file(code_path);
		if (body != NULL) {
			code = strtol(body, NULL, 10);
			free(body);
		}
	}
	else {
		// fork failed; nothing was transferred
	}
	remove(code_path);
	return code;
}


// As http_run_curl(), reading back every status line curl wrote rather than
// only the first. Returns how many were read.
static int http_run_curl_codes(const char *cfg_path, const char *tag,
		long *codes, int max_codes) {
	int n = 0;
	char code_path[256];
	uvhttp_tmp_path(code_path, sizeof(code_path), tag, "code");

	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "curl -K '%s' > '%s' 2>/dev/null",
			cfg_path, code_path);
	int rc = system(cmd);
	if (rc != -1) {
		char *body = uvhttp_read_file(code_path);
		if (body != NULL) {
			char *line = body;
			while ((line != NULL) && (*line != '\0') && (n < max_codes)) {
				char *nl = strchr(line, '\n');
				if (nl != NULL) {
					*nl = '\0';
				}
				else {
				}
				if (line[0] != '\0') {
					codes[n++] = strtol(line, NULL, 10);
				}
				else {
				}
				line = (nl != NULL) ? (nl + 1) : NULL;
			}
			free(body);
		}
		else {
		}
	}
	else {
	}
	remove(code_path);
	return n;
}


/// @brief: A tag of this request's own for its config and status files.
///
/// Requests are made from several tasks at once -- the server file panel lists
/// a fleet in the background while a download, the Settings tab's login or the
/// update check runs -- and with one fixed name per process, one request's
/// config file was written over by the next one's before curl had read it.
static void http_call_tag(char *tag, size_t len) {
	static volatile unsigned int seq;
	unsigned int n = __atomic_fetch_add(&seq, 1u, __ATOMIC_RELAXED);
	snprintf(tag, len, "http%u", n);
}


int uvhttp_curl_multi(const char *cfg, long *codes, int max_codes) {
	char tag[16];
	http_call_tag(tag, sizeof(tag));
	char cfg_path[256];
	uvhttp_tmp_path(cfg_path, sizeof(cfg_path), tag, "cfg");
	int n = 0;
	if (uvhttp_write_file(cfg_path, cfg)) {
		n = http_run_curl_codes(cfg_path, tag, codes, max_codes);
	}
	else {
	}
	remove(cfg_path);
	return n;
}


long uvhttp_curl(const char *cfg) {
	char tag[16];
	http_call_tag(tag, sizeof(tag));
	char cfg_path[256];
	uvhttp_tmp_path(cfg_path, sizeof(cfg_path), tag, "cfg");
	long code = 0;
	if (uvhttp_write_file(cfg_path, cfg)) {
		code = http_run_curl(cfg_path, tag);
	}
	remove(cfg_path);
	return code;
}


long uvhttp_curl_logged(const char *cfg, const char *dest_path,
		uint64_t expected) {
	char tag[16];
	http_call_tag(tag, sizeof(tag));
	char cfg_path[256];
	uvhttp_tmp_path(cfg_path, sizeof(cfg_path), tag, "cfg");
	long code = 0;
	if (uvhttp_write_file(cfg_path, cfg)) {
		code = http_run_curl_logged(cfg_path, tag, dest_path, expected);
	}
	remove(cfg_path);
	return code;
}

#else /* CONFIG_TARGET_WEB || CONFIG_TARGET_WIN */

// Neither of these runs curl: a page runs no programs, and on Windows the
// system's own HTTP client does it without one. The curl config each caller
// writes is read here, and each "url" in it is fetched in turn into the "output"
// that follows it, with the "user" and "header" lines applying to all of them -
// which is what curl does with it too.

#if CONFIG_TARGET_WIN
#define strtok_r(str, delim, save)	strtok_s(str, delim, save)
#endif

#define CFG_MAX_URLS			32
#define CFG_MAX_HEADERS			8


typedef struct {
	char *urls[CFG_MAX_URLS];
	char *outputs[CFG_MAX_URLS];
	uint8_t count;
	char *user;
	// name, value pairs, NULL terminated
	const char *headers[CFG_MAX_HEADERS * 2 + 1];
	uint8_t header_count;
	char auth[1024];
	int timeout_s;
} req_cfg_st;


static void req_base64(const char *src, char *dst, size_t dstlen) {
	static const char tbl[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t len = strlen(src);
	size_t d = 0;
	for (size_t i = 0; (i < len) && ((d + 4) < dstlen); i += 3) {
		uint32_t v = ((uint32_t) (uint8_t) src[i]) << 16;
		if ((i + 1) < len) {
			v |= ((uint32_t) (uint8_t) src[i + 1]) << 8;
		}
		if ((i + 2) < len) {
			v |= (uint32_t) (uint8_t) src[i + 2];
		}
		dst[d++] = tbl[(v >> 18) & 0x3F];
		dst[d++] = tbl[(v >> 12) & 0x3F];
		dst[d++] = ((i + 1) < len) ? tbl[(v >> 6) & 0x3F] : '=';
		dst[d++] = ((i + 2) < len) ? tbl[v & 0x3F] : '=';
	}
	dst[d] = '\0';
}


/// @brief: The value of a `key = "value"` line, in place: the quotes are
/// dropped. Returns NULL when *line* is not about *key*.
static char *req_cfg_value(char *line, const char *key) {
	char *ret = NULL;
	size_t kl = strlen(key);
	if ((strncmp(line, key, kl) == 0) &&
			((line[kl] == ' ') || (line[kl] == '='))) {
		char *v = strchr(line, '"');
		if (v != NULL) {
			v++;
			char *e = strrchr(v, '"');
			if (e != NULL) {
				*e = '\0';
			}
			ret = v;
		}
	}
	return ret;
}


/// @brief: Reads curl config *text* (modified in place) into *cfg*
static void req_cfg_parse(char *text, req_cfg_st *cfg) {
	memset(cfg, 0, sizeof(*cfg));
	cfg->timeout_s = 30;
#if CONFIG_TARGET_WEB
	// every request of this program's is told apart from a browser's own, so
	// that the server answers a wrong password with a plain 401 rather than
	// the challenge that would make the browser ask for one itself
	cfg->headers[cfg->header_count * 2] = "X-Uvcan-Web";
	cfg->headers[cfg->header_count * 2 + 1] = "1";
	cfg->header_count++;
#endif
	char *save = NULL;
	for (char *line = strtok_r(text, "\n", &save); line != NULL;
			line = strtok_r(NULL, "\n", &save)) {
		char *v;
		if ((v = req_cfg_value(line, "url")) != NULL) {
			if (cfg->count < CFG_MAX_URLS) {
				cfg->urls[cfg->count] = v;
				cfg->outputs[cfg->count] = NULL;
				cfg->count++;
			}
		}
		else if ((v = req_cfg_value(line, "output")) != NULL) {
			if (cfg->count > 0) {
				cfg->outputs[cfg->count - 1] = v;
			}
		}
		else if ((v = req_cfg_value(line, "user")) != NULL) {
			cfg->user = v;
		}
		else if ((v = req_cfg_value(line, "header")) != NULL) {
			char *colon = strchr(v, ':');
			if ((colon != NULL) && (cfg->header_count < CFG_MAX_HEADERS)) {
				*colon = '\0';
				colon++;
				while (*colon == ' ') {
					colon++;
				}
				cfg->headers[cfg->header_count * 2] = v;
				cfg->headers[cfg->header_count * 2 + 1] = colon;
				cfg->header_count++;
			}
		}
		else if (strncmp(line, "max-time", 8) == 0) {
			char *eq = strchr(line, '=');
			if (eq != NULL) {
				cfg->timeout_s = (int) strtol(eq + 1, NULL, 10);
			}
		}
		else {
			// silent, show-error, write-out, connect-timeout, proto: nothing
			// that is needed here
		}
	}
	if ((cfg->user != NULL) && (cfg->header_count < CFG_MAX_HEADERS)) {
		char b64[700];
		req_base64(cfg->user, b64, sizeof(b64));
		snprintf(cfg->auth, sizeof(cfg->auth), "Basic %s", b64);
		cfg->headers[cfg->header_count * 2] = "Authorization";
		cfg->headers[cfg->header_count * 2 + 1] = cfg->auth;
		cfg->header_count++;
	}
	cfg->headers[cfg->header_count * 2] = NULL;
}


#if CONFIG_TARGET_WEB

// The requests are made with the browser's fetch. The output files are in the
// page's in-memory file system, where the callers read them back from.
//
// A fetch completes on the page's event loop, so the calling task waits for it
// in uv_rtos_task_delay() steps, which is what lets the browser run it.

#include <emscripten/fetch.h>

#define WEB_FETCH_POLL_MS		10


static void web_fetch_done(emscripten_fetch_t *fetch) {
	*((volatile bool *) fetch->userData) = true;
}


/// @brief: Fetches *url* into *output* (when not NULL). Returns the HTTP status,
/// 0 when the server could not be reached at all.
static long web_fetch(const req_cfg_st *cfg, const char *url,
		const char *output) {
	long code = 0;
	volatile bool done = false;
	emscripten_fetch_attr_t attr;
	emscripten_fetch_attr_init(&attr);
	strcpy(attr.requestMethod, "GET");
	attr.attributes = EMSCRIPTEN_FETCH_LOAD_TO_MEMORY;
	attr.requestHeaders = cfg->headers;
	attr.timeoutMSecs = (unsigned long) cfg->timeout_s * 1000UL;
	attr.userData = (void *) &done;
	attr.onsuccess = &web_fetch_done;
	attr.onerror = &web_fetch_done;
	emscripten_fetch_t *fetch = emscripten_fetch(&attr, url);
	if (fetch != NULL) {
		while (!done) {
			uv_rtos_task_delay(WEB_FETCH_POLL_MS);
		}
		code = (long) fetch->status;
		if ((output != NULL) && (code != 0)) {
			FILE *f = fopen(output, "wb");
			if (f != NULL) {
				if (fetch->numBytes > 0) {
					(void) fwrite(fetch->data, 1, (size_t) fetch->numBytes, f);
				}
				fclose(f);
			}
		}
		emscripten_fetch_close(fetch);
	}
	return code;
}


int uvhttp_curl_multi(const char *cfg, long *codes, int max_codes) {
	int n = 0;
	char *text = strdup(cfg);
	if (text != NULL) {
		req_cfg_st c;
		req_cfg_parse(text, &c);
		for (uint8_t i = 0; (i < c.count) && (n < max_codes); i++) {
			codes[n++] = web_fetch(&c, c.urls[i], c.outputs[i]);
		}
		memset(c.auth, 0, sizeof(c.auth));
		free(text);
	}
	return n;
}


long uvhttp_curl(const char *cfg) {
	long code = 0;
	(void) uvhttp_curl_multi(cfg, &code, 1);
	return code;
}


long uvhttp_curl_logged(const char *cfg, const char *dest_path,
		uint64_t expected) {
	(void) dest_path;
	(void) expected;
	return uvhttp_curl(cfg);
}

#else /* CONFIG_TARGET_WIN */

// The requests are made with WinHTTP, on a Windows thread of their own rather
// than on the calling FreeRTOS task, which waits for it in uv_rtos_task_delay()
// steps: a FreeRTOS task blocked in a system call still gets its share of the
// ticks, and the UI would stutter. The thread makes no FreeRTOS calls.

#include <windows.h>
#include <winhttp.h>
#include <process.h>

#define WIN_POLL_MS				10
#define WIN_CONNECT_TIMEOUT_MS	15000
#define WIN_READ_LEN			16384


typedef struct {
	req_cfg_st cfg;
	long codes[CFG_MAX_URLS];
	// bytes of the current transfer received so far, for the progress
	volatile LONG64 got;
	volatile LONG done;
} win_job_st;


/// @brief: *str* as a malloc'd wide string, or NULL
static wchar_t *win_wide(const char *str) {
	wchar_t *ret = NULL;
	int len = MultiByteToWideChar(CP_UTF8, 0, str, -1, NULL, 0);
	if (len > 0) {
		ret = malloc((size_t) len * sizeof(wchar_t));
		if (ret != NULL) {
			MultiByteToWideChar(CP_UTF8, 0, str, -1, ret, len);
		}
		else {
		}
	}
	else {
	}
	return ret;
}


/// @brief: Adds the config's headers to *req*
static bool win_add_headers(HINTERNET req, const req_cfg_st *cfg) {
	bool ret = true;
	for (uint8_t i = 0; (i < cfg->header_count) && ret; i++) {
		char line[1200];
		snprintf(line, sizeof(line), "%s: %s", cfg->headers[i * 2],
				cfg->headers[i * 2 + 1]);
		wchar_t *w = win_wide(line);
		ret = (w != NULL) && WinHttpAddRequestHeaders(req, w, (DWORD) -1,
				WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
		free(w);
	}
	return ret;
}


/// @brief: Reads the body of *req* into *output* (when not NULL). Returns false
/// when it was not received and written whole.
static bool win_read_body(HINTERNET req, const char *output, ULONGLONG deadline,
		win_job_st *job) {
	bool ret = true;
	FILE *f = NULL;
	char *buf = malloc(WIN_READ_LEN);
	if (output != NULL) {
		f = fopen(output, "wb");
	}
	else {
	}
	if ((buf == NULL) ||
			((output != NULL) && (f == NULL))) {
		ret = false;
	}
	else {
		DWORD rd = 0;
		do {
			rd = 0;
			if (!WinHttpReadData(req, buf, WIN_READ_LEN, &rd) ||
					((f != NULL) && (fwrite(buf, 1, rd, f) != rd)) ||
					(GetTickCount64() > deadline)) {
				ret = false;
			}
			else {
				InterlockedExchangeAdd64(&job->got, (LONG64) rd);
			}
		} while (ret && (rd > 0));
	}
	if (f != NULL) {
		if (fclose(f) != 0) {
			ret = false;
		}
		else {
		}
	}
	else {
	}
	free(buf);
	return ret;
}


/// @brief: Fetches *url* into *output* (when not NULL). Returns the HTTP status,
/// 0 when the transfer did not go through.
static long win_fetch(HINTERNET session, win_job_st *job, const char *url,
		const char *output) {
	long code = 0;
	wchar_t *wurl = win_wide(url);
	wchar_t host[256];
	URL_COMPONENTS uc;
	memset(&uc, 0, sizeof(uc));
	uc.dwStructSize = sizeof(uc);
	uc.lpszHostName = host;
	uc.dwHostNameLength = sizeof(host) / sizeof(host[0]);
	// the path is wanted as a pointer into the URL, with its query
	uc.dwUrlPathLength = (DWORD) -1;
	uc.dwExtraInfoLength = (DWORD) -1;
	HINTERNET conn = NULL;
	HINTERNET req = NULL;
	ULONGLONG deadline = GetTickCount64() +
			(ULONGLONG) job->cfg.timeout_s * 1000u;
	InterlockedExchange64(&job->got, 0);

	if ((wurl != NULL) && WinHttpCrackUrl(wurl, 0, 0, &uc)) {
		conn = WinHttpConnect(session, host, uc.nPort, 0);
	}
	else {
	}
	if (conn != NULL) {
		req = WinHttpOpenRequest(conn, L"GET",
				(uc.dwUrlPathLength > 0) ? uc.lpszUrlPath : L"/", NULL,
				WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
				(uc.nScheme == INTERNET_SCHEME_HTTPS) ?
						WINHTTP_FLAG_SECURE : 0);
	}
	else {
	}
	if (req != NULL) {
		// No redirects, for the reason given in uvhttp_cfg_common(), and no
		// logins or cookies besides what the config asks for.
		DWORD off = WINHTTP_DISABLE_REDIRECTS | WINHTTP_DISABLE_COOKIES |
				WINHTTP_DISABLE_AUTHENTICATION;
		DWORD status = 0;
		DWORD len = sizeof(status);
		if (WinHttpSetOption(req, WINHTTP_OPTION_DISABLE_FEATURE,
						&off, sizeof(off)) &&
				win_add_headers(req, &job->cfg) &&
				WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
						WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
				WinHttpReceiveResponse(req, NULL) &&
				WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE |
						WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
						&status, &len, WINHTTP_NO_HEADER_INDEX)) {
			if (win_read_body(req, output, deadline, job)) {
				code = (long) status;
			}
			else {
			}
		}
		else {
		}
		WinHttpCloseHandle(req);
	}
	else {
	}
	if (conn != NULL) {
		WinHttpCloseHandle(conn);
	}
	else {
	}
	free(wurl);
	return code;
}


static unsigned __stdcall win_thread(void *ptr) {
	win_job_st *job = ptr;
	// one session for all of the transfers, which is what keeps the connection
	// open between them
	HINTERNET session = WinHttpOpen(L"uvcan",
			WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
			WINHTTP_NO_PROXY_BYPASS, 0);
	if (session != NULL) {
		int t = job->cfg.timeout_s * 1000;
		WinHttpSetTimeouts(session, WIN_CONNECT_TIMEOUT_MS,
				WIN_CONNECT_TIMEOUT_MS, t, t);
		// asked for, as Windows 8.1 and older do not offer it by themselves
		DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
		DWORD protos13 = protos | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
		if (!WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS,
				&protos13, sizeof(protos13)))
#endif
		{
			WinHttpSetOption(session, WINHTTP_OPTION_SECURE_PROTOCOLS,
					&protos, sizeof(protos));
		}
		for (uint8_t i = 0; i < job->cfg.count; i++) {
			job->codes[i] = win_fetch(session, job, job->cfg.urls[i],
					job->cfg.outputs[i]);
		}
		WinHttpCloseHandle(session);
	}
	else {
	}
	InterlockedExchange(&job->done, 1);
	return 0;
}


/// @brief: Makes the requests of *cfg*, logging the progress when *logged*.
static int win_run(const char *cfg, long *codes, int max_codes, bool logged,
		uint64_t expected) {
	int n = 0;
	char *text = strdup(cfg);
	win_job_st *job = calloc(1, sizeof(*job));
	if ((text != NULL) && (job != NULL)) {
		req_cfg_parse(text, &job->cfg);
		HANDLE thread = (HANDLE) _beginthreadex(NULL, 0, &win_thread, job, 0,
				NULL);
		if (thread != NULL) {
			unsigned int logged_pct = 0;
			uint64_t logged_got = 0;
			while (InterlockedCompareExchange(&job->done, 0, 0) == 0) {
				if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
					// a command's callback, which is run before the scheduler
					Sleep(WIN_POLL_MS);
				}
				else {
					uv_rtos_task_delay(WIN_POLL_MS);
				}
				uint64_t got = (uint64_t) InterlockedCompareExchange64(
						&job->got, 0, 0);
				if (!logged) {
				}
				else if (expected > 0) {
					unsigned int pct = (unsigned int) ((got * 100u) / expected);
					if (pct >= (logged_pct + HTTP_PROGRESS_STEP)) {
						http_log_progress(got, expected);
						logged_pct = pct;
					}
					else {
					}
				}
				else if (got >= (logged_got + 1024u * 1024u)) {
					http_log_progress(got, 0);
					logged_got = got;
				}
				else {
				}
			}
			// done is the last thing the thread sets, so this does not block
			WaitForSingleObject(thread, INFINITE);
			CloseHandle(thread);
			for (uint8_t i = 0; (i < job->cfg.count) && (n < max_codes); i++) {
				codes[n++] = job->codes[i];
			}
		}
		else {
		}
	}
	else {
	}
	// both hold the password
	if (job != NULL) {
		SecureZeroMemory(job, sizeof(*job));
	}
	else {
	}
	if (text != NULL) {
		SecureZeroMemory(text, strlen(cfg));
	}
	else {
	}
	free(job);
	free(text);
	return n;
}


int uvhttp_curl_multi(const char *cfg, long *codes, int max_codes) {
	return win_run(cfg, codes, max_codes, false, 0);
}


long uvhttp_curl(const char *cfg) {
	long code = 0;
	(void) win_run(cfg, &code, 1, false, 0);
	return code;
}


long uvhttp_curl_logged(const char *cfg, const char *dest_path,
		uint64_t expected) {
	(void) dest_path;
	long code = 0;
	(void) win_run(cfg, &code, 1, true, expected);
	return code;
}

#endif

#endif /* CONFIG_TARGET_WEB || CONFIG_TARGET_WIN */


void uvhttp_err(char *err, unsigned int err_len, const char *msg) {
	if ((err != NULL) && (err_len > 0)) {
		strncpy(err, msg, err_len - 1);
		err[err_len - 1] = '\0';
	}
}


void uvhttp_status_err(long code, const char *what, char *err,
		unsigned int err_len) {
	if (code == 0) {
		uvhttp_err(err, err_len,
				"Could not reach the server (is curl installed and the URL "
				"correct?).");
	}
	else if (code == 401) {
		uvhttp_err(err, err_len, "Invalid username or password.");
	}
	else if (code == 403) {
		uvhttp_err(err, err_len, "This account may not read that fleet's files.");
	}
	else if (code == 404) {
		uvhttp_err(err, err_len,
				"No such fleet on the file server, or it has no files area yet.");
	}
	else {
		char m[128];
		snprintf(m, sizeof(m), "Server returned HTTP %ld %s.", code, what);
		uvhttp_err(err, err_len, m);
	}
}


bool uvhttp_sha256_file(const char *path, char *out, size_t out_len) {
	bool ret = false;
	// sha256sum rather than a hash implementation of our own: it is in
	// coreutils, so it is on every machine this runs on, and the one thing it
	// is asked to do is read a file we have just written ourselves. The path is
	// always one of ours, never anything a server said.
	//
	// Through system() and a temp file rather than popen(): the FreeRTOS POSIX
	// port drives its scheduler with signals, so a read from a popen() pipe is
	// interrupted (EINTR) and returns nothing, which read as "this file does
	// not match its checksum" -- an update that had downloaded perfectly would
	// be thrown away. glibc's system() retries the wait itself, which is why
	// the curl calls above have always been reliable.
	char out_path[256];
	uvhttp_tmp_path(out_path, sizeof(out_path), "http", "sha");
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "sha256sum '%s' > '%s' 2>/dev/null",
			path, out_path);
	int rc = system(cmd);
	if (rc != -1) {
		char *body = uvhttp_read_file(out_path);
		if (body != NULL) {
			// "<64 hex>  <path>"; the hash is everything up to the first space
			char *sp = strchr(body, ' ');
			if (sp != NULL) {
				*sp = '\0';
			}
			else {
			}
			if ((strlen(body) == 64) && (out_len > 64)) {
				snprintf(out, out_len, "%s", body);
				ret = true;
			}
			else {
			}
			free(body);
		}
		else {
		}
	}
	else {
	}
	remove(out_path);
	return ret;
}
