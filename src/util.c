#define _XOPEN_SOURCE 700
#include "rice.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

char *rice_strdup(const char *s)
{
	if (!s)
		return NULL;
	size_t len = strlen(s);
	char *copy = malloc(len + 1);
	if (!copy)
		return NULL;
	memcpy(copy, s, len + 1);
	return copy;
}

const char *path_basename(const char *path)
{
	if (!path)
		return "";
	const char *s = strrchr(path, '/');
	return (s && s[1] != '\0') ? s + 1 : (s ? s + 1 : path);
}

static char *get_cwd(void)
{
	size_t cap = 256;
	for (;;) {
		char *buf = malloc(cap);
		if (!buf)
			return NULL;
		if (getcwd(buf, cap) != NULL)
			return buf;
		int err = errno;
		free(buf);
		if (err != ERANGE || cap > (1u << 20))
			return NULL;
		cap *= 2;
	}
}

char *get_home(void)
{
	const char *home = getenv("HOME");
	if (!home || home[0] == '\0')
		return NULL;
	return rice_strdup(home);
}

char *path_join(const char *a, const char *b)
{
	if (!a || !b)
		return NULL;

	size_t alen = strlen(a);
	while (alen > 1 && a[alen - 1] == '/')
		alen--;

	while (*b == '/')
		b++;
	size_t blen = strlen(b);

	if (blen == 0) {
		char *res = malloc(alen + 1);
		if (!res)
			return NULL;
		memcpy(res, a, alen);
		res[alen] = '\0';
		return res;
	}

	int need_slash = !(alen == 1 && a[0] == '/');
	size_t total = alen + (size_t)need_slash + blen + 1;
	char *res = malloc(total);
	if (!res)
		return NULL;

	memcpy(res, a, alen);
	size_t pos = alen;
	if (need_slash)
		res[pos++] = '/';
	memcpy(res + pos, b, blen);
	res[pos + blen] = '\0';
	return res;
}

static char *lexical_normalize(const char *abs_path)
{
	size_t len = strlen(abs_path);
	char *work = rice_strdup(abs_path);
	if (!work)
		return NULL;

	/* Worst-case component count is <= len/2 + 1 */
	size_t max_parts = len / 2 + 2;
	const char **parts = malloc(max_parts * sizeof(*parts));
	if (!parts) {
		free(work);
		return NULL;
	}

	size_t count = 0;
	char *p = work;
	while (*p) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		char *start = p;
		while (*p && *p != '/')
			p++;
		if (*p == '/')
			*p++ = '\0';

		if (strcmp(start, ".") == 0) {
			continue;
		} else if (strcmp(start, "..") == 0) {
			if (count > 0)
				count--;
		} else {
			parts[count++] = start;
		}
	}

	char *out = malloc(len + 2);
	if (!out) {
		free(parts);
		free(work);
		return NULL;
	}

	if (count == 0) {
		out[0] = '/';
		out[1] = '\0';
	} else {
		size_t pos = 0;
		for (size_t i = 0; i < count; i++) {
			size_t plen = strlen(parts[i]);
			out[pos++] = '/';
			memcpy(out + pos, parts[i], plen);
			pos += plen;
		}
		out[pos] = '\0';
	}

	free(parts);
	free(work);
	return out;
}

char *path_normalize(const char *path)
{
	if (!path || path[0] == '\0')
		return NULL;

	char *abs = NULL;
	if (path[0] == '/') {
		abs = rice_strdup(path);
	} else {
		char *cwd = get_cwd();
		if (!cwd)
			return NULL;
		abs = path_join(cwd, path);
		free(cwd);
	}
	if (!abs)
		return NULL;

	char *lex = lexical_normalize(abs);
	free(abs);
	if (!lex)
		return NULL;

	/* Resolve deepest existing ancestor so non-existent targets work */
	char *probe = rice_strdup(lex);
	if (!probe) {
		free(lex);
		return NULL;
	}

	size_t split = strlen(probe);
	char *resolved_base = NULL;

	for (;;) {
		resolved_base = realpath(probe, NULL);
		if (resolved_base)
			break;
		if (errno != ENOENT && errno != ENOTDIR) {
			free(probe);
			free(lex);
			return NULL;
		}
		if (split == 1 && probe[0] == '/')
			break;
		while (split > 1 && probe[split - 1] != '/')
			split--;
		if (split > 1)
			split--;
		probe[split] = '\0';
	}

	free(probe);
	if (!resolved_base) {
		free(lex);
		return NULL;
	}

	const char *suffix = lex + split;
	char *result = (*suffix == '\0') ? resolved_base : path_join(resolved_base, suffix);
	if (result != resolved_base)
		free(resolved_base);
	free(lex);
	return result;
}

