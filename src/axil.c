/**
 * @page axil axil(1)
 * @brief axil command-line tool — HTTP(S) + WebSocket(S) server daemon.
 *
 * ## Overview
 *
 * `axil` runs the axil server: an HTTP/WebSocket daemon with ordered Xylem
 * module loading, TLS certificate mappings, authentication and PTY/environment
 * handling. It daemonizes into the background by default; pass `-d` to stay in
 * the foreground. `axil -?` prints the option synopsis.
 *
 * ## Usage
 *
 * ```
 * axil [-Adr?] [-C PATH] [-k CERT] [-K PATH] [-p PORT] [-s PORT] [-B BYTES] [-m MODS]
 * ```
 *
 * ## Options
 *
 *  - `-p PORT`    HTTP listen port (`axil_config.port`).
 *  - `-s PORT`    HTTPS listen port (POSIX; `axil_config.ssl_port`, used when
 *                 TLS is active).
 *  - `-C PATH`    change (chdir) to PATH before starting up
 *                 (`axil_config.chroot`). As root it is a real chroot(2) plus
 *                 `chdir("/")`; otherwise a plain chdir. Startup order is:
 *                 `-m` modules load (host paths) → platform init_pre_bind()
 *                 does the chroot/chdir → `axil_post_chroot()` fires → bind →
 *                 serve. Modules loading files after `-C` resolve them inside
 *                 the jail.
 *  - `-K PATH`    load SSL certificate mappings from file (POSIX); one
 *                 `domain:cert:key` entry per line.
 *  - `-k CERT`    add a single SSL certificate mapping `domain:cert:key`.
 *  - `-B BYTES`   maximum POST body size in bytes (default: 10485760).
 *  - `-m MODS`    colon-separated list of module paths to load (see
 *                 **Modules** below).
 *  - `-A`         auto-authenticate all WebSocket connections
 *                 (development/testing; authenticates as the current user).
 *  - `-d`         don't detach (run in the foreground).
 *  - `-r`         root multiplex mode (`axil_config.flags |= AXIL_ROOT`).
 *  - `-?`         display this message.
 *
 * ## Modules
 *
 * `-m MODS` loads dynamic modules through the libxylem module system
 * (`xy_load`). Each module may register HTTP/WS handlers, commands and
 * `on_axil_*` hooks (see <ttypt/axil-xy.h>). Multiple modules are
 * colon-separated in a single `-m` value:
 *
 * ```
 * axil -d -p 8888 -m /path/to/libaxil-tty.so:/path/to/libaxil-cgi.so
 * ```
 *
 * Repeated `-m` flags are **not** additive — only the last value is used.
 * Sibling modules: `libaxil-tty` (browser terminal / WebSocket PTY support,
 * provides `axil_pty()`) and `libaxil-cgi` (CGI fallback for executable
 * `./index.sh`).
 *
 * ## TLS
 *
 * `-k CERT` and `-K PATH` accept `domain:cert:key` certificate mappings; `-s
 * PORT` sets the HTTPS port. A certificates file loaded with `-K` holds one
 * mapping per line:
 *
 * ```
 * example.com:cert.pem:key.pem
 * ```
 *
 * ## Authentication
 *
 * WebSocket connections authenticate by default: `axil_auth_check` resolves
 * the `QSESSION=<token>` cookie to a user. `-A` bypasses this for
 * development/testing, authenticating every connection as the current user.
 *
 * ## Examples
 *
 * ```
 * axil -d -p 8888                                  # foreground HTTP server
 * axil -p 80                                       # daemonized HTTP server
 * sudo axil -C /var/www -K certs.txt -d           # HTTPS from cert file
 * axil -d -p 8080 -k example.com:cert.pem:key.pem # single TLS mapping
 * axil -A -d -p 4242 -m libaxil-auren              # auto-auth WS + module
 * ```
 *
 * ## Notes
 *
 * - POSIX vs Windows: TLS, privilege handling, process execution and fd
 *   watching are POSIX-only; Windows builds handle HTTP/WS only.
 * - Responses are served with cross-origin isolation headers
 *   (COOP/COEP/CORP); static `.wasm` files are served as `application/wasm`.
 * - The binary defaults to daemon mode (`AXIL_DETACH`); `-d` keeps it in the
 *   foreground (useful under a supervisor such as `start.sh`).
 *
 * @see axil_main
 * @see axil_auth
 * @see axil_ws_handler
 * @see axil_config
 * @see axil_register
 */
