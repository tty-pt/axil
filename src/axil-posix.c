#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE 1
#define _DEFAULT_SOURCE 1
#define _GNU_SOURCE 1

#include "axil-internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define AXIL_IOS 1
#else
#define AXIL_IOS 0
#endif

/* Explicit declarations for functions hidden by _XOPEN_SOURCE */
#if defined(__APPLE__) && !AXIL_IOS
int chroot(const char *);
int daemon(int, int);
int setgroups(int, const gid_t *);
int initgroups(const char *, int); /* macOS uses int for gid */
#endif

#ifdef __OpenBSD__
int chroot(const char *);
int daemon(int, int);
int setgroups(int, const gid_t *);
int initgroups(const char *, gid_t); /* OpenBSD uses gid_t */
#endif

/* OpenBSD may not define ECHOCTL */
#ifndef ECHOCTL
#define ECHOCTL 0
#endif

#include <openssl/crypto.h>
#include <openssl/rand.h>
#include <ttypt/stele.h>
#include "../include/ttypt/corm.h"

static char *statics_mmap;
static size_t statics_len = 0;

static char *autoindex_mmap;
static size_t autoindex_len = 0;

static char *cache_mmap;
static size_t cache_len = 0;

static struct passwd axil_pw;
static int axil_is_chrooted = 0;

#if !AXIL_IOS
static int axil_drop_ready = 0;
static uid_t axil_drop_uid = 0;
static gid_t axil_drop_gid = 0;
static gid_t axil_drop_groups[64];
static int axil_drop_ngroups = 0;
static unsigned char axil_privsep_secret[32];
static int axil_privsep_secret_ready = 0;
#endif

#define ENV_CAP 0xFF

int axil_exec_loop(int cfd);

static char **axil_env_prep(socket_t fd)
{
	struct descr *d = &descr_map[fd];
	char **env = malloc(ENV_CAP * sizeof(char *));
	unsigned cur;
	size_t count = 0;
	const void *key, *value;

	cur = corm_iter(d->env_hd, NULL, 0);
	while (corm_next(&key, &value, cur)) {
		char *envstr = malloc(ENV_LEN);
		env[count++] = envstr;
		snprintf(envstr, ENV_LEN, "%s=%s", (char *)key, (char *)value);
	}

	env[count] = NULL;

	return env;
}

static void axil_pw_free(struct passwd *target)
{
	free(target->pw_name);
	free(target->pw_shell);
	free(target->pw_dir);
}

static void axil_pw_copy(struct passwd *target, struct passwd *origin)
{
	*target = *origin;
	target->pw_name = origin->pw_name ? strdup(origin->pw_name) : NULL;
	target->pw_shell = origin->pw_shell ? strdup(origin->pw_shell) : NULL;
	target->pw_dir = origin->pw_dir ? strdup(origin->pw_dir) : NULL;
	target->pw_passwd = NULL;
}