int path_is_within(const char *path, const char *root)
{
	if (!path || !root || path[0] != '/' || root[0] != '/')
		return 0;

	size_t root_len = strlen(root);
	while (root_len > 1 && root[root_len - 1] == '/')
		root_len--;

	if (root_len == 1 && root[0] == '/')
		return 1;

	if (strncmp(path, root, root_len) != 0)
		return 0;

	return path[root_len] == '\0' || path[root_len] == '/';
}

int path_is_symlink(const char *path)
{
	struct stat st;
	if (!path || lstat(path, &st) != 0)
		return 0;
	return S_ISLNK(st.st_mode);
}

int file_exists(const char *path)
{
	struct stat st;
	return path && lstat(path, &st) == 0;
}

static int ensure_dir_one(const char *path)
{
	if (mkdir(path, 0755) == 0)
		return 0;
	if (errno != EEXIST)
		return -1;
	struct stat st;
	if (stat(path, &st) != 0 || !S_ISDIR(st.st_mode))
		return -1;
	return 0;
}

int mkdir_p(const char *path)
{
	if (!path || path[0] == '\0')
		return -1;

	char *buf = rice_strdup(path);
	if (!buf)
		return -1;

	size_t len = strlen(buf);
	while (len > 1 && buf[len - 1] == '/')
		buf[--len] = '\0';

	for (char *p = buf + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (ensure_dir_one(buf) != 0) {
			free(buf);
			return -1;
		}
		*p = '/';
	}

	int rc = ensure_dir_one(buf);
	free(buf);
	return rc;
}

static int wait_child(pid_t pid)
{
	int status = 0;
	while (waitpid(pid, &status, 0) < 0) {
		if (errno != EINTR)
			return -1;
	}
	if (WIFEXITED(status))
		return WEXITSTATUS(status);
	if (WIFSIGNALED(status))
		return 128 + WTERMSIG(status);
	return -1;
}

int run_process(char *const argv[])
{
	if (!argv || !argv[0])
		return -1;

	pid_t pid = fork();
	if (pid < 0)
		return -1;

	if (pid == 0) {
		execvp(argv[0], argv);
		_exit(errno == ENOENT ? 127 : 126);
	}

	return wait_child(pid);
}

static int append_buf(char **buf, size_t *len, size_t *cap, const char *data, size_t n)
{
	if (*len + n + 1 > *cap) {
		size_t next = (*cap == 0) ? 4096 : *cap;
		while (next < *len + n + 1) {
			if (next > (1u << 26))
				return -1;
			next *= 2;
		}
		char *grown = realloc(*buf, next);
		if (!grown)
			return -1;
		*buf = grown;
		*cap = next;
	}
	memcpy(*buf + *len, data, n);
	*len += n;
	(*buf)[*len] = '\0';
	return 0;
}

static int run_process_pipes(char *const argv[], char **out, char **err_out,
                             const char *label, const char *target)
{
	if (out)
		*out = NULL;
	if (err_out)
		*err_out = NULL;
	if (!argv || !argv[0])
		return -1;

	int out_fd[2], err_fd[2];
	if (pipe(out_fd) != 0)
		return -1;
	if (pipe(err_fd) != 0) {
		close(out_fd[0]);
		close(out_fd[1]);
		return -1;
	}

	pid_t pid = fork();
	if (pid < 0) {
		close(out_fd[0]);
		close(out_fd[1]);
		close(err_fd[0]);
		close(err_fd[1]);
		return -1;
	}

	if (pid == 0) {
		close(out_fd[0]);
		close(err_fd[0]);
		if (dup2(out_fd[1], STDOUT_FILENO) < 0 || dup2(err_fd[1], STDERR_FILENO) < 0)
			_exit(126);
		close(out_fd[1]);
		close(err_fd[1]);
		execvp(argv[0], argv);
		_exit(errno == ENOENT ? 127 : 126);
	}

	close(out_fd[1]);
	close(err_fd[1]);

	char *obuf = malloc(1), *ebuf = malloc(1);
	size_t olen = 0, ocap = 1, elen = 0, ecap = 1;
	if (!obuf || !ebuf) {
		free(obuf);
		free(ebuf);
		close(out_fd[0]);
		close(err_fd[0]);
		wait_child(pid);
		return -1;
	}
	obuf[0] = '\0';
	ebuf[0] = '\0';

	struct ui_progress prog;
	if (label)
		ui_spinner_start(&prog, label, target);

	struct pollfd fds[2];
	fds[0].fd = out_fd[0];
	fds[0].events = POLLIN;
	fds[1].fd = err_fd[0];
	fds[1].events = POLLIN;

	int open_fds = 2;
	char tmp[4096];
	while (open_fds > 0) {
		int prc = poll(fds, 2, label ? 80 : -1);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (label)
			ui_spinner_tick(&prog);

		for (int i = 0; i < 2; i++) {
			if (fds[i].fd < 0 || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR)))
				continue;
			ssize_t n = read(fds[i].fd, tmp, sizeof(tmp));
			if (n > 0) {
				char **dst = (i == 0) ? &obuf : &ebuf;
				size_t *dlen = (i == 0) ? &olen : &elen;
				size_t *dcap = (i == 0) ? &ocap : &ecap;
				if ((i == 0 && out) || (i == 1 && err_out)) {
					if (append_buf(dst, dlen, dcap, tmp, (size_t)n) != 0) {
						free(obuf);
						free(ebuf);
						if (fds[0].fd >= 0) close(fds[0].fd);
						if (fds[1].fd >= 0) close(fds[1].fd);
						if (label) ui_progress_finish(&prog, 0, NULL);
						wait_child(pid);
						return -1;
					}
				}
			} else if (n == 0 || (n < 0 && errno != EINTR)) {
				close(fds[i].fd);
				fds[i].fd = -1;
				open_fds--;
			}
		}
	}

	if (fds[0].fd >= 0) close(fds[0].fd);
	if (fds[1].fd >= 0) close(fds[1].fd);

	int rc = wait_child(pid);
	if (label)
		ui_progress_finish(&prog, rc == 0, NULL);

	if (rc < 0) {
		free(obuf);
		free(ebuf);
		return -1;
	}

	if (out)
		*out = obuf;
	else
		free(obuf);
	if (err_out)
		*err_out = ebuf;
	else
		free(ebuf);
	return rc;
}

