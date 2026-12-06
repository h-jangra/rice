#define _POSIX_C_SOURCE 200809L
#include "ui.h"
#include "rice.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

int ui_is_tty(FILE *stream)
{
	if (!stream)
		return 0;
	const char *term = getenv("TERM");
	if (term && strcmp(term, "dumb") == 0)
		return 0;
	return isatty(fileno(stream)) == 1;
}

int ui_use_color(FILE *stream)
{
	if (!ui_is_tty(stream))
		return 0;
	const char *no_color = getenv("NO_COLOR");
	if (no_color && no_color[0] != '\0')
		return 0;
	return 1;
}

const char *ui_color(FILE *stream, const char *ansi_code)
{
	return ui_use_color(stream) ? ansi_code : "";
}

int ui_term_width(FILE *stream)
{
	if (!stream || !isatty(fileno(stream)))
		return 80;
	struct winsize ws;
	if (ioctl(fileno(stream), TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20)
		return (int)ws.ws_col;
	return 80;
}

int ui_term_height(FILE *stream)
{
	if (!stream || !isatty(fileno(stream)))
		return 24;
	struct winsize ws;
	if (ioctl(fileno(stream), TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 1)
		return (int)ws.ws_row;
	const char *lines = getenv("LINES");
	if (lines && lines[0] != '\0') {
		char *end = NULL;
		long v = strtol(lines, &end, 10);
		if (end != lines && v > 0 && v < 100000)
			return (int)v;
	}
	return 24;
}

/* Run shell command `cmd` with `text` on stdin, inheriting our terminal. */
static int run_pager(const char *cmd, const char *text, size_t len)
{
	int fds[2];
	if (pipe(fds) != 0)
		return -1;

	pid_t pid = fork();
	if (pid < 0) {
		close(fds[0]);
		close(fds[1]);
		return -1;
	}
	if (pid == 0) {
		if (dup2(fds[0], STDIN_FILENO) < 0)
			_exit(126);
		close(fds[0]);
		close(fds[1]);
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(127); /* pager command not found */
	}
	close(fds[0]);

	struct sigaction ignore, saved;
	memset(&ignore, 0, sizeof(ignore));
	ignore.sa_handler = SIG_IGN;
	sigemptyset(&ignore.sa_mask);
	sigaction(SIGPIPE, &ignore, &saved); /* pager may exit early; don't die */

	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fds[1], text + off, len - off);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			break; /* EPIPE: pager closed its input */
		}
		off += (size_t)w;
	}
	close(fds[1]);
	sigaction(SIGPIPE, &saved, NULL);

	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;

	/* 127 = pager could not be executed; let caller fall back to raw output */
	if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
		return -1;
	return 0;
}

void ui_print_paged(FILE *out, const char *text)
{
	if (!text)
		return;
	if (!out)
		out = stdout;

	size_t len = strlen(text);
	if (ui_is_tty(out)) {
		/* count lines; trailing partial line counts */
		size_t lines = 0;
		for (size_t i = 0; i < len; i++)
			if (text[i] == '\n')
				lines++;
		if (len > 0 && text[len - 1] != '\n')
			lines++;

		if (lines > (size_t)ui_term_height(out)) {
			const char *pager = getenv("PAGER");
			if (!pager || pager[0] == '\0')
				pager = "less -FRX";
			fflush(out);
			if (run_pager(pager, text, len) == 0)
				return;
			/* fall through: pager unavailable, print raw */
		}
	}

	fwrite(text, 1, len, out);
	fflush(out);
}

static void vprint_status(FILE *stream, const char *clr, const char *sym,
                          const char *prefix, const char *fmt, va_list ap)
{
	const char *c = ui_color(stream, clr);
	const char *r = ui_color(stream, UI_CLR_RESET);
	fprintf(stream, "%s%s%s %s", c, sym, r, prefix);
	vfprintf(stream, fmt, ap);
	fputc('\n', stream);
}

void ui_ok(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprint_status(stdout, UI_CLR_OK, "✓", "", fmt, ap);
	va_end(ap);
}

void ui_info(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprint_status(stdout, UI_CLR_HEAD, "•", "", fmt, ap);
	va_end(ap);
}

void ui_warn(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vprint_status(stderr, UI_CLR_WARN, "!", "rice: warning: ", fmt, ap);
	va_end(ap);
}

static int err_quiet = 0;

void ui_set_err_quiet(int quiet)
{
	err_quiet = quiet;
}