ssize_t axil_mmap(char **mapped, char *file)
{
	int fd = open(file, O_RDONLY);

	if (fd < 0)
		return 0;

	struct stat sb;
	if (fstat(fd, &sb) == -1) {
		close(fd);
		return 0;
	}

	size_t file_size = sb.st_size;
	if (!file_size) {
		close(fd);
		return 0;
	}

	*mapped = mmap(
	        NULL, file_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	close(fd);

	if (*mapped == MAP_FAILED)
		return 0;

	return file_size;
}

char *axil_mmap_iter(char *start, size_t *pos_r)
{
	char *line = start + *pos_r;
	char *line_end = strchr(line, '\n');
	if (line_end)
		*line_end = '\0';
	*pos_r += strlen(line) + 1;
	return line;
}

static void axil_platform_init_pre_bind(void)
{
	char euname[BUFSIZ] = "root";
	int euid = 0;
	struct passwd *pw = getpwuid(geteuid());

	if (pw && pw->pw_name) {
		strncpy(euname, pw->pw_name, sizeof(euname) - 1);
		euname[sizeof(euname) - 1] = '\0';
	}
	axil_pw_free(&axil_pw);
	memset(&axil_pw, 0, sizeof(axil_pw));
	pw = getpwnam(euname);
	if (pw)
		axil_pw_copy(&axil_pw, pw);

#if !AXIL_IOS
	/* Resolve -u USER and its supplementary groups BEFORE chroot() so the
	 * chroot does not need /etc/passwd or /etc/group entries for the daemon user. */
	axil_drop_ready = 0;
	if (axil_config.user && axil_config.user[0]) {
		struct passwd *tpw = getpwnam(axil_config.user);
		if (!tpw) {
			fprintf(stderr, "axil: unknown user '%s'\n", axil_config.user);
			exit(1);
		}
		if (geteuid() != 0 && geteuid() != tpw->pw_uid) {
			fprintf(stderr, "axil: -u %s requires root (current euid=%u)\n",
			        axil_config.user, (unsigned)geteuid());
			exit(1);
		}
		axil_drop_uid = tpw->pw_uid;
		axil_drop_gid = tpw->pw_gid;
		axil_drop_ngroups = 0;
#ifdef __APPLE__
		int mac_groups[64];
		int ng = 64;
		if (getgrouplist(tpw->pw_name, (int)tpw->pw_gid, mac_groups, &ng) >= 0 && ng > 0) {
			if (ng > 64) ng = 64;
			for (int gi = 0; gi < ng; gi++)
				axil_drop_groups[gi] = (gid_t)mac_groups[gi];
			axil_drop_ngroups = ng;
		}
#else
		int ng = 64;
		if (getgrouplist(tpw->pw_name, tpw->pw_gid, axil_drop_groups, &ng) >= 0 && ng > 0) {
			axil_drop_ngroups = ng > 64 ? 64 : ng;
		}
#endif
		if (axil_drop_ngroups <= 0) {
			axil_drop_groups[0] = axil_drop_gid;
			axil_drop_ngroups = 1;
		}
		axil_pw_free(&axil_pw);
		memset(&axil_pw, 0, sizeof(axil_pw));
		axil_pw_copy(&axil_pw, tpw);
		axil_drop_ready = 1;
	}
	axil_privsep_secret_ready = 0;
	if (geteuid() == 0 && axil_drop_ready) {
		if (RAND_bytes(axil_privsep_secret,
		               (int)sizeof(axil_privsep_secret)) != 1) {
			fprintf(stderr, "axil: failed to generate privsep key\n");
			exit(1);
		}
		axil_privsep_secret_ready = 1;
	}
#endif

	axil_is_chrooted = 0;
	euid = geteuid();
	if (euid && !axil_config.chroot)
		axil_config.chroot = ".";
	if (!axil_config.chroot) {
		WARN("Running from cwd\n");
#if !AXIL_IOS
	} else if (!geteuid()) {
		CBUG(chroot(axil_config.chroot), "chroot\n");
		CBUG(chdir("/"), "chdir\n");
		axil_is_chrooted = 1;
#endif
	} else
		CBUG(chdir(axil_config.chroot), "axil_main chdir2\n");

	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);
	statics_len = axil_mmap(&statics_mmap, "./serve.allow");
	autoindex_len = axil_mmap(&autoindex_mmap, "./serve.autoindex");
	cache_len = axil_mmap(&cache_mmap, "./cache.allow");
}

void axil_privsep_key_wipe(void)
{
#if !AXIL_IOS
	OPENSSL_cleanse(axil_privsep_secret, sizeof(axil_privsep_secret));
	axil_privsep_secret_ready = 0;
#endif
}

int axil_privsep_key(unsigned char out[32])
{
#if AXIL_IOS
	(void)out;
	return -1;
#else
	if (!out || geteuid() != 0 || !axil_privsep_secret_ready)
		return -1;
	memcpy(out, axil_privsep_secret, sizeof(axil_privsep_secret));
	return 0;
#endif
}