#include "./../include/ttypt/axil.h"

#include <unistd.h>
#include <signal.h>

#include <ttypt/stele.h>
#include <ttypt/corm.h>
#include <ttypt/xy.h>

struct xy_ctx xy;

XY_DECL(const char *, get_session_user,
    const char *, token);

#ifdef _WIN32
#include <winsock2.h>
typedef SOCKET socket_t;
#else
#include <pwd.h>
#include <sys/select.h>
typedef int socket_t;
#endif

XY_DEF(int, on_axil_post_chroot, void);
XY_DEF(int, on_axil_post_bind, void);
XY_DEF(int, on_axil_exit, int, i);
XY_DEF(int, on_axil_update, unsigned long long, dt);
XY_DEF(int, on_axil_vim, socket_t, fd, int, argc, char **, argv);
XY_DEF(int, on_axil_command, socket_t, fd, int, argc, char **, argv);
XY_DEF(int, on_axil_flush, socket_t, fd, int, argc, char **, argv);
XY_DEF(int, on_axil_connect, socket_t, fd);
XY_DEF(int, on_axil_disconnect, socket_t, fd);
XY_DEF(int, on_axil_tick, socket_t, fd);
XY_DEF(int, on_axil_parse,
    socket_t, fd,
    unsigned char *, input,
    int, nread);

void exit_all(int i) {
	// close databases here
	on_axil_exit(i);

	stl_closelog();
#ifndef _WIN32
	sync();
#endif

	if (i)
		exit(i);
}

/* A fault must not be able to pose as a clean shutdown: exit_all() closes the
 * log, syncs and returns, which is how a null dispatch on a successful login
 * took the daemon down without a single trace. Log the signal, put the default
 * handler back and re-raise so the kernel writes the core. */
static void
segv_fault(int sig) {
	signal(sig, SIG_DFL);
	stl_syslog(STL_LOG_ERR, "fatal signal %d -- dumping core", sig);
	stl_closelog();
	raise(sig);
	_exit(128 + sig);
}

void
usage(char *prog) {
	fprintf(stderr, "Usage: %s [-Adlr?] [-C PATH] [-u USER] [-U PATH] [-k CERT] [-K PATH] [-p PORT] [-s PORT] [-B BYTES] [-D PREFIX] [-P PREFIX=TARGET] [-m MODS]\n", prog);
	fprintf(stderr, "    Options:\n");
	fprintf(stderr, "        -p PORT              specify HTTP server port\n");
	fprintf(stderr, "        -s PORT              specify HTTPS server port (POSIX)\n");
	fprintf(stderr, "        -C PATH              change directory to PATH before starting up\n");
	fprintf(stderr, "        -u USER              drop privileges permanently to USER after bind (POSIX)\n");
	fprintf(stderr, "        -U PATH              listen on AF_UNIX socket PATH instead of HTTP TCP (POSIX)\n");
	fprintf(stderr, "        -K PATH              load SSL certificate mappings from file (POSIX)\n");
	fprintf(stderr, "        -k CERT              add single SSL certificate mapping domain:cert:key\n");
	fprintf(stderr, "        -B BYTES             maximum POST body size in bytes (default: 10485760)\n");
	fprintf(stderr, "        -D PREFIX            deny URL prefix with 403 Forbidden (repeatable)\n");
	fprintf(stderr, "        -P PREFIX=TARGET     reverse-proxy URL prefix to host:port or unix:/path (repeatable)\n");
	fprintf(stderr, "        -m MODS              colon-separated list of module paths to load\n");
	fprintf(stderr, "        -A                   auto-authenticate all WebSocket connections\n");
	fprintf(stderr, "        -d                   don't detach\n");
	fprintf(stderr, "        -l                   bind listening sockets to 127.0.0.1 only\n");
	fprintf(stderr, "        -r                   root multiplex mode\n");
	fprintf(stderr, "        -?                   display this message.\n");
}