void ui_err(const char *fmt, ...)
{
	if (err_quiet)
		return;
	va_list ap;
	va_start(ap, fmt);
	vprint_status(stderr, UI_CLR_ERR, "✗", "rice: ", fmt, ap);
	va_end(ap);
}

void ui_diag(const char *detail)
{
	if (err_quiet || !detail || detail[0] == '\0')
		return;
	const char *d = ui_color(stderr, UI_CLR_DIM);
	const char *r = ui_color(stderr, UI_CLR_RESET);
	const char *p = detail;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' '))
			len--;
		if (len > 0)
			fprintf(stderr, "  %s%.*s%s\n", d, (int)len, p, r);
		if (!nl)
			break;
		p = nl + 1;
	}
}

void ui_summary(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stdout, "%s", ui_color(stdout, UI_CLR_DIM));
	vfprintf(stdout, fmt, ap);
	fprintf(stdout, "%s\n", ui_color(stdout, UI_CLR_RESET));
	va_end(ap);
}

int ui_err_usage(const char *usage)
{
	ui_err("usage: %s", usage);
	return RICE_ERR_ARGS;
}

static int confirm_from_stream(const char *message, FILE *in)
{
	fprintf(stderr, "%s?%s %s [y/N] ",
	        ui_color(stderr, UI_CLR_WARN), ui_color(stderr, UI_CLR_RESET), message);
	fflush(stderr);

	char buf[32];
	if (!fgets(buf, sizeof(buf), in))
		return 0;
	return buf[0] == 'y' || buf[0] == 'Y';
}

int ui_confirm(const char *message)
{
	return confirm_from_stream(message, stdin);
}

int ui_confirm_tty(const char *message)
{
	FILE *tty = fopen("/dev/tty", "r");
	if (!tty) {
		ui_err("cannot prompt for confirmation without a terminal");
		return -1;
	}
	int ans = confirm_from_stream(message, tty);
	fclose(tty);
	return ans;
}

void ui_table(FILE *out, size_t ncols, const char *const *headers,
              size_t nrows, const char *const *cells)
{
	if (!out || ncols == 0)
		return;

	size_t *widths = calloc(ncols, sizeof(*widths));
	if (!widths)
		return;

	if (headers) {
		for (size_t c = 0; c < ncols; c++) {
			size_t len = headers[c] ? strlen(headers[c]) : 0;
			if (len > widths[c])
				widths[c] = len;
		}
	}
	for (size_t r = 0; r < nrows; r++) {
		for (size_t c = 0; c < ncols; c++) {
			const char *val = cells[r * ncols + c];
			size_t len = val ? strlen(val) : 0;
			if (len > widths[c])
				widths[c] = len;
		}
	}

	if (headers) {
		const char *h = ui_color(out, UI_CLR_HEAD);
		const char *rst = ui_color(out, UI_CLR_RESET);
		fputs(h, out);
		for (size_t c = 0; c < ncols; c++) {
			const char *val = headers[c] ? headers[c] : "";
			if (c + 1 < ncols)
				fprintf(out, "%-*s  ", (int)widths[c], val);
			else
				fputs(val, out);
		}
		fputs(rst, out);
		fputc('\n', out);
	}

	for (size_t r = 0; r < nrows; r++) {
		for (size_t c = 0; c < ncols; c++) {
			const char *val = cells[r * ncols + c] ? cells[r * ncols + c] : "";
			if (c + 1 < ncols)
				fprintf(out, "%-*s  ", (int)widths[c], val);
			else
				fputs(val, out);
		}
		fputc('\n', out);
	}

	free(widths);
}

static void copy_trunc(char *dst, size_t cap, const char *src)
{
	if (!src || cap == 0) {
		if (cap > 0)
			dst[0] = '\0';
		return;
	}
	size_t len = strlen(src);
	if (len >= cap)
		len = cap - 1;
	memcpy(dst, src, len);
	dst[len] = '\0';
}