int axil_drop_ids(uid_t *uid, gid_t *gid)
{
#if AXIL_IOS
	(void)uid;
	(void)gid;
	return -1;
#else
	if (!axil_drop_ready)
		return -1;
	if (uid)
		*uid = axil_drop_uid;
	if (gid)
		*gid = axil_drop_gid;
	return 0;
#endif
}

static void axil_platform_init_post_bind(void)
{
#if !AXIL_IOS
	axil_privsep_key_wipe();
	if (axil_drop_ready) {
		if (geteuid() == 0) {
			CBUG(setgroups((size_t)axil_drop_ngroups, axil_drop_groups), "setgroups\n");
			CBUG(setgid(axil_drop_gid), "setgid\n");
			CBUG(setuid(axil_drop_uid), "setuid\n");
		}
		if (geteuid() != axil_drop_uid || getegid() != axil_drop_gid) {
			fprintf(stderr, "axil: privilege drop to '%s' failed\n",
			        axil_config.user ? axil_config.user : "?");
			exit(1);
		}
	}
	if ((axil_srv_flags & AXIL_DETACH) && daemon(1, 1) != 0)
		exit(EXIT_SUCCESS);
#endif
}

int axil_peer_cred(socket_t fd, uid_t *uid, gid_t *gid)
{
	if (!FD_VALID(fd) || !(descr_map[fd].flags & DF_UNIX))
		return -1;
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__APPLE__)
	uid_t u = (uid_t)-1;
	gid_t g = (gid_t)-1;
	if (getpeereid(fd, &u, &g) != 0)
		return -1;
	if (uid) *uid = u;
	if (gid) *gid = g;
	return 0;
#elif defined(__linux__) && defined(SO_PEERCRED)
	struct ucred cr;
	socklen_t len = sizeof(cr);
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &len) != 0 ||
	    len != sizeof(cr))
		return -1;
	if (uid) *uid = cr.uid;
	if (gid) *gid = cr.gid;
	return 0;
#else
	(void)uid;
	(void)gid;
	return -1;
#endif
}

static void axil_platform_cleanup_descr(struct descr *d)
{
	if (d->flags & DF_AUTHENTICATED)
		axil_pw_free(&d->pw);
}

static void axil_platform_auth_try(socket_t fd)
{
	if (!axil_auth_check)
		return;
	char *user = axil_auth_check(fd);
	if (user)
		axil_auth(fd, user);
}

static void axil_platform_env_prep(socket_t fd)
{
	struct descr *d = &descr_map[fd];
	axil_env_put(fd, "DOCUMENT_ROOT",
	             axil_is_chrooted ? "" : (axil_config.chroot ? axil_config.chroot : ""));
	axil_env_put(fd, "HOME", d->pw.pw_dir ? d->pw.pw_dir : "");
}

static char *static_mapping_resolve(
        char *start, char *glob, const char *path, char *output,
        size_t output_len, struct stat *stat_buf)
{
	char candidate[BUFSIZ], resolved[BUFSIZ], root[BUFSIZ],
	        root_spec[BUFSIZ];
	char *aster = strchr(glob + 1, '*');
	char saved = *glob;
	size_t offset, root_len;
	int len;

	if (!aster)
		return NULL;
	offset = (size_t)(aster - (glob + 1));
	*glob = '\0';
	len = snprintf(root_spec, sizeof(root_spec), "./%s", start);
	if (len < 0 || (size_t)len >= sizeof(root_spec) ||
	    !stl_realpath(root_spec, root))
	{
		*glob = saved;
		return NULL;
	}
	len = snprintf(
	        candidate, sizeof(candidate), "./%s/%s", start, path + offset);
	*glob = saved;
	if (len < 0 || (size_t)len >= sizeof(candidate) ||
	    !stl_realpath(candidate, resolved) || strlen(resolved) >= output_len)
		return NULL;
	strcpy(output, resolved);

	root_len = strlen(root);
	if (strncmp(root, output, root_len) != 0 ||
	    (root_len != 1 && output[root_len] != '\0' &&
	     output[root_len] != '/'))
		return NULL;
	if (stat(output, stat_buf))
		return NULL;
	return output;
}