static int
parse_proxy_arg(const char *arg)
{
	const char *eq = strchr(arg, '=');
	if (!eq || eq == arg || !eq[1])
		return -1;

	char prefix[256];
	size_t plen = (size_t)(eq - arg);
	if (plen >= sizeof(prefix))
		return -1;
	memcpy(prefix, arg, plen);
	prefix[plen] = '\0';

	if (strncmp(eq + 1, "unix:", 5) == 0) {
		if (!eq[6])
			return -1;
		return axil_proxy_prefix(prefix, eq + 1, 0);
	}

	const char *colon = strrchr(eq + 1, ':');
	if (!colon || colon == eq + 1 || !colon[1])
		return -1;

	char host[128];
	size_t hlen = (size_t)(colon - (eq + 1));
	if (hlen >= sizeof(host))
		return -1;
	memcpy(host, eq + 1, hlen);
	host[hlen] = '\0';

	char *end = NULL;
	unsigned long port = strtoul(colon + 1, &end, 10);
	if (!end || *end != '\0' || port == 0 || port > 65535UL)
		return -1;

	return axil_proxy_prefix(prefix, host, (unsigned short)port);
}

int
axil_cli(int argc, char *argv[])
{
	register int c;
	char *mods = NULL;

	optind = 1;
	stl_openlog("axil");

	axil_config.flags |= AXIL_DETACH;

	while ((c = getopt(argc, argv, "?AdlrK:k:C:u:U:p:s:B:D:P:m:"))
			!= -1) switch (c)
	{
		case 'A': axil_config.flags |= AXIL_AUTOAUTH; break;
		case 'd': axil_config.flags &= ~AXIL_DETACH; break;
		case 'l': axil_config.flags |= AXIL_LOOPBACK; break;
		case 'p': axil_config.port = atoi(optarg); break;
		case 'C': axil_config.chroot = optarg; break;
		case 'u': axil_config.user = optarg; break;
		case 'U': axil_config.unix_sock = optarg; break;
		case 'K':
		case 'k': break;
		case 'r': axil_config.flags |= AXIL_ROOT; break;
		case 's': axil_config.ssl_port = atoi(optarg);
			  break;
		case 'B': axil_config.max_body_size = (size_t)strtoull(optarg, NULL, 10); break;
		case 'D':
			  if (axil_deny_prefix(optarg) != 0) {
				  fprintf(stderr, "Invalid -D deny prefix: %s\n", optarg);
				  return 1;
			  }
			  break;
		case 'P':
			  if (parse_proxy_arg(optarg) != 0) {
				  fprintf(stderr, "Invalid -P proxy spec (expected /prefix=host:port or /prefix=unix:/path): %s\n", optarg);
				  return 1;
			  }
			  break;
		case 'm': mods = optarg; break;
		default:
			  usage(*argv);
			  return 1;
	}

	optind = 1;

#ifndef _WIN32
	while ((c = getopt(argc, argv, "?AdlrK:k:C:u:U:p:s:B:D:P:m:"))
			!= -1)
	{
		switch (c) {
		case 'K':
			axil_certs_add(optarg);
			break;

		case 'k':
			axil_cert_add(optarg);
			break;
			
		default: break;
		}
	}
#endif

	signal(SIGSEGV, segv_fault);

	srand(getpid());

	if (axil_config.chroot && chdir(axil_config.chroot) != 0) {
		fprintf(stderr, "Failed to chdir to %s\n", axil_config.chroot);
		return 1;
	}

	axil_register("GET", do_GET, CF_NOAUTH | CF_NOTRIM);
	axil_register("HEAD", do_HEAD, CF_NOAUTH | CF_NOTRIM);
	axil_register("POST", do_POST, CF_NOAUTH | CF_NOTRIM);
	axil_register("PUT", do_PUT, CF_NOAUTH | CF_NOTRIM);
	axil_register("DELETE", do_DELETE, CF_NOAUTH | CF_NOTRIM);
	axil_register("OPTIONS", do_OPTIONS, CF_NOAUTH | CF_NOTRIM);

	xy_init();

	if (mods) {
		char *p = mods, *sep;
		do {
			sep = strchr(p, ':');
			if (sep) *sep = '\0';
			xy_load(p);
			if (sep) { *sep = ':'; p = sep + 1; }
		} while (sep);
	}

	axil_main();

	// temporary
	exit_all(0);

	return 0;
}

#ifndef AXIL_NO_MAIN
int
main(int argc, char *argv[])
{
	return axil_cli(argc, argv);
}
#endif