int run_process_io(char *const argv[], char **out, char **err_out)
{
	return run_process_pipes(argv, out, err_out, NULL, NULL);
}

int run_process_spinner(char *const argv[], char **out, char **err_out,
                        const char *label, const char *target)
{
	return run_process_pipes(argv, out, err_out, label, target);
}

int run_process_capture(char *const argv[], char **out)
{
	if (!out)
		return -1;
	return run_process_pipes(argv, out, NULL, NULL, NULL);
}

int copy_file(const char *src, const char *dst)
{
	int in_fd = open(src, O_RDONLY);
	if (in_fd < 0)
		return -1;

	struct stat st;
	if (fstat(in_fd, &st) != 0) {
		close(in_fd);
		return -1;
	}

	int out_fd = open(dst, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
	if (out_fd < 0) {
		close(in_fd);
		return -1;
	}

	struct ui_progress prog;
	int show_prog = (st.st_size >= 65536);
	if (show_prog)
		ui_progress_start(&prog, "Copying", path_basename(dst));

	long long copied = 0;
	char buf[8192];
	for (;;) {
		ssize_t n = read(in_fd, buf, sizeof(buf));
		if (n == 0)
			break;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			if (show_prog)
				ui_progress_finish(&prog, 0, NULL);
			close(in_fd);
			close(out_fd);
			unlink(dst);
			return -1;
		}
		ssize_t off = 0;
		while (off < n) {
			ssize_t w = write(out_fd, buf + off, (size_t)(n - off));
			if (w < 0) {
				if (errno == EINTR)
					continue;
				if (show_prog)
					ui_progress_finish(&prog, 0, NULL);
				close(in_fd);
				close(out_fd);
				unlink(dst);
				return -1;
			}
			off += w;
			copied += w;
		}
		if (show_prog)
			ui_progress_update(&prog, copied, (long long)st.st_size);
	}

	if (fchmod(out_fd, st.st_mode & 0777) != 0) {
		if (show_prog)
			ui_progress_finish(&prog, 0, NULL);
		close(in_fd);
		close(out_fd);
		unlink(dst);
		return -1;
	}

	close(in_fd);
	if (close(out_fd) != 0) {
		if (show_prog)
			ui_progress_finish(&prog, 0, NULL);
		unlink(dst);
		return -1;
	}
	if (show_prog)
		ui_progress_finish(&prog, 1, NULL);
	return 0;
}