static char *
axil_platform_static_allowed(const char *path, struct stat *stat_buf)
{
	static char output[BUFSIZ];
	char *rstart = statics_mmap, *start, *out = NULL;
	size_t pos = 0;
	if (!statics_mmap)
		return NULL;

	do {
		start = axil_mmap_iter(rstart, &pos);
		char *glob = strchr(start, ' ');
		if (!glob)
			break;
		if (fnmatch(glob + 1, path, 0) == 0) {
			out = static_mapping_resolve(
			        start, glob, path, output, sizeof(output),
			        stat_buf);
			if (out)
				break;
		}
	} while (pos < statics_len);

	return out;
}

static char *
axil_platform_autoindex_allowed(const char *uri, struct stat *stat_buf)
{
	static char fs_path[BUFSIZ];
	char *rstart, *start, *out = NULL;
	size_t pos;

	// 1. Find the real filesystem path using serve.allow mappings
	rstart = statics_mmap;
	pos = 0;
	if (!statics_mmap)
		return NULL;

	do {
		start = axil_mmap_iter(rstart, &pos);
		char *glob = strchr(start, ' ');
		if (!glob)
			break;
		if (fnmatch(glob + 1, uri, 0) == 0) {
			if (static_mapping_resolve(
			            start, glob, uri, fs_path, sizeof(fs_path),
			            stat_buf) &&
			    S_ISDIR(stat_buf->st_mode))
			{
				// It's a valid directory. Now proceed to
				// step 2.
				out = fs_path;
				break;
			}
		}
	} while (pos < statics_len);

	if (!out)
		return NULL; // No valid directory found for this URI

	// 2. Now check if the ORIGINAL URI is approved for auto-indexing
	rstart = autoindex_mmap;
	pos = 0;
	if (!autoindex_mmap)
		return NULL;

	do {
		start = axil_mmap_iter(rstart, &pos);
		if (fnmatch(start, uri, 0) == 0) {
			// Success! Return the real filesystem path.
			return out;
		}
	} while (pos < autoindex_len);

	// Not in the autoindex list
	return NULL;
}

static void cache_directive_copy(const char *in, char *out, size_t outlen)
{
	size_t i, j;
	for (i = 0, j = 0; in[i] && j < outlen - 1; i++)
		if (in[i] != '\r' && in[i] != '\n')
			out[j++] = in[i];
	out[j] = '\0';
}

static int axil_platform_cache_policy(const char *uri, char *out, size_t outlen)
{
	char *rstart = cache_mmap, *start, *glob, save;
	size_t pos = 0;

	if (!cache_mmap || !uri || !out || !outlen)
		return 0;

	do {
		start = axil_mmap_iter(rstart, &pos);
		glob = strchr(start, ' ');
		if (!glob || !glob[1])
			continue;
		save = *glob;
		*glob = '\0';
		if (fnmatch(start, uri, 0) == 0) {
			cache_directive_copy(glob + 1, out, outlen);
			*glob = save;
			return 1;
		}
		*glob = save;
	} while (pos < cache_len);

	return 0;
}