static void draw_progress_line(const struct ui_progress *p)
{
	if (!p->active || !p->is_tty)
		return;

	int width = ui_term_width(stderr);
	int max_cols = (width > 1) ? width - 1 : 79;
	char line[512];

	if (p->is_bar && p->last_pct >= 0) {
		int bar_w = 20;
		if (max_cols < 50)
			bar_w = 10;
		int filled = (p->last_pct * bar_w) / 100;
		if (filled > bar_w)
			filled = bar_w;
		char bar[24];
		for (int i = 0; i < bar_w; i++)
			bar[i] = (i < filled) ? '=' : ' ';
		bar[bar_w] = '\0';
		if (p->target[0] != '\0')
			snprintf(line, sizeof(line), "[%s] %3d%% %s %s",
			         bar, p->last_pct, p->label, p->target);
		else
			snprintf(line, sizeof(line), "[%s] %3d%% %s",
			         bar, p->last_pct, p->label);
	} else {
		static const char spin_chars[] = "|/-\\";
		char ch = spin_chars[p->tick % 4];
		if (p->target[0] != '\0')
			snprintf(line, sizeof(line), "[%c] %s %s...", ch, p->label, p->target);
		else
			snprintf(line, sizeof(line), "[%c] %s...", ch, p->label);
	}

	if ((int)strlen(line) > max_cols)
		line[max_cols] = '\0';

	fprintf(stderr, "\r\033[K%s%s%s",
	        ui_color(stderr, UI_CLR_DIM), line, ui_color(stderr, UI_CLR_RESET));
	fflush(stderr);
}

void ui_spinner_start(struct ui_progress *p, const char *label, const char *target)
{
	if (!p)
		return;
	memset(p, 0, sizeof(*p));
	p->active = 1;
	p->is_tty = ui_is_tty(stderr);
	p->is_bar = 0;
	p->last_pct = -1;
	p->last_draw_ms = now_ms();
	copy_trunc(p->label, sizeof(p->label), label ? label : "Working");
	copy_trunc(p->target, sizeof(p->target), target);
	draw_progress_line(p);
}

void ui_spinner_tick(struct ui_progress *p)
{
	if (!p || !p->active || !p->is_tty)
		return;
	long long now = now_ms();
	if (now - p->last_draw_ms < 80)
		return;
	p->last_draw_ms = now;
	p->tick = (p->tick + 1) % 4;
	draw_progress_line(p);
}

void ui_progress_start(struct ui_progress *p, const char *label, const char *target)
{
	if (!p)
		return;
	memset(p, 0, sizeof(*p));
	p->active = 1;
	p->is_tty = ui_is_tty(stderr);
	p->is_bar = 1;
	p->last_pct = 0;
	p->last_draw_ms = now_ms();
	copy_trunc(p->label, sizeof(p->label), label ? label : "Working");
	copy_trunc(p->target, sizeof(p->target), target);
	draw_progress_line(p);
}

void ui_progress_pct(struct ui_progress *p, int pct)
{
	if (!p || !p->active)
		return;
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	p->is_bar = 1;
	if (!p->is_tty)
		return;
	long long now = now_ms();
	if (pct == p->last_pct && now - p->last_draw_ms < 80)
		return;
	p->last_pct = pct;
	p->last_draw_ms = now;
	draw_progress_line(p);
}

void ui_progress_update(struct ui_progress *p, long long done, long long total)
{
	if (!p || !p->active || total <= 0)
		return;
	int pct = (int)((done * 100LL) / total);
	ui_progress_pct(p, pct);
}

void ui_progress_finish(struct ui_progress *p, int ok, const char *msg)
{
	if (!p || !p->active)
		return;
	if (p->is_tty) {
		fprintf(stderr, "\r\033[K");
		fflush(stderr);
	}
	p->active = 0;
	if (msg && msg[0] != '\0') {
		if (ok)
			ui_ok("%s", msg);
		else
			ui_err("%s", msg);
	}
}

static void print_compact_help(int show_hint)
{
	const char *h = ui_color(stdout, UI_CLR_HEAD);
	const char *d = ui_color(stdout, UI_CLR_DIM);
	const char *r = ui_color(stdout, UI_CLR_RESET);

	printf("%srice%s %s - minimal dotfile, file, and binary manager\n\n"
	       "%sUsage:%s rice <command> [args]\n\n"
	       "%sdotfiles:%s\n"
	       "  init [remote] [-f]            initialize repository\n"
	       "  add <path...>            %s(a)%s  track files\n"
	       "  remove <path>           %s(rm)%s  untrack files\n"
	       "  list                    %s(ls)%s  list tracked files\n"
	       "  status                  %s(st)%s  show changes\n"
	       "  diff [path]              %s(d)%s  show differences\n"
	       "  push                     %s(p)%s  commit and push\n"
	       "  pull [-f]               %s(pl)%s  fetch and integrate updates\n"
	       "  switch [-c] <branch>    %s(sw)%s  switch branch\n"
	       "  branches [-a]           %s(br)%s  list branches\n"
	       "  discard [path] [-f]    %s(dis)%s  discard changes\n"
	       "  restore                 %s(rs)%s  restore missing files\n\n"
	       "%sinstallers:%s\n"
	       "  install <src> [dest]     %s(i)%s  install files\n"
	       "  bin <command>                 manage binaries\n\n"
	       "%sutility:%s\n"
	       "  doctor                        check repository health\n"
	       "  help [command]                show help\n"
	       "  version                       show version\n",
	       h, r, RICE_VERSION,
	       h, r,
	       h, r,
	       d, r, d, r, d, r, d, r, d, r, d, r, d, r, d, r, d, r, d, r, d, r,
	       h, r,
	       d, r,
	       h, r);

	if (show_hint)
		printf("\nUse 'rice help' for examples and detailed help.\n");
}