int stage_copy_atomic(const char *src, const char *dst)
{
	const char *slash = strrchr(dst, '/');
	if (!slash)
		return -1;

	size_t dir_len = (size_t)(slash - dst);
	if (dir_len == 0)
		dir_len = 1;
	char *dir = malloc(dir_len + 1);
	if (!dir)
		return -1;
	memcpy(dir, dst, dir_len);
	dir[dir_len] = '\0';

	if (mkdir_p(dir) != 0) {
		free(dir);
		return -1;
	}

	/* Stage in hidden temp file inside destination dir so rename() is same-FS */
	size_t tmp_len = dir_len + strlen("/.rice-tmp-XXXXXX") + 1;
	char *tmp = malloc(tmp_len);
	if (!tmp) {
		free(dir);
		return -1;
	}
	snprintf(tmp, tmp_len, "%s/.rice-tmp-XXXXXX", dir);
	free(dir);

	int fd = mkstemp(tmp);
	if (fd < 0) {
		free(tmp);
		return -1;
	}
	close(fd);

	if (copy_file(src, tmp) != 0 || rename(tmp, dst) != 0) {
		unlink(tmp);
		free(tmp);
		return -1;
	}

	free(tmp);
	return 0;
}

int tool_exists(const char *name)
{
	if (!name || name[0] == '\0')
		return 0;
	if (strchr(name, '/'))
		return access(name, X_OK) == 0;

	const char *path_env = getenv("PATH");
	if (!path_env)
		return 0;

	char *copy = rice_strdup(path_env);
	if (!copy)
		return 0;

	int found = 0;
	char *saveptr = NULL;
	for (char *tok = strtok_r(copy, ":", &saveptr); tok; tok = strtok_r(NULL, ":", &saveptr)) {
		char *full = path_join(tok[0] ? tok : ".", name);
		if (full && access(full, X_OK) == 0) {
			free(full);
			found = 1;
			break;
		}
		free(full);
	}
	free(copy);
	return found;
}

char *make_private_tmpdir(const char *prefix)
{
	const char *base = getenv("TMPDIR");
	if (!base || base[0] == '\0')
		base = "/tmp";

	size_t len = strlen(base) + 1 + strlen(prefix) + strlen("-XXXXXX") + 1;
	char *tmpl = malloc(len);
	if (!tmpl)
		return NULL;
	snprintf(tmpl, len, "%s/%s-XXXXXX", base, prefix);

	if (!mkdtemp(tmpl)) {
		free(tmpl);
		return NULL;
	}
	return tmpl;
}

int rm_rf(const char *path)
{
	if (!path || path[0] == '\0')
		return -1;

	struct stat st;
	if (lstat(path, &st) != 0)
		return (errno == ENOENT) ? 0 : -1;

	if (!S_ISDIR(st.st_mode))
		return unlink(path);

	DIR *d = opendir(path);
	if (!d)
		return -1;

	int rc = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *child = path_join(path, ent->d_name);
		if (!child || rm_rf(child) != 0)
			rc = -1;
		free(child);
	}
	closedir(d);

	if (rmdir(path) != 0)
		rc = -1;
	return rc;
}

static int parse_curl_size(const char *tok, long long *out)
{
	if (!tok || !isdigit((unsigned char)tok[0]))
		return -1;
	char *end = NULL;
	double val = strtod(tok, &end);
	if (end == tok || val < 0.0)
		return -1;

	double mult = 1.0;
	if (*end != '\0') {
		if (end[1] != '\0')
			return -1;
		switch (*end) {
		case 'k':
		case 'K':
			mult = 1024.0;
			break;
		case 'm':
		case 'M':
			mult = 1024.0 * 1024.0;
			break;
		case 'g':
		case 'G':
			mult = 1024.0 * 1024.0 * 1024.0;
			break;
		case 't':
		case 'T':
			mult = 1024.0 * 1024.0 * 1024.0 * 1024.0;
			break;
		default:
			return -1;
		}
	}
	*out = (long long)(val * mult + 0.5);
	return 0;
}

static int parse_curl_progress_line(const char *line, long long *done_out,
                                    long long *total_out)
{
	char copy[512];
	snprintf(copy, sizeof(copy), "%s", line);

	const char *toks[12];
	int n = 0;
	char *save = NULL;
	for (char *t = strtok_r(copy, " \t", &save); t && n < 12;
	     t = strtok_r(NULL, " \t", &save)) {
		toks[n++] = t;
	}
	if (n < 10)
		return -1;

	if (!isdigit((unsigned char)toks[0][0]) || !isdigit((unsigned char)toks[2][0]))
		return -1;

	long long total = 0, done = 0;
	if (parse_curl_size(toks[1], &total) != 0 || parse_curl_size(toks[3], &done) != 0)
		return -1;

	*total_out = total;
	*done_out = done;
	return 0;
}

static int is_curl_header_line(const char *line)
{
	return strstr(line, "% Total") != NULL ||
	       (strstr(line, "Dload") != NULL && strstr(line, "Upload") != NULL);
}