int axil_auth(socket_t fd, char *username)
{
	struct descr *d;
	size_t len;

	/* The same descriptor bound S6.5 added to the axil_ws_* wrappers, and for
	 * the same reason: descr_map[] is [FD_SETSIZE] and this indexes it with
	 * whatever it is handed. Found by reading this function while fixing the
	 * line below it, not by the finding that asked for it. */
	if (!FD_VALID(fd)) {
		errno = EBADF;
		return -1;
	}

	d = &descr_map[fd];
	/* syserr(LOG_ERR, "axil_auth %d %s", fd, username); */

	/* strncpy() does not terminate the destination when the source fills or
	 * overruns it, and d->username is BUFSIZ (8192) bytes inside struct descr.
	 * An auth_check() returning a longer name -- an LDAP or SSO principal, a
	 * header value, anything an embedder forwards verbatim -- left the field
	 * unterminated, and both reads below then ran off the end of it into the
	 * adjacent descriptor state: axil_env_put() copied whatever it found there
	 * into the environment, where a handler or a child process can read it, and
	 * getpwnam() searched it for a match. Terminate explicitly.
	 *
	 * The truncation is logged rather than silent: a username quietly cut at
	 * 8191 bytes is worth knowing about, because the two halves no longer
	 * match. */
	len = strlen(username);
	strncpy(d->username, username, sizeof(d->username) - 1);
	d->username[sizeof(d->username) - 1] = '\0';
	if (len >= sizeof(d->username))
		WARN("axil_auth %d: username of %zu bytes truncated to %zu\n", fd, len,
		     sizeof(d->username) - 1);

	d->flags |= DF_AUTHENTICATED | DF_CONNECTED;
	axil_env_put(fd, "REMOTE_USER", d->username);
	struct passwd *pw = getpwnam(d->username);
	if (!pw) {
		/* Unknown name: still authenticated, but run as the server's own
		 * identity rather than the zeroed entry this used to leave behind
		 * (uid 0). The return value lets the caller reject the name. */
		axil_pw_copy(&d->pw, &axil_pw);
		return 1;
	}
	axil_pw_copy(&d->pw, pw);
	return 0;
}

#if !AXIL_IOS
static struct passwd *drop_priviledges(socket_t fd)
{
	struct descr *d = &descr_map[fd];
	int euid = geteuid();
	struct passwd *pw = (d->flags & DF_AUTHENTICATED) ? &d->pw : &axil_pw;

	/* -A publishes the server's own identity on every descriptor, so a child
	 * spawned here would run as the operator while the request proved nothing.
	 * That is exactly what DF_AUTH_AUTO exists to stop: refuse rather than run
	 * under a published identity. Genuinely unauthenticated descriptors keep
	 * the long-standing server-identity behaviour below (axil.h documents it);
	 * there is no identity to resolve for them, and the caller names an
	 * explicit program rather than a login shell. */
	if (d->flags & DF_AUTH_AUTO) {
		if (euid != 0) {
			return pw;
		}
		WARN("drop_priviledges %d: refusing child under -A-published identity\n",
		     fd);
		return NULL;
	}

	if (!axil_config.chroot) {
		WARN("NOT_CHROOTED - running with %s\n", pw->pw_name);
		return pw;
	}

	if (euid != 0) {
		WARN("NOT_ROOT - skipping privilege drop for %s\n",
		     pw->pw_name);
		return pw;
	}

	CBUG(!pw, "getpwnam\n");
	CBUG(setgroups(0, NULL), "setgroups\n");
	CBUG(initgroups(pw->pw_name, pw->pw_gid), "initgroups\n");
	CBUG(setgid(pw->pw_gid), "setgid\n");
	CBUG(setuid(pw->pw_uid), "setuid\n");

	return pw;
}
#endif

static inline int popen2(socket_t cfd, char *const args[])
{
#if AXIL_IOS
	(void)cfd;
	(void)args;
	return -1;
#else
	struct descr *d = &descr_map[cfd];
	pid_t p = -1;
	int pipe_stdin[2], pipe_stdout[2], pipe_stderr[2];

	if (pipe(pipe_stdin) || pipe(pipe_stdout) || pipe(pipe_stderr) ||
	    (p = fork()) < 0)
		return p;

	if (p == 0) { /* child */
		if (!drop_priviledges(cfd))
			_exit(1);
		do_cleanup = 0;
		close(pipe_stdin[1]);
		dup2(pipe_stdin[0], 0);
		close(pipe_stdout[0]);
		dup2(pipe_stdout[1], 1);
		close(pipe_stderr[0]);
		dup2(pipe_stderr[1], 2);
		setpgid(0, 0);

		char *const *env = axil_env_prep(cfd);
		execve(args[0], args, env);
		CBUG(1, "execve\n");
	}

	d->pipes[0] = pipe_stdin[1];
	d->pipes[1] = pipe_stdout[0];
	d->pipes[2] = pipe_stderr[0];
	close(pipe_stdin[0]);
	close(pipe_stdout[1]);
	close(pipe_stderr[1]);
	return p;
#endif
}

