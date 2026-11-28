/* Process spawning, dual-socket sway IPC, and click-region bookkeeping.
 *
 * Sway IPC uses TWO separate UNIX domain sockets as required by the i3/sway
 * IPC protocol:
 *   - cmd_fd : synchronous request/reply (GET_WORKSPACES, GET_TREE), guarded
 *              by short socket timeouts so a stalled compositor never blocks
 *              the bar indefinitely.
 *   - ev_fd  : dedicated SUBSCRIBE stream for asynchronous workspace/window
 *              events. Sharing a single socket between SUBSCRIBE and requests
 *              desynchronises the protocol whenever an event arrives mid-query.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "bar.h"

unsigned long
now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)(ts.tv_nsec / 1000000);
}

/* Close all inherited file descriptors >= 3 in a freshly forked child so
 * spawned menus/apps never hold open the bar's Wayland or Sway IPC sockets. */
static void
close_extra_fds(void)
{
	long maxfd = sysconf(_SC_OPEN_MAX);

	if (maxfd < 0 || maxfd > 4096)
		maxfd = 4096;
	for (int fd = 3; fd < (int)maxfd; fd++)
		close(fd);
}

static void
detach_stdio(void)
{
	int fd = open("/dev/null", O_RDWR);

	if (fd >= 0) {
		dup2(fd, STDIN_FILENO);
		dup2(fd, STDOUT_FILENO);
		dup2(fd, STDERR_FILENO);
		if (fd > STDERR_FILENO)
			close(fd);
	}
}

pid_t
spawn_child(const char *cmd)
{
	pid_t pid;

	if (!cmd || !*cmd)
		return -1;

	pid = fork();
	if (pid < 0)
		return -1;
	if (pid == 0) {
		setsid();
		detach_stdio();
		close_extra_fds();
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	return pid;
}

void
spawn(const char *cmd)
{
	pid_t pid;

	if (!cmd || !*cmd)
		return;

	pid = fork();
	if (pid < 0)
		return;
	if (pid == 0) {
		pid_t g = fork();
		if (g < 0)
			_exit(0);
		if (g > 0)
			_exit(0);
		setsid();
		detach_stdio();
		close_extra_fds();
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127);
	}
	while (waitpid(pid, NULL, 0) < 0 && errno == EINTR)
		;
}

/* ---- click regions ---------------------------------------------------- */
void
add_region(Bar *b, int x, int y, int w, int h,
           const char *left, const char *middle, const char *right)
{
	HitRegion *r;

	if (b->region_count >= (int)(sizeof b->regions / sizeof b->regions[0]))
		return;

	r = &b->regions[b->region_count++];
	r->x = x;
	r->y = y;
	r->w = w;
	r->h = h;
	r->left = left ? strdup(left) : NULL;
	r->middle = middle ? strdup(middle) : NULL;
	r->right = right ? strdup(right) : NULL;
	r->tip = NULL;
}

void
set_region_tip(Bar *b, const char *tip)
{
	HitRegion *r;

	if (b->region_count <= 0)
		return;
	r = &b->regions[b->region_count - 1];
	free(r->tip);
	r->tip = tip ? strdup(tip) : NULL;
}

/* ---- sway IPC (dual sockets: cmd_fd + ev_fd) -------------------------- */
#define IPC_MAGIC "i3-ipc"
#define IPC_GET_WORKSPACES   1
#define IPC_SUBSCRIBE        2
#define IPC_GET_TREE         4

static int cmd_fd = -1;
static int ev_fd = -1;
static char *ipc_path;

static char *
ipc_socket_path(void)
{
	if (ipc_path)
		return ipc_path;

	const char *env = getenv("SWAYSOCK");
	if (env && *env) {
		ipc_path = strdup(env);
		return ipc_path;
	}
	env = getenv("I3SOCK");
	if (env && *env) {
		ipc_path = strdup(env);
		return ipc_path;
	}

	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (runtime && *runtime) {
		DIR *d = opendir(runtime);
		if (d) {
			struct dirent *e;
			while ((e = readdir(d)) != NULL) {
				if (strncmp(e->d_name, "sway-ipc.", 9) == 0) {
					size_t nlen = strlen(e->d_name);
					if (nlen > 5 && strcmp(e->d_name + nlen - 5, ".sock") == 0) {
						char path[512];
						if (snprintf(path, sizeof path, "%s/%s",
						             runtime, e->d_name) < (int)sizeof path) {
							ipc_path = strdup(path);
							closedir(d);
							return ipc_path;
						}
					}
				}
			}
			closedir(d);
		}
	}
	return NULL;
}