static int find_cookie_val(const char *cookie, const char *name, char *out, size_t out_len) {
	if (!cookie || !name || !out || out_len == 0) return -1;
	size_t nlen = strlen(name);
	const char *p = cookie;
	while (p && *p) {
		while (*p == ' ' || *p == '\t') p++;
		const char *eq = strchr(p, '=');
		if (!eq) break;
		if ((size_t)(eq - p) == nlen && strncmp(p, name, nlen) == 0) {
			eq++;
			const char *end = strchr(eq, ';');
			if (end) {
				size_t len = (size_t)(end - eq);
				if (len >= out_len) len = out_len - 1;
				strncpy(out, eq, len);
				out[len] = '\0';
			} else {
				strncpy(out, eq, out_len - 1);
				out[out_len - 1] = '\0';
			}
			return 0;
		}
		p = strchr(eq, ';');
		if (p) p++;
	}
	return -1;
}

char *axil_auth_check(socket_t fd) {
	static char token[BUFSIZ];
	char cookie[ENV_VALUE_LEN];
	const char *username;

	if (axil_env_get(fd, cookie, sizeof(cookie), "HTTP_COOKIE"))
		return NULL;

	char cookie_name[64] = "QSESSION";
	const char *env_cookie = getenv("AXIL_COOKIE_NAME");
	if (env_cookie && *env_cookie) {
		strncpy(cookie_name, env_cookie, sizeof(cookie_name) - 1);
		cookie_name[sizeof(cookie_name) - 1] = '\0';
	} else if (axil_config.port != 0 && axil_config.port != 80 && axil_config.port != 443 && axil_config.port != 8080) {
		snprintf(cookie_name, sizeof(cookie_name), "QSESSION_%u", axil_config.port);
	}

	/* 1. Check primary (port-qualified or configured) cookie name */
	if (find_cookie_val(cookie, cookie_name, token, sizeof(token)) == 0) {
		username = get_session_user(token);
		if (username) return (char *)username;
	}

	/* 2. Fall back to standard QSESSION if primary was port-qualified */
	if (strcmp(cookie_name, "QSESSION") != 0) {
		if (find_cookie_val(cookie, "QSESSION", token, sizeof(token)) == 0) {
			username = get_session_user(token);
			if (username) return (char *)username;
		}
	}

	return NULL;
}

int axil_post_chroot(void)
{
	return on_axil_post_chroot();
}

void axil_post_bind(void)
{
	on_axil_post_bind();
}

void
axil_update(unsigned long long dt)
{
	on_axil_update(dt);
}

void axil_vim(socket_t fd, int argc, char *argv[])
{
	if (!(axil_flags(fd) & DF_AUTHENTICATED))
		return;

	on_axil_vim(fd, argc, argv);
}

void axil_command(socket_t fd, int argc, char *argv[])
{
	on_axil_command(fd, argc, argv);
}

void axil_flush(socket_t fd, int argc, char *argv[])
{
	on_axil_flush(fd, argc, argv);
}

int axil_connect(socket_t fd) {
	if (axil_config.flags & AXIL_AUTOAUTH) {
#ifndef _WIN32
		struct passwd *pw = getpwuid(geteuid());
		axil_auth(fd, pw ? pw->pw_name : "root");
#else
		axil_auth(fd, "root");
#endif
		/* Record that the identity above was published rather than proven.
		 * axil_auth() sets DF_AUTHENTICATED, so without this a descriptor
		 * would be indistinguishable from a genuinely authenticated one --
		 * and under -A the name is literally the operator's own, so even a
		 * name comparison cannot tell them apart. axil_set_flags() assigns
		 * rather than ors, so the existing bits must be preserved. */
		if (FD_VALID(fd))
			axil_set_flags(fd, axil_flags(fd) | DF_AUTH_AUTO);
	}
	on_axil_connect(fd);
	return !!(axil_config.flags & AXIL_AUTOAUTH);
}

void axil_disconnect(socket_t fd) {
	/* No DF_AUTHENTICATED gate here on purpose. A module can attach a pty and
	 * spawn a child to an *unauthenticated* descriptor (a raw telnet terminal,
	 * a /tty GET), so gating teardown on authentication means a connection that
	 * holds a pty and a live child can never be cleaned up. The kernel then
	 * recycles the fd to an unrelated request, and the module's fd-keyed state
	 * -- plus the pty itself -- silently attaches to it. Modules self-gate: they
	 * return early for a descriptor they do not own. See axil.h for the contract
	 * and SECURITY.md finding S5.4. */
	on_axil_disconnect(fd);
}

void axil_fd_tick(socket_t fd) {
  on_axil_tick(fd);
}

int axil_parse(
    socket_t fd,
    unsigned char * input,
    int nread)
{
  return on_axil_parse(fd, input, nread);
}