static inline ssize_t cb_proc(socket_t fd, int pfd, cmd_cb_t callback)
{
	char axil_execbuf[BUFSIZ * 64];

	struct descr *d = &descr_map[fd];
	memset(axil_execbuf, 0, sizeof(axil_execbuf));
	ssize_t len;
	int ofd;

	*axil_execbuf = '\0';

	ofd = pfd == d->pipes[1];
	len = read(pfd, axil_execbuf, sizeof(axil_execbuf) - 1);
	if (len > 0) {
		axil_execbuf[len] = '\0';
		callback(fd, axil_execbuf, len, ofd);
	} else if (len < 0) {
		if (errno != EAGAIN)
			ERR("read\n");
		return -1;
	}

	// stop iteration if output receives 0
	return len;
}

int axil_exec_loop(int cfd)
{
	struct descr *d = &descr_map[cfd];
	fd_set read_fds;
	int ready_fds, total_timeout = 40 /* should be a config option */,
	               ret = 0;
	ssize_t len = 0;

	d->flags &= ~DF_TO_CLOSE;

	do {
		struct timeval timeout;
		memcpy(&timeout, &exec_timeout, sizeof(timeout));
		int pfd;
		time_t dt;

		if (!d->pipes_mask)
			break;

		dt = time(NULL) - d->sor;

		if (dt >= total_timeout) {
			axil_writef(
			        cfd, "504 Gateway Timeout\r\n"
			             "Content-Type: text/plain\r\n"
			             "Content-Length: 26\r\n"
			             "\r\n"
			             "Code 504: Gateway Timeout\n");
			ERR("Timeout! %u\n", cfd);
			break;
		}

		FD_ZERO(&read_fds);
		if (d->pipes_mask & 1)
			FD_SET(d->pipes[1], &read_fds);
		if (d->pipes_mask & 2)
			FD_SET(d->pipes[2], &read_fds);

		ready_fds = select(
		        d->pipes[1] + 1, &read_fds, NULL, NULL, &timeout);

		if (!ready_fds)
			return 1;

		if (ready_fds == -1) {
			ERR("select %d\n", errno);
			break;
		}

		if (FD_ISSET(d->pipes[1], &read_fds))
			pfd = d->pipes[1];
		else if (FD_ISSET(d->pipes[2], &read_fds))
			pfd = d->pipes[2];
		else
			continue;

		errno = 0;
		len = cb_proc(cfd, pfd, d->callback);

		if (len > 0) {
			d->total += len;
			return 1;
		}

		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			FD_SET(cfd, &fds_active);
			FD_SET(cfd, &fds_read);
			return 1;
		}

		if (pfd == d->pipes[1]) {
			d->pipes_mask &= ~1;
			break;
		} else
			d->pipes_mask &= ~2;

	} while (d->pipes_mask);

	if (d->total == 0) {
		char axil_execbuf[BUFSIZ * 64];
		read(d->pipes[2], axil_execbuf, sizeof(axil_execbuf) - 1);
		ERR("%s\n", axil_execbuf);
		axil_writef(
		        cfd,
		        "500 Internal Server Error\r\n"
		        "Content-Type: text/plain\r\n"
		        "Content-Length: %ld\r\n"
		        "\r\n"
		        "Code 500: Internal Server Error:\n%s\n",
		        strlen(axil_execbuf) + 37, axil_execbuf);
		ret = -1;
	} else {
		len = cb_proc(cfd, d->pipes[2], d->callback);
	}

	close(d->pipes[1]);
	close(d->pipes[2]);
	kill(-d->epid, SIGKILL);
	waitpid(d->epid, NULL, 0);
	d->epid = 0;
	memset(d->pipes, 0, sizeof(d->pipes));
	FD_CLR(cfd, &fds_wactive);

	d->flags |= DF_TO_CLOSE;
	if (!d->remaining_len)
		axil_close(cfd);

	return ret;
}