void ui_print_main_help(void)
{
	print_compact_help(1);
}

void ui_print_full_help(void)
{
	const char *h = ui_color(stdout, UI_CLR_HEAD);
	const char *r = ui_color(stdout, UI_CLR_RESET);

	print_compact_help(0);
	printf("\n%soptions:%s\n"
	       "  -h, --help                    show compact help\n"
	       "  -V, --version                 show version\n\n"
	       "%sexamples:%s\n"
	       "  rice init git@github.com:user/dotfiles.git\n"
	       "  rice add ~/.bashrc ~/.config/nvim\n"
	       "  rice push\n"
	       "  rice i https://github.com/user/repo/tree/main/browser\n"
	       "  rice bin sharkdp/bat\n",
	       h, r, h, r);
}

struct cmd_help_entry {
	const char *name;
	const char *alias;
	const char *usage;
	const char *summary;
};

static const struct cmd_help_entry cmd_helps[] = {
	{"init", NULL, "rice init [remote] [--force]", "Initialize ~/.rice bare repository (--force reinitializes with backup)."},
	{"add", "a", "rice add <path...>", "Track one or more dotfiles in ~/.rice."},
	{"remove", "rm", "rice remove <path>", "Untrack a dotfile without deleting it from HOME."},
	{"list", "ls", "rice list", "List all tracked dotfiles."},
	{"status", "st", "rice status", "Show repository status."},
	{"diff", "d", "rice diff [path]", "Show uncommitted changes for tracked dotfiles."},
	{"push", "p", "rice push", "Stage tracked changes, commit if needed, and push to remote."},
	{"pull", "pl", "rice pull [-f]", "Pull updates from remote (-f allows pulling with local changes)."},
	{"switch", "sw", "rice switch [-c] <branch>", "Switch branches (-c creates a new branch)."},
	{"branches", "br", "rice branches [-a|--all]", "List local branches (-a/--all fetches and lists remote branches)."},
	{"discard", "dis", "rice discard [path...] [-f]", "Discard uncommitted changes (-f skips confirmation)."},
	{"restore", "rs", "rice restore", "Restore missing tracked dotfiles from HEAD into HOME (preserves conflicts)."},
	{"doctor", NULL, "rice doctor", "Check required/optional tools and repository health."},
	{"help", NULL, "rice help [command]", "Show help for rice or a specific command."},
	{"version", NULL, "rice version", "Print the rice version."},
	{NULL, NULL, NULL, NULL}
};

int ui_print_cmd_help(const char *cmd)
{
	if (!cmd) {
		ui_print_main_help();
		return RICE_OK;
	}
	if (strcmp(cmd, "install") == 0 || strcmp(cmd, "i") == 0) {
		print_install_help();
		return RICE_OK;
	}
	if (strcmp(cmd, "bin") == 0) {
		print_bin_help();
		return RICE_OK;
	}

	for (size_t i = 0; cmd_helps[i].name != NULL; i++) {
		if (strcmp(cmd, cmd_helps[i].name) == 0 ||
		    (cmd_helps[i].alias && strcmp(cmd, cmd_helps[i].alias) == 0)) {
			const char *h = ui_color(stdout, UI_CLR_HEAD);
			const char *r = ui_color(stdout, UI_CLR_RESET);
			printf("%sUsage:%s %s\n%s\n", h, r, cmd_helps[i].usage, cmd_helps[i].summary);
			return RICE_OK;
		}
	}

	ui_err("unknown help topic '%s'", cmd);
	return RICE_ERR_ARGS;
}