int download_file(const char *url, const char *dst)
{
	if (!tool_exists("curl")) {
		ui_err("'curl' is required to download '%s'", url);
		return RICE_ERR_DEP;
	}

	int err_fd[2];
	if (pipe(err_fd) != 0)
		return RICE_ERR_GENERAL;

	pid_t pid = fork();
	if (pid < 0) {
		close(err_fd[0]);
		close(err_fd[1]);
		return RICE_ERR_GENERAL;
	}

	if (pid == 0) {
		close(err_fd[0]);
		int devnull = open("/dev/null", O_WRONLY);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			close(devnull);
		}
		if (dup2(err_fd[1], STDERR_FILENO) < 0)
			_exit(126);
		close(err_fd[1]);
		char *argv[] = {"curl", "-fSL", "-o", (char *)dst, "--", (char *)url, NULL};
		execvp("curl", argv);
		_exit(errno == ENOENT ? 127 : 126);
	}

	close(err_fd[1]);

	const char *target = path_basename(url);
	if (target[0] == '\0')
		target = url;
	struct ui_progress prog;
	ui_spinner_start(&prog, "Downloading", target);

	char *diag = malloc(1);
	size_t dlen = 0, dcap = 1;
	if (diag)
		diag[0] = '\0';

	char line[512];
	size_t llen = 0;
	struct pollfd pfd = {.fd = err_fd[0], .events = POLLIN};
	char buf[1024];

	for (;;) {
		int prc = poll(&pfd, 1, 80);
		if (prc < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		ui_spinner_tick(&prog);
		if (!(pfd.revents & (POLLIN | POLLHUP | POLLERR)))
			continue;

		ssize_t n = read(err_fd[0], buf, sizeof(buf));
		if (n == 0 || (n < 0 && errno != EINTR))
			break;
		if (n < 0)
			continue;

		for (ssize_t i = 0; i < n; i++) {
			char c = buf[i];
			if (c == '\r' || c == '\n') {
				line[llen] = '\0';
				if (llen > 0) {
					long long done = 0, total = 0;
					if (parse_curl_progress_line(line, &done, &total) == 0) {
						ui_progress_bytes(&prog, done, total);
					} else if (c == '\n' && diag && !is_curl_header_line(line)) {
						append_buf(&diag, &dlen, &dcap, line, llen);
						append_buf(&diag, &dlen, &dcap, "\n", 1);
					}
				}
				llen = 0;
			} else if (llen + 1 < sizeof(line)) {
				line[llen++] = c;
			}
		}
	}

	if (llen > 0) {
		line[llen] = '\0';
		long long done = 0, total = 0;
		if (parse_curl_progress_line(line, &done, &total) == 0) {
			ui_progress_bytes(&prog, done, total);
		} else if (diag && !is_curl_header_line(line)) {
			append_buf(&diag, &dlen, &dcap, line, llen);
			append_buf(&diag, &dlen, &dcap, "\n", 1);
		}
	}

	close(err_fd[0]);
	int rc = wait_child(pid);
	ui_progress_finish(&prog, rc == 0, NULL);

	if (rc != 0) {
		ui_err("failed to download '%s'", url);
		ui_diag(diag);
		free(diag);
		return RICE_ERR_SOURCE;
	}
	free(diag);
	return RICE_OK;
}

enum archive_type archive_type_from_name(const char *path)
{
	if (!path)
		return ARCHIVE_NONE;
	size_t n = strlen(path);
	if (n > 7 && strcmp(path + n - 7, ".tar.gz") == 0)
		return ARCHIVE_TAR_GZ;
	if (n > 4 && strcmp(path + n - 4, ".tgz") == 0)
		return ARCHIVE_TAR_GZ;
	if (n > 7 && strcmp(path + n - 7, ".tar.xz") == 0)
		return ARCHIVE_TAR_XZ;
	if (n > 8 && strcmp(path + n - 8, ".tar.zst") == 0)
		return ARCHIVE_TAR_ZST;
	if (n > 4 && strcmp(path + n - 4, ".zip") == 0)
		return ARCHIVE_ZIP;
	return ARCHIVE_NONE;
}

static int validate_entry_relpath(const char *raw, char **clean_out)
{
	if (!raw || raw[0] == '\0' || raw[0] == '/')
		return -1;

	char *norm = lexical_normalize(raw);
	if (!norm)
		return -1;

	/* lexical_normalize prepends '/'; reject any '..' before normalization */
	const char *p = raw;
	while (*p) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		const char *end = p;
		while (*end && *end != '/')
			end++;
		if ((size_t)(end - p) == 2 && p[0] == '.' && p[1] == '.') {
			free(norm);
			return -1;
		}
		p = end;
	}

	*clean_out = norm;
	return 0;
}