void axil_exec(
        int cfd, char *const args[], cmd_cb_t callback, void *input,
        size_t input_len)
{
	struct descr *d = &descr_map[cfd];
	int flags;

	d->epid = popen2(cfd, args); // should assert it doesn't equal 0
	d->pipes_mask = 3;

	flags = fcntl(d->pipes[1], F_GETFL, 0);
	fcntl(d->pipes[1], F_SETFL, flags | O_NONBLOCK);
	flags = fcntl(d->pipes[2], F_GETFL, 0);
	fcntl(d->pipes[2], F_SETFL, flags | O_NONBLOCK);

	if (input)
		write(d->pipes[0], input, input_len);
	close(d->pipes[0]);

	d->sor = time(NULL);
	d->total = 0;
	d->callback = callback;
	FD_SET(cfd, &fds_wactive);
}

void axil_cert_add(char *optarg)
{
	char *domain = optarg, *crt, *ioc;
	ioc = strchr(optarg, ':');
	CBUG(!ioc, "Invalid cert info\n");
	*ioc = '\0';
	crt = ioc + 1;
	ioc = strchr(crt, ':');
	CBUG(!ioc, "Invalid cert info\n");
	*ioc = '\0';
	_axil_cert_add(domain, crt, ioc + 1);
	axil_srv_flags |= AXIL_SSL;
}

void axil_certs_add(char *certs_file)
{
	char *mapped;
	size_t file_size = axil_mmap(&mapped, certs_file);
	size_t pos = 0;

	do
		axil_cert_add(axil_mmap_iter(mapped, &pos));
	while (pos < file_size);
}

static const struct axil_platform_ops axil_posix_ops = {
	.init_pre_bind = axil_platform_init_pre_bind,
	.init_post_bind = axil_platform_init_post_bind,
	.cleanup_descr = axil_platform_cleanup_descr,
	.pty_open = NULL,
	.pty_read = NULL,
	.handle_naws = NULL,
	.pty_write_input = NULL,
	.auth_try = axil_platform_auth_try,
	.env_prep = axil_platform_env_prep,
	.static_allowed = axil_platform_static_allowed,
	.autoindex_allowed = axil_platform_autoindex_allowed,
	.cache_policy = axil_platform_cache_policy,
	.exec_loop = axil_exec_loop,
};

extern unsigned mime_hd;

void axil_sendfile(socket_t fd, const char *path)
{
	int file_fd = open(path, O_RDONLY);
	if (file_fd < 0) {
		axil_respond(fd, 404, "404 Not Found");
		return;
	}

	struct stat st;
	if (fstat(file_fd, &st) < 0) {
		close(file_fd);
		axil_respond(fd, 500, "500 Internal Server Error");
		return;
	}

	const char *ext = strrchr(path, '.');
	const char *mime =
	        ext ? (const char *)corm_get(mime_hd, ext + 1) : NULL;
	if (!mime)
		mime = "application/octet-stream";

	char *mapped =
	        mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, file_fd, 0);
	close(file_fd);

	if (mapped == MAP_FAILED) {
		axil_respond(fd, 500, "500 Internal Server Error");
		return;
	}

	char len_buf[32];
	snprintf(len_buf, sizeof(len_buf), "%ld", (long)st.st_size);
	axil_header_set(fd, "Content-Type", mime);
	axil_header_set(fd, "Content-Length", len_buf);

	void *defer = axil_respond_defer(fd, 200);
	if (!defer) {
		munmap(mapped, st.st_size);
		return;
	}
	if (!(descr_map[fd].flags & DF_HEAD) && st.st_size > 0)
		axil_write(fd, mapped, st.st_size);
	munmap(mapped, st.st_size);
	axil_respond_defer_done(defer);
}

const struct axil_platform_ops *axil_platform AXIL_HIDDEN = &axil_posix_ops;