static int
ipc_open_socket(int with_timeout)
{
	char *path = ipc_socket_path();
	int fd;
	struct sockaddr_un addr;

	if (!path)
		return -1;

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;

	if (with_timeout) {
		struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
		setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	}

	memset(&addr, 0, sizeof addr);
	addr.sun_family = AF_UNIX;
	strncpy(addr.sun_path, path, sizeof addr.sun_path - 1);

	if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int
write_full(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t sent = 0;

	while (sent < len) {
		ssize_t w = write(fd, p + sent, len - sent);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (w == 0)
			return -1;
		sent += (size_t)w;
	}
	return 0;
}

static int
read_full(int fd, void *buf, size_t len)
{
	unsigned char *p = buf;
	size_t got = 0;

	while (got < len) {
		ssize_t r = read(fd, p + got, len - got);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return -1;
		got += (size_t)r;
	}
	return 0;
}

static int
ipc_roundtrip(int *fdp, int type, const char *payload, char *out, size_t outsz)
{
	if (*fdp < 0)
		*fdp = ipc_open_socket(1);
	if (*fdp < 0)
		return -1;

	uint32_t len = payload ? (uint32_t)strlen(payload) : 0;
	uint32_t utype = (uint32_t)type;
	char hdr[14];
	memcpy(hdr, IPC_MAGIC, 6);
	memcpy(hdr + 6, &len, 4);
	memcpy(hdr + 10, &utype, 4);

	if (write_full(*fdp, hdr, sizeof hdr) < 0)
		goto fail;
	if (len && write_full(*fdp, payload, len) < 0)
		goto fail;

	char rhdr[14];
	if (read_full(*fdp, rhdr, sizeof rhdr) < 0)
		goto fail;
	if (memcmp(rhdr, IPC_MAGIC, 6) != 0)
		goto fail;

	uint32_t rlen, rtype;
	memcpy(&rlen, rhdr + 6, 4);
	memcpy(&rtype, rhdr + 10, 4);

	size_t take = (out && outsz > 0)
	                  ? (rlen < outsz - 1 ? rlen : outsz - 1)
	                  : 0;
	if (take > 0 && read_full(*fdp, out, take) < 0)
		goto fail;

	size_t rem = rlen - take;
	while (rem > 0) {
		char scratch[1024];
		size_t want = rem < sizeof scratch ? rem : sizeof scratch;
		if (read_full(*fdp, scratch, want) < 0)
			goto fail;
		rem -= want;
	}
	if (out && outsz > 0)
		out[take] = '\0';

	if (rtype != utype)
		goto fail;

	return (int)take;

fail:
	close(*fdp);
	*fdp = -1;
	return -1;
}

int
sway_get_workspaces(char *out, size_t outsz)
{
	return ipc_roundtrip(&cmd_fd, IPC_GET_WORKSPACES, NULL, out, outsz) < 0 ? -1 : 0;
}

void
sway_close_events(void)
{
	if (ev_fd >= 0) {
		close(ev_fd);
		ev_fd = -1;
	}
}

int
sway_subscribe(void)
{
	char buf[256];

	sway_close_events();
	ev_fd = ipc_open_socket(1);
	if (ev_fd < 0)
		return -1;

	if (ipc_roundtrip(&ev_fd, IPC_SUBSCRIBE, "[\"workspace\",\"window\"]",
	                  buf, sizeof buf) < 0) {
		sway_close_events();
		return -1;
	}

	/* Event socket stays open for passive polling; remove timeout so partial
	 * reads never drop the subscription on idle, while poll() handles wakeup. */
	{
		struct timeval tv = { .tv_sec = 0, .tv_usec = 500000 };
		setsockopt(ev_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	}
	return 0;
}

int
sway_fd(void)
{
	return ev_fd;
}

int
sway_pending(void)
{
	if (ev_fd < 0)
		return 0;
	struct pollfd p = { .fd = ev_fd, .events = POLLIN };
	int r = poll(&p, 1, 0);
	if (r <= 0)
		return 0;
	if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) {
		sway_close_events();
		return 0;
	}
	return (p.revents & POLLIN) != 0;
}

void
sway_read_event(void)
{
	if (ev_fd < 0)
		return;

	char hdr[14];
	if (read_full(ev_fd, hdr, sizeof hdr) < 0 ||
	    memcmp(hdr, IPC_MAGIC, 6) != 0) {
		sway_close_events();
		return;
	}

	uint32_t rlen;
	memcpy(&rlen, hdr + 6, 4);
	while (rlen > 0) {
		char scratch[1024];
		size_t want = rlen < sizeof scratch ? rlen : sizeof scratch;
		if (read_full(ev_fd, scratch, want) < 0) {
			sway_close_events();
			return;
		}
		rlen -= (uint32_t)want;
	}
}

/* ---- minimal JSON helpers for sway's tree ----------------------------- */
static void
json_str(const char *p, char *buf, size_t bufsz)
{
	size_t i = 0;

	if (!bufsz)
		return;
	buf[0] = '\0';
	if (!p || *p != '"')
		return;
	p++;

	while (*p && *p != '"' && i + 1 < bufsz) {
		if (*p == '\\' && p[1]) {
			p++;
			switch (*p) {
			case 'n': buf[i++] = '\n'; break;
			case 't': buf[i++] = '\t'; break;
			case 'r': buf[i++] = '\r'; break;
			case 'b': buf[i++] = '\b'; break;
			case 'f': buf[i++] = '\f'; break;
			case 'u': {
				unsigned cp = 0;
				int k, ok = 1;

				for (k = 1; k <= 4; k++) {
					char c = p[k];
					if (!c) { ok = 0; break; }
					cp <<= 4;
					if (c >= '0' && c <= '9')      cp |= (unsigned)(c - '0');
					else if (c >= 'a' && c <= 'f') cp |= (unsigned)(c - 'a' + 10);
					else if (c >= 'A' && c <= 'F') cp |= (unsigned)(c - 'A' + 10);
					else { ok = 0; break; }
				}
				if (!ok)
					break;
				p += 4;
				if (cp < 0x80) {
					buf[i++] = (char)cp;
				} else if (cp < 0x800) {
					if (i + 2 < bufsz) {
						buf[i++] = (char)(0xC0 | (cp >> 6));
						buf[i++] = (char)(0x80 | (cp & 0x3F));
					}
				} else {
					if (i + 3 < bufsz) {
						buf[i++] = (char)(0xE0 | (cp >> 12));
						buf[i++] = (char)(0x80 | ((cp >> 6) & 0x3F));
						buf[i++] = (char)(0x80 | (cp & 0x3F));
					}
				}
				break;
			}
			default: buf[i++] = *p; break;
			}
			p++;
		} else {
			buf[i++] = *p++;
		}
	}
	buf[i] = '\0';
}

static const char *
skip_ws(const char *p)
{
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
		p++;
	return p;
}

static const char *
json_skip_value(const char *p)
{
	p = skip_ws(p);

	if (*p == '"') {
		p++;
		while (*p && *p != '"') {
			if (*p == '\\' && p[1])
				p++;
			p++;
		}
		return *p ? p + 1 : p;
	}

	if (*p == '{' || *p == '[') {
		char open = *p;
		char close = (open == '{') ? '}' : ']';
		int depth = 0;

		while (*p) {
			if (*p == '"') {
				p++;
				while (*p && *p != '"') {
					if (*p == '\\' && p[1])
						p++;
					p++;
				}
				if (*p)
					p++;
				continue;
			}
			if (*p == open) {
				depth++;
			} else if (*p == close) {
				depth--;
				if (!depth)
					return p + 1;
			}
			p++;
		}
		return p;
	}

	while (*p && *p != ',' && *p != '}' && *p != ']')
		p++;
	return p;
}

static const char *
json_field(const char *obj, const char *key)
{
	const char *p;

	if (!obj || *obj != '{')
		return NULL;

	p = skip_ws(obj + 1);

	while (*p && *p != '}') {
		char name[64];
		const char *keystart = p;
		const char *q;

		if (*p != '"')
			return NULL;

		q = p + 1;
		while (*q && *q != '"') {
			if (*q == '\\' && q[1])
				q++;
			q++;
		}
		if (!*q)
			return NULL;

		json_str(keystart, name, sizeof name);

		p = skip_ws(q + 1);
		if (*p != ':')
			return NULL;
		p = skip_ws(p + 1);

		if (strcmp(name, key) == 0)
			return p;

		p = json_skip_value(p);
		p = skip_ws(p);

		if (*p == ',') {
			p = skip_ws(p + 1);
			continue;
		}
		break;
	}
	return NULL;
}

/* Recursively walk sway's container tree ("nodes" and "floating_nodes") to
 * locate the focused client window. Walking the real JSON structure avoids
 * backwards brace scanning (which breaks on titles containing '{' or '}') and
 * handles both Wayland (app_id) and XWayland (window_properties) clients. */
static int
find_focused_in_obj(const char *obj, const char **name_out, const char **app_out,
                    int depth)
{
	const char *focused, *type, *app, *wprops, *name;
	const char *arr;

	if (!obj || *obj != '{' || depth > 64)
		return 0;

	focused = json_field(obj, "focused");
	if (focused && strncmp(focused, "true", 4) == 0) {
		type = json_field(obj, "type");
		app = json_field(obj, "app_id");
		wprops = json_field(obj, "window_properties");

		int is_client = 0;
		if (app && *app == '"')
			is_client = 1;
		else if (wprops && *wprops == '{')
			is_client = 1;
		else if (type && (strncmp(type, "\"con\"", 5) == 0 ||
		                  strncmp(type, "\"floating_con\"", 14) == 0)) {
			const char *pid = json_field(obj, "pid");
			if (pid && *pid >= '1' && *pid <= '9')
				is_client = 1;
		}

		if (is_client) {
			name = json_field(obj, "name");
			if (name && *name == '"') {
				*name_out = name;
				if (app_out) {
					if (app && *app == '"')
						*app_out = app;
					else if (wprops && *wprops == '{')
						*app_out = json_field(wprops, "class");
					else
						*app_out = NULL;
				}
				return 1;
			}
		}
	}

	/* Recurse into "nodes" and "floating_nodes". */
	for (int k = 0; k < 2; k++) {
		arr = json_field(obj, k == 0 ? "nodes" : "floating_nodes");
		if (!arr || *arr != '[')
			continue;
		const char *p = skip_ws(arr + 1);
		while (*p && *p != ']') {
			if (*p == '{') {
				if (find_focused_in_obj(p, name_out, app_out, depth + 1))
					return 1;
			}
			p = json_skip_value(p);
			p = skip_ws(p);
			if (*p == ',')
				p = skip_ws(p + 1);
		}
	}
	return 0;
}

int
sway_get_active_app(char *out, size_t outsz, char *cls, size_t clssz)
{
	static char buf[262144];
	int n = ipc_roundtrip(&cmd_fd, IPC_GET_TREE, NULL, buf, sizeof buf);
	const char *app = NULL;
	const char *name = NULL;
	const char *root;

	if (out && outsz)
		out[0] = '\0';
	if (cls && clssz)
		cls[0] = '\0';
	if (n <= 0)
		return -1;

	root = skip_ws(buf);
	if (!find_focused_in_obj(root, &name, &app, 0))
		return 1;   /* valid tree, no focused client (e.g. empty workspace) */

	if (out && outsz && name)
		json_str(name, out, outsz);
	if (cls && clssz && app)
		json_str(app, cls, clssz);
	return 0;
}