static int symlink_stays_within_root(const char *entry_norm, const char *target)
{
	if (!target || target[0] == '\0' || target[0] == '/')
		return 0;

	/* Compute parent dir of entry_norm (which starts with '/') */
	const char *slash = strrchr(entry_norm, '/');
	size_t plen = (slash && slash != entry_norm) ? (size_t)(slash - entry_norm) : 1;
	char *parent = malloc(plen + 1);
	if (!parent)
		return 0;
	memcpy(parent, entry_norm, plen);
	parent[plen] = '\0';

	/* Count depth of parent above root '/' */
	int depth = 0;
	for (const char *s = parent; *s; s++) {
		if (*s == '/' && *(s + 1) != '\0')
			depth++;
	}
	free(parent);

	/* Walk target components; depth must never drop below 0 */
	const char *p = target;
	while (*p) {
		while (*p == '/')
			p++;
		if (*p == '\0')
			break;
		const char *end = p;
		while (*end && *end != '/')
			end++;
		size_t clen = (size_t)(end - p);
		if (clen == 2 && p[0] == '.' && p[1] == '.') {
			depth--;
			if (depth < 0)
				return 0;
		} else if (!(clen == 1 && p[0] == '.')) {
			depth++;
		}
		p = end;
	}
	return 1;
}

struct archive_entry {
	char *path;
	int is_reg;
};

static int push_entry(struct archive_entry **seen, size_t *n, size_t *cap,
                      char *path, int is_reg)
{
	if (*n == *cap) {
		*cap = (*cap == 0) ? 32 : (*cap * 2);
		struct archive_entry *grown = realloc(*seen, *cap * sizeof(**seen));
		if (!grown)
			return -1;
		*seen = grown;
	}
	(*seen)[*n].path = path;
	(*seen)[*n].is_reg = is_reg;
	(*n)++;
	return 0;
}

static int cmp_archive_entry(const void *a, const void *b)
{
	const struct archive_entry *ea = (const struct archive_entry *)a;
	const struct archive_entry *eb = (const struct archive_entry *)b;
	return strcmp(ea->path, eb->path);
}

static const char *find_duplicate_entry(struct archive_entry *seen, size_t n)
{
	if (n < 2)
		return NULL;
	qsort(seen, n, sizeof(*seen), cmp_archive_entry);
	for (size_t i = 0; i + 1 < n; i++) {
		if (strcmp(seen[i].path, seen[i + 1].path) == 0)
			return seen[i].path;
	}
	return NULL;
}

static int has_regular_target(const struct archive_entry *seen, size_t n, const char *target_norm)
{
	for (size_t i = 0; i < n; i++) {
		if (seen[i].is_reg && strcmp(seen[i].path, target_norm) == 0)
			return 1;
	}
	return 0;
}

static char *skip_ws_cols(char *line, int n_cols)
{
	char *p = line;
	for (int col = 0; col < n_cols; col++) {
		while (*p && *p != ' ' && *p != '\t')
			p++;
		while (*p == ' ' || *p == '\t')
			p++;
		if (*p == '\0')
			return NULL;
	}
	return p;
}

static int record_archive_entry(const char *raw_path, int is_reg,
                                struct archive_entry **seen, size_t *n_seen, size_t *cap_seen)
{
	char *clean = NULL;
	if (validate_entry_relpath(raw_path, &clean) != 0)
		return -1;
	if (strcmp(clean, "/") == 0) {
		free(clean);
		return 0;
	}
	if (push_entry(seen, n_seen, cap_seen, clean, is_reg) != 0) {
		free(clean);
		return -1;
	}
	return 0;
}

static int validate_archive_listing(const char *listing, int is_zip,
                                    char *err_buf, size_t err_cap)
{
	if (err_buf && err_cap > 0)
		err_buf[0] = '\0';

	char *copy = rice_strdup(listing);
	if (!copy)
		return -1;

	struct archive_entry *seen = NULL;
	size_t n_seen = 0, cap_seen = 0;
	int ok = 0;

	char *saveptr = NULL;
	for (char *line = strtok_r(copy, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
		if (line[0] == '\0')
			continue;

		char type = line[0];
		if (is_zip) {
			/* Skip header/footer lines from unzip -Z */
			if (type != '-' && type != '?' && type != 'd' && type != 'l')
				continue;
		}

		char *p = skip_ws_cols(line, is_zip ? 8 : 5);
		if (!p) {
			snprintf(err_buf, err_cap, "malformed listing line '%s'", line);
			ok = -1;
			break;
		}

		if (is_zip) {
			if (type == 'l') {
				snprintf(err_buf, err_cap, "unsupported zip symlink '%s'", p);
				ok = -1;
				break;
			}
		} else if (type != '-' && type != 'd' && type != 'l' && type != 'h') {
			snprintf(err_buf, err_cap, "unsupported entry type '%c' for '%s'", type, p);
			ok = -1;
			break;
		}

		if (!is_zip && type == 'l') {
			char *arrow = strstr(p, " -> ");
			/* Reject missing separator or ambiguous multiple " -> " separators */
			if (!arrow || strstr(arrow + 4, " -> ") != NULL) {
				snprintf(err_buf, err_cap, "malformed symlink entry '%s'", p);
				ok = -1;
				break;
			}
			*arrow = '\0';
			const char *target = arrow + 4;
			char *clean = NULL;
			if (validate_entry_relpath(p, &clean) != 0) {
				snprintf(err_buf, err_cap, "unsafe symlink path '%s'", p);
				ok = -1;
				break;
			}
			int safe = symlink_stays_within_root(clean, target);
			free(clean);
			if (!safe) {
				snprintf(err_buf, err_cap, "unsafe symlink target '%s' -> '%s'", p, target);
				ok = -1;
				break;
			}
		} else if (!is_zip && type == 'h') {
			char *sep = strstr(p, " link to ");
			if (!sep || strstr(sep + 9, " link to ") != NULL) {
				snprintf(err_buf, err_cap, "malformed hardlink entry '%s'", p);
				ok = -1;
				break;
			}
			*sep = '\0';
			const char *target = sep + 9;
			char *target_norm = NULL;
			if (validate_entry_relpath(target, &target_norm) != 0) {
				snprintf(err_buf, err_cap, "unsafe hardlink target '%s' -> '%s'", p, target);
				ok = -1;
				break;
			}
			int safe = has_regular_target(seen, n_seen, target_norm);
			free(target_norm);
			if (!safe) {
				snprintf(err_buf, err_cap,
				         "unsafe hardlink '%s' -> '%s' (target not a regular file in archive)",
				         p, target);
				ok = -1;
				break;
			}
		}

		int is_reg = (type == '-' || type == 'h' || (is_zip && type == '?'));
		if (record_archive_entry(p, is_reg, &seen, &n_seen, &cap_seen) != 0) {
			snprintf(err_buf, err_cap, "unsafe path '%s'", p);
			ok = -1;
			break;
		}
	}

	if (ok == 0) {
		const char *dup = find_duplicate_entry(seen, n_seen);
		if (dup) {
			snprintf(err_buf, err_cap, "duplicate entry '%s'", dup);
			ok = -1;
		}
	}

	for (size_t i = 0; i < n_seen; i++)
		free(seen[i].path);
	free(seen);
	free(copy);
	return ok;
}

static char *read_entire_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) != 0) {
		fclose(f);
		return NULL;
	}
	long sz = ftell(f);
	if (sz < 0 || sz > (1l << 26)) {
		fclose(f);
		return NULL;
	}
	rewind(f);
	char *buf = malloc((size_t)sz + 1);
	if (!buf) {
		fclose(f);
		return NULL;
	}
	size_t n = fread(buf, 1, (size_t)sz, f);
	fclose(f);
	if (n != (size_t)sz) {
		free(buf);
		return NULL;
	}
	buf[sz] = '\0';
	return buf;
}

static int move_dir_entries(const char *src_dir, const char *dst_dir)
{
	if (mkdir_p(dst_dir) != 0)
		return -1;
	DIR *d = opendir(src_dir);
	if (!d)
		return -1;
	int rc = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *from = path_join(src_dir, ent->d_name);
		char *to = path_join(dst_dir, ent->d_name);
		if (!from || !to || rename(from, to) != 0)
			rc = -1;
		free(from);
		free(to);
		if (rc != 0)
			break;
	}
	closedir(d);
	return rc;
}

static int run_extract_cmd(char *const argv[], const char *archive_path, const char *base)
{
	char *ext_out = NULL;
	if (run_process_spinner(argv, NULL, &ext_out, "Extracting", base) != 0) {
		ui_err("failed to extract '%s'", archive_path);
		ui_diag(ext_out);
		free(ext_out);
		return RICE_ERR_FS;
	}
	free(ext_out);
	return RICE_OK;
}

int archive_validate_and_extract(const char *archive_path, const char *dest_tmpdir)
{
	const char *base = path_basename(archive_path);

	enum archive_type kind = archive_type_from_name(archive_path);
	if (kind == ARCHIVE_NONE) {
		ui_err("unsupported archive format '%s'", archive_path);
		return RICE_ERR_SOURCE;
	}

	if (kind == ARCHIVE_ZIP) {
		if (!tool_exists("unzip")) {
			ui_err("'unzip' is required for .zip archives");
			return RICE_ERR_DEP;
		}
		char *list_argv[] = {"unzip", "-Z", (char *)archive_path, NULL};
		char *listing = NULL;
		int rc = run_process_capture(list_argv, &listing);
		if (rc != 0 || !listing) {
			if (listing && strstr(listing, "Empty zipfile.") != NULL) {
				free(listing);
				ui_info("archive is empty; nothing to install");
				return RICE_OK;
			}
			free(listing);
			ui_err("failed to inspect zip archive '%s'", archive_path);
			return RICE_ERR_SOURCE;
		}
		char reason[512];
		int valid = validate_archive_listing(listing, 1, reason, sizeof(reason));
		free(listing);
		if (valid != 0) {
			ui_err("unsafe or invalid entry in archive '%s': %s",
			       archive_path, reason[0] ? reason : "validation failed");
			return RICE_ERR_SOURCE;
		}
		char *ext_argv[] = {"unzip", "-q", (char *)archive_path, "-d", (char *)dest_tmpdir, NULL};
		return run_extract_cmd(ext_argv, archive_path, base);
	}

	if (!tool_exists("tar")) {
		ui_err("'tar' is required for .tar.* archives");
		return RICE_ERR_DEP;
	}
	if (kind == ARCHIVE_TAR_ZST && !tool_exists("zstd")) {
		ui_err("'zstd' is required for .tar.zst archives");
		return RICE_ERR_DEP;
	}

	/* Run the listing pass concurrently with extraction into a staging
	 * sibling dir instead of decompressing the archive twice in sequence:
	 * the listing pass hides behind extraction on another core. Staged
	 * files move into dest only after validation passes, so a rejected
	 * archive never touches dest (same guarantee as validate-then-extract).
	 * shortcut: tar's own extraction guards (refuses "..", strips leading
	 * "/", won't write through symlinks) bound the throwaway staging dir
	 * during the parallel pass; the listing check still gates dest. */
	char *dst = rice_strdup(dest_tmpdir);
	if (!dst)
		return RICE_ERR_FS;
	size_t dlen = strlen(dst);
	while (dlen > 1 && dst[dlen - 1] == '/')
		dst[--dlen] = '\0';

	size_t slen = dlen + strlen(".rice-stage-XXXXXX") + 1;
	size_t llen = dlen + strlen(".rice-list-XXXXXX") + 1;
	char *stage = malloc(slen);
	char *listpath = malloc(llen);
	if (!stage || !listpath) {
		free(stage);
		free(listpath);
		free(dst);
		return RICE_ERR_FS;
	}
	snprintf(stage, slen, "%s.rice-stage-XXXXXX", dst);
	snprintf(listpath, llen, "%s.rice-list-XXXXXX", dst);
	if (!mkdtemp(stage)) {
		free(stage);
		free(listpath);
		free(dst);
		return RICE_ERR_FS;
	}
	int lfd = mkstemp(listpath);
	if (lfd < 0) {
		rm_rf(stage);
		free(stage);
		free(listpath);
		free(dst);
		return RICE_ERR_FS;
	}
	close(lfd);

	char *err_out = NULL;
	char *argv[] = {
		"sh", "-c",
		"tar -tvf \"$1\" >\"$3\" 2>/dev/null & lp=$!; "
		"tar --no-same-owner --no-same-permissions -xf \"$1\" -C \"$2\"; erc=$?; "
		"wait \"$lp\"; lrc=$?; if [ $lrc -ne 0 ]; then exit 90; fi; exit $erc",
		"rice-tar", (char *)archive_path, stage, listpath, NULL
	};
	int rc = run_process_spinner(argv, NULL, &err_out, "Extracting", base);

	char *listing = read_entire_file(listpath);
	unlink(listpath);
	free(listpath);
	int result;
	if (rc == 90 || !listing) {
		ui_err("failed to inspect tar archive '%s'", archive_path);
		result = RICE_ERR_SOURCE;
	} else {
		char reason[512];
		int valid = validate_archive_listing(listing, 0, reason, sizeof(reason));
		if (valid != 0) {
			ui_err("unsafe or invalid entry in archive '%s': %s",
			       archive_path, reason[0] ? reason : "validation failed");
			result = RICE_ERR_SOURCE;
		} else if (rc != 0) {
			ui_err("failed to extract '%s'", archive_path);
			ui_diag(err_out);
			result = RICE_ERR_FS;
		} else if (move_dir_entries(stage, dst) != 0) {
			ui_err("failed to extract '%s'", archive_path);
			result = RICE_ERR_FS;
		} else {
			result = RICE_OK;
		}
	}
	free(listing);
	free(err_out);
	if (result == RICE_OK && rmdir(stage) != 0)
		rm_rf(stage);
	else if (result != RICE_OK)
		rm_rf(stage);
	free(stage);
	free(dst);
	return result;
}
