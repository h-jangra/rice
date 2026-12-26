#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	assert(f != NULL);
	fputs(text, f);
	fclose(f);
}

static void test_ui_formatting_and_tty(void)
{
	/* NO_COLOR and TERM=dumb behavior */
	assert(setenv("NO_COLOR", "1", 1) == 0);
	assert(ui_use_color(stdout) == 0);
	assert(strcmp(ui_color(stdout, UI_CLR_OK), "") == 0);
	unsetenv("NO_COLOR");

	const char *old_term = getenv("TERM");
	char *saved_term = old_term ? strdup(old_term) : NULL;
	assert(setenv("TERM", "dumb", 1) == 0);
	assert(ui_is_tty(stdout) == 0);
	assert(ui_use_color(stdout) == 0);
	if (saved_term) {
		setenv("TERM", saved_term, 1);
		free(saved_term);
	} else {
		unsetenv("TERM");
	}

	/* Command-specific help for all commands: ASCII-only & help <cmd> == <cmd> --help */
	for (size_t i = 0; i < N_COMMANDS; i++) {
		const char *name = COMMANDS[i].name;
		char *out_h = NULL, *err_h = NULL;
		char *out_f = NULL, *err_f = NULL;
		char *argv_h[] = {"./rice", "help", (char *)name, NULL};
		char *argv_f[] = {"./rice", (char *)name, "--help", NULL};
		assert(run_process_io(argv_h, &out_h, &err_h) == RICE_OK);
		assert(run_process_io(argv_f, &out_f, &err_f) == RICE_OK);
		assert(out_h && out_f && strcmp(out_h, out_f) == 0);
		assert(strstr(out_h, "USAGE\n") != NULL);
		assert(strstr(out_h, "\033[") == NULL);
		for (const unsigned char *p = (const unsigned char *)out_h; *p; p++)
			assert(*p <= 0x7E);
		assert(err_h && err_h[0] == '\0');
		assert(err_f && err_f[0] == '\0');
		free(out_h);
		free(err_h);
		free(out_f);
		free(err_f);
	}

	/* Unknown help topic and unknown --help exit 2 and print to stderr */
	char *out = NULL, *err = NULL;
	char *bad_help[] = {"./rice", "help", "no-such-cmd", NULL};
	assert(run_process_io(bad_help, &out, &err) == RICE_ERR_ARGS);
	assert(out && out[0] == '\0');
	assert(err && strstr(err, "error: unknown command 'no-such-cmd'") != NULL);
	assert(strstr(err, "REPOSITORY\n") != NULL);
	for (const unsigned char *p = (const unsigned char *)err; *p; p++)
		assert(*p <= 0x7E);
	free(out);
	free(err);

	char *bad_flag[] = {"./rice", "no-such-cmd", "--help", NULL};
	assert(run_process_io(bad_flag, &out, &err) == RICE_ERR_ARGS);
	assert(out && out[0] == '\0');
	assert(err && strstr(err, "error: unknown command 'no-such-cmd'") != NULL);
	assert(strstr(err, "REPOSITORY\n") != NULL);
	assert(strstr(err, "\033[") == NULL);
	free(out);
	free(err);

	/* Aligned table formatting */
	char tmpl[] = "/tmp/rice-ui-tbl-XXXXXX";
	char *tbl_path = mkdtemp(tmpl);
	assert(tbl_path != NULL);
	char *f = path_join(tbl_path, "table.txt");
	FILE *fp = fopen(f, "w");
	assert(fp != NULL);
	const char *hdrs[] = {"NAME", "STATUS"};
	const char *cells[] = {"git", "ok", "longertool", "missing"};
	ui_table(fp, 2, hdrs, 2, cells);
	fclose(fp);

	fp = fopen(f, "r");
	assert(fp != NULL);
	char buf[512];
	size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
	buf[n] = '\0';
	fclose(fp);
	assert(strstr(buf, "NAME        STATUS\n") != NULL);
	assert(strstr(buf, "git         ok\n") != NULL);
	assert(strstr(buf, "longertool  missing\n") != NULL);
	free(f);
	rm_rf(tbl_path);
}

static void test_subprocess_failures_and_progress(void)
{
	/* Separate stdout/stderr capture on failing subprocess */
	char *out = NULL, *err = NULL;
	char *fail_argv[] = {"sh", "-c", "echo stdout-msg; echo stderr-diag >&2; exit 2", NULL};
	assert(run_process_io(fail_argv, &out, &err) == 2);
	assert(out && strstr(out, "stdout-msg") != NULL);
	assert(err && strstr(err, "stderr-diag") != NULL);
	free(out);
	free(err);

	/* Progress & spinner completion in non-TTY mode */
	struct ui_progress sp;
	ui_spinner_start(&sp, "Fetching", "origin");
	assert(sp.active == 1);
	ui_spinner_tick(&sp);
	ui_progress_finish(&sp, 1, NULL);
	assert(sp.active == 0);

	struct ui_progress bar;
	ui_progress_start(&bar, "Copying", "test.bin");
	ui_progress_update(&bar, 50, 100);
	ui_progress_pct(&bar, 150);
	assert(bar.active == 1);
	ui_progress_finish(&bar, 1, NULL);
	assert(bar.active == 0);

	/* UTF-8 + ANSI progress line formatting and narrow-width truncation */
	struct ui_progress utf8_sp;
	ui_spinner_start(&utf8_sp, "Restoring", ".caf\xc3\xa9-long-target");
	char fmt_buf[256];
	ui_format_progress_line(&utf8_sp, 14, 1, fmt_buf, sizeof(fmt_buf));
	assert(strstr(fmt_buf, "\033[0m") != NULL);
	/* Verify no truncated/invalid UTF-8 sequences */
	for (size_t i = 0; fmt_buf[i] != '\0'; i++) {
		unsigned char b = (unsigned char)fmt_buf[i];
		if ((b & 0xE0) == 0xC0)
			assert((fmt_buf[i + 1] & 0xC0) == 0x80), i += 1;
		else if ((b & 0xF0) == 0xE0)
			assert((fmt_buf[i + 1] & 0xC0) == 0x80 && (fmt_buf[i + 2] & 0xC0) == 0x80), i += 2;
	}
	struct ui_progress narrow_bar;
	ui_progress_start(&narrow_bar, "Copying", "file");
	ui_progress_pct(&narrow_bar, 50);
	ui_format_progress_line(&narrow_bar, 8, 0, fmt_buf, sizeof(fmt_buf));
	assert(fmt_buf[0] != '\0');
	ui_progress_finish(&utf8_sp, 1, NULL);
	ui_progress_finish(&narrow_bar, 1, NULL);

	/* Download progress formatting: known total shows bar + bytes + %, unknown shows bytes only */
	struct ui_progress dl_known;
	ui_spinner_start(&dl_known, "Downloading", "Genshin");
	ui_progress_bytes(&dl_known, 13002342LL, 52428800LL);
	assert(dl_known.is_bar == 1);
	assert(dl_known.last_pct == 24);
	ui_format_progress_line(&dl_known, 120, 0, fmt_buf, sizeof(fmt_buf));
	assert(strstr(fmt_buf, "Downloading Genshin... 12.4 / 50 MB (24%)") != NULL);
	ui_progress_finish(&dl_known, 1, NULL);

	struct ui_progress dl_unknown;
	ui_spinner_start(&dl_unknown, "Downloading", "Genshin");
	ui_progress_bytes(&dl_unknown, 13002342LL, 0);
	assert(dl_unknown.is_bar == 0);
	ui_format_progress_line(&dl_unknown, 120, 0, fmt_buf, sizeof(fmt_buf));
	assert(strstr(fmt_buf, "Downloading Genshin... 12.4 MB") != NULL);
	assert(strchr(fmt_buf, '%') == NULL);
	ui_progress_finish(&dl_unknown, 1, NULL);

	/* Elapsed time on the spinner and ETA on the block bar after 1s */
	struct ui_progress timed;
	ui_spinner_start(&timed, "Fetching", "origin");
	timed.start_ms -= 5000;
	ui_format_progress_line(&timed, 120, 0, fmt_buf, sizeof(fmt_buf));
	assert(strstr(fmt_buf, "Fetching origin... 5s") != NULL);
	ui_progress_finish(&timed, 1, NULL);

	ui_progress_start(&timed, "Building", "pkg");
	timed.start_ms -= 10000;
	timed.last_pct = 50;
	ui_format_progress_line(&timed, 120, 0, fmt_buf, sizeof(fmt_buf));
	assert(strstr(fmt_buf, "50% ~10s") != NULL);
	assert(strstr(fmt_buf, "█") != NULL && strstr(fmt_buf, "▓") != NULL &&
	       strstr(fmt_buf, "░") != NULL);
	ui_progress_finish(&timed, 1, NULL);

	/* Large (>64KB) file copy exercises progress path + exact copy */
	char tmpl[] = "/tmp/rice-ui-prog-XXXXXX";
	char *dir = mkdtemp(tmpl);
	assert(dir != NULL);
	char *big_src = path_join(dir, "big.bin");
	char *big_dst = path_join(dir, "big_copy.bin");
	FILE *bf = fopen(big_src, "wb");
	assert(bf != NULL);
	char chunk[1024];
	memset(chunk, 'A', sizeof(chunk));
	for (int i = 0; i < 80; i++)
		assert(fwrite(chunk, 1, sizeof(chunk), bf) == sizeof(chunk));
	fclose(bf);
	assert(copy_file(big_src, big_dst) == 0);
	assert(file_exists(big_dst) == 1);

	/* Local file:// download_file succeeds and failing download returns RICE_ERR_SOURCE */
	if (tool_exists("curl")) {
		char url[1024];
		snprintf(url, sizeof(url), "file://%s", big_src);
		char *dl_ok = path_join(dir, "dl_ok.bin");
		assert(download_file(url, dl_ok) == RICE_OK);
		assert(file_exists(dl_ok) == 1);
		free(dl_ok);

		char *dl_bad = path_join(dir, "dl_bad.bin");
		assert(download_file("file:///nonexistent/rice-missing-target", dl_bad) == RICE_ERR_SOURCE);
		free(dl_bad);
	}

	/* Non-TTY rice init + status + push failure have no raw ANSI or spinner \r */
	char *fake_home = path_join(dir, "home");
	assert(mkdir_p(fake_home) == 0);
	const char *old_home = getenv("HOME");
	char *saved_home = old_home ? strdup(old_home) : NULL;
	assert(setenv("HOME", fake_home, 1) == 0);

	char *init_argv[] = {"./rice", "init", NULL};
	assert(run_process_io(init_argv, &out, &err) == RICE_OK);
	assert(out && strstr(out, "Initialized repository") != NULL);
	assert(strchr(out, '\r') == NULL && strstr(out, "\033[") == NULL);
	assert(err && strchr(err, '\r') == NULL && strstr(err, "\033[") == NULL);
	free(out);
	free(err);

	char *push_argv[] = {"./rice", "push", NULL};
	assert(run_process_io(push_argv, &out, &err) == RICE_ERR_GENERAL);
	assert(err && strstr(err, "rice: push failed") != NULL);
	assert(strchr(err, '\r') == NULL && strstr(err, "\033[") == NULL);
	free(out);
	free(err);

	if (saved_home) {
		setenv("HOME", saved_home, 1);
		free(saved_home);
	}
	free(fake_home);
	free(big_dst);
	free(big_src);
	rm_rf(dir);
}

static void test_help_and_push_commit(void)
{
	/* Compact default output (rice, rice -h) vs full top-level (rice --help, rice help) */
	char *out_def = NULL, *err_def = NULL;
	assert(run_process_io((char *[]){"./rice", NULL}, &out_def, &err_def) == RICE_ERR_ARGS);
	assert(out_def && strstr(out_def, "rice " RICE_VERSION " - ") != NULL);
	assert(strstr(out_def, "repository ") != NULL);
	assert(strstr(out_def, "installation ") != NULL);
	assert(strstr(out_def, "utilities ") != NULL);
	assert(strstr(out_def, "rice help <command>  detailed help") != NULL);
	for (const unsigned char *p = (const unsigned char *)out_def; *p; p++)
		assert(*p <= 0x7E);
	free(err_def);

	char *out_h = NULL, *err_h = NULL;
	assert(run_process_io((char *[]){"./rice", "-h", NULL}, &out_h, &err_h) == RICE_OK);
	assert(out_h && strcmp(out_h, out_def) == 0);
	free(out_h);
	free(err_h);
	free(out_def);

	char *out_help_flag = NULL, *err_help_flag = NULL;
	assert(run_process_io((char *[]){"./rice", "--help", NULL}, &out_help_flag, &err_help_flag) == RICE_OK);
	assert(out_help_flag && strstr(out_help_flag, "REPOSITORY\n") != NULL);
	assert(strstr(out_help_flag, "INSTALLATION\n") != NULL);
	assert(strstr(out_help_flag, "UTILITIES\n") != NULL);
	assert(strstr(out_help_flag, "GLOBAL OPTIONS\n") != NULL);
	for (const unsigned char *p = (const unsigned char *)out_help_flag; *p; p++)
		assert(*p <= 0x7E);
	free(err_help_flag);

	char *out_full = NULL, *err_full = NULL;
	assert(run_process_io((char *[]){"./rice", "help", NULL}, &out_full, &err_full) == RICE_OK);
	assert(out_full && strcmp(out_full, out_help_flag) == 0);
	free(out_help_flag);
	free(out_full);
	free(err_full);

	/* Color-enabled TTY help output vs NO_COLOR TTY help output */
	{
		const char *pty_script =
			"import pty, os, sys\n"
			"pid, fd = pty.fork()\n"
			"if pid == 0:\n"
			"    if os.environ.get('TERM', 'dumb') == 'dumb':\n"
			"        os.environ['TERM'] = 'xterm-256color'\n"
			"    os.execvp(sys.argv[1], sys.argv[1:])\n"
			"out = bytearray()\n"
			"while True:\n"
			"    try:\n"
			"        d = os.read(fd, 4096)\n"
			"        if not d: break\n"
			"        out.extend(d)\n"
			"    except OSError:\n"
			"        break\n"
			"_, st = os.waitpid(pid, 0)\n"
			"sys.stdout.buffer.write(out)\n"
			"sys.exit(os.waitstatus_to_exitcode(st))\n";

		char *tty_full = NULL;
		char *tty_cmd[] = {"python3", "-c", (char *)pty_script, "./rice", "help", NULL};
		assert(run_process_capture(tty_cmd, &tty_full) == RICE_OK && tty_full);
		assert(strstr(tty_full, UI_CLR_HEAD "REPOSITORY" UI_CLR_RESET) != NULL);
		assert(strstr(tty_full, UI_CLR_HEAD "INSTALLATION" UI_CLR_RESET) != NULL);
		assert(strstr(tty_full, UI_CLR_HEAD "UTILITIES" UI_CLR_RESET) != NULL);
		assert(strstr(tty_full, UI_CLR_CMD "init" UI_CLR_RESET) != NULL);
		assert(strstr(tty_full, UI_CLR_WARN "-h, --help" UI_CLR_RESET) != NULL);
		assert(strstr(tty_full, UI_CLR_DIM) != NULL);
		free(tty_full);

		char *tty_sw = NULL;
		char *tty_sw_cmd[] = {"python3", "-c", (char *)pty_script, "./rice", "help", "switch", NULL};
		assert(run_process_capture(tty_sw_cmd, &tty_sw) == RICE_OK && tty_sw);
		assert(strstr(tty_sw, UI_CLR_ALIAS "sw" UI_CLR_RESET) != NULL);
		assert(strstr(tty_sw, UI_CLR_WARN "<branch>" UI_CLR_RESET) != NULL);
		free(tty_sw);

		assert(setenv("NO_COLOR", "1", 1) == 0);
		char *tty_nc = NULL;
		assert(run_process_capture(tty_cmd, &tty_nc) == RICE_OK && tty_nc);
		assert(strstr(tty_nc, "\033[") == NULL);
		assert(strstr(tty_nc, "REPOSITORY") != NULL);
		free(tty_nc);
		unsetenv("NO_COLOR");
	}

	/* Standalone commit command and help topic are removed */
	char *out_ci = NULL, *err_ci = NULL;
	assert(run_process_io((char *[]){"./rice", "commit", NULL}, &out_ci, &err_ci) == RICE_ERR_ARGS);
	assert(err_ci && strstr(err_ci, "unknown command 'commit'") != NULL);
	free(out_ci);
	free(err_ci);
	assert(run_process_io((char *[]){"./rice", "help", "commit", NULL}, &out_ci, &err_ci) == RICE_ERR_ARGS);
	assert(err_ci && strstr(err_ci, "error: unknown command 'commit'") != NULL);
	free(out_ci);
	free(err_ci);

	/* Command-specific help via rice help <cmd> and alias */
	char *out_cmd = NULL, *err_cmd = NULL;
	assert(run_process_io((char *[]){"./rice", "help", "push", NULL}, &out_cmd, &err_cmd) == RICE_OK);
	assert(out_cmd && strstr(out_cmd, "rice push - ") != NULL);
	assert(strstr(out_cmd, "REPOSITORY\n") == NULL);
	free(out_cmd);
	free(err_cmd);

	assert(run_process_io((char *[]){"./rice", "help", "a", NULL}, &out_cmd, &err_cmd) == RICE_OK);
	assert(out_cmd && strstr(out_cmd, "rice add <path...>") != NULL);
	free(out_cmd);
	free(err_cmd);

	/* Combined commit and push */
	char tmpl[] = "/tmp/rice-pushm-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);
	char *rem = path_join(root, "rem.git");
	char *home = path_join(root, "home");
	assert(mkdir_p(home) == 0);
	assert(run_process((char *[]){"git", "init", "--bare", rem, NULL}) == 0);
	assert(setenv("HOME", home, 1) == 0);
	assert(run_process((char *[]){"./rice", "init", rem, NULL}) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char *bashrc = path_join(home, ".bashrc");
	write_text(bashrc, "v1\n");
	assert(run_process((char *[]){"./rice", "add", bashrc, NULL}) == RICE_OK);

	/* Invalid push argument parsing (-m removed) */
	assert(run_process((char *[]){"./rice", "push", "-m", "msg", NULL}) == RICE_ERR_ARGS);
	assert(run_process((char *[]){"./rice", "push", "extra", NULL}) == RICE_ERR_ARGS);

	/* Commit failure (missing git identity) must NOT push */
	char *out = NULL, *err = NULL;
	assert(run_process_io((char *[]){"./rice", "push", NULL}, &out, &err) != RICE_OK);
	free(out);
	free(err);
	assert(run_process((char *[]){"git", "--git-dir", rem, "rev-parse", "--verify", "HEAD"}) != 0);

	/* Configure git identity and seed upstream */
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "seed", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "push", "-u", "origin", "HEAD", NULL}) == 0);

	/* rice push on modified repo stages, commits with summary message, and pushes */
	write_text(bashrc, "v2\n");
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);
	char *rem_log = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strcmp(rem_log, "rice: update .bashrc\n") == 0);
	free(rem_log);

	/* rice add single file -> rice: add <file> */
	char *rec = path_join(home, "rec.sh");
	write_text(rec, "echo hi\n");
	assert(run_process((char *[]){"./rice", "add", rec, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strcmp(rem_log, "rice: add rec.sh\n") == 0);
	free(rem_log);

	/* rice add dir -> rice: add <dir> dir */
	char *theme_dir = path_join(home, "theme");
	assert(mkdir_p(theme_dir) == 0);
	char *theme_a = path_join(home, "theme/a.conf");
	char *theme_b = path_join(home, "theme/b.conf");
	write_text(theme_a, "a=1\n");
	write_text(theme_b, "b=2\n");
	assert(run_process((char *[]){"./rice", "add", theme_dir, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strcmp(rem_log, "rice: add theme dir\n") == 0);
	free(rem_log);
	free(theme_a);
	free(theme_b);
	free(theme_dir);

	/* rice rm -> rice: remove <file> */
	assert(run_process((char *[]){"./rice", "rm", rec, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strcmp(rem_log, "rice: remove rec.sh\n") == 0);
	free(rem_log);
	free(rec);

	/* Long filename is truncated */
	char *long_f = path_join(home, "very_long_dotfile_name_that_exceeds_seventy_two_characters_limit_for_git_subject.conf");
	write_text(long_f, "x=1\n");
	assert(run_process((char *[]){"./rice", "add", long_f, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strncmp(rem_log, "rice: add very_long_", 20) == 0);
	assert(strlen(rem_log) == 73 && strcmp(rem_log + 69, "...\n") == 0);
	free(rem_log);
	free(long_f);

	/* rice push on clean repo with existing unpushed commit pushes normally */
	write_text(bashrc, "v3\n");
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "add", "-u", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "local only", NULL}) == 0);
	assert(run_process((char *[]){"./rice", "p", NULL}) == RICE_OK);
	assert(run_process_capture((char *[]){"git", "--git-dir", rem, "log", "-1", "--pretty=%s", "--all", NULL}, &rem_log) == 0);
	assert(rem_log && strcmp(rem_log, "local only\n") == 0);
	free(rem_log);

	/* If push fails, local commit is preserved */
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "remote", "set-url", "origin", "/nonexistent/rem.git", NULL}) == 0);
	write_text(bashrc, "v4\n");
	assert(run_process((char *[]){"./rice", "push", NULL}) != RICE_OK);
	char *loc_log = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "log", "-1", "--pretty=%s", NULL}, &loc_log) == 0);
	assert(loc_log && strcmp(loc_log, "rice: update .bashrc\n") == 0);
	free(loc_log);

	free(bashrc);
	free(rice_dir);
	free(home);
	free(rem);
	rm_rf(root);
}

/* Git-like automatic paging for rice list */
static void test_list_paging(void)
{
	if (!tool_exists("python3"))
		return; /* pty-based pager tests need python3 */

	char tmpl[] = "/tmp/rice-page-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);
	char *home = path_join(root, "home");
	assert(mkdir_p(home) == 0);
	assert(setenv("HOME", home, 1) == 0);

	char *init_argv[] = {"./rice", "init", NULL};
	assert(run_process(init_argv) == RICE_OK);

	/* 50 tracked files: long output */
	char file_path[1100];
	for (int i = 0; i < 50; i++) {
		snprintf(file_path, sizeof(file_path), "%s/.f%03d", home, i);
		write_text(file_path, "x\n");
		char *add_argv[] = {"./rice", "add", file_path, NULL};
		assert(run_process(add_argv) == RICE_OK);
	}

	/* python pty runner: small window, pager output goes to a pty */
	char *pty_py = path_join(root, "pty_run.py");
	write_text(pty_py,
		"import fcntl, os, struct, subprocess, sys, termios\n"
		"rows = int(sys.argv[1])\n"
		"master, slave = os.openpty()\n"
		"fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack(\"HHHH\", rows, 80, 0, 0))\n"
		"p = subprocess.Popen(sys.argv[2:], stdin=slave, stdout=slave, stderr=slave, close_fds=True)\n"
		"os.close(slave)\n"
		"while True:\n"
		"    try: data = os.read(master, 4096)\n"
		"    except OSError: break\n"
		"    if not data: break\n"
		"os.close(master)\n"
		"p.wait()\n");

	/* fake pager: record stdin to $CAPTURE_FILE */
	char *fake_pager = path_join(root, "fakepager.sh");
	write_text(fake_pager, "#!/bin/sh\ncat > \"$CAPTURE_FILE\"\n");
	char pager_env[1100];
	snprintf(pager_env, sizeof(pager_env), "sh %s", fake_pager);
	assert(setenv("PAGER", pager_env, 1) == 0);

	char *cap = path_join(root, "cap.txt");
	assert(setenv("CAPTURE_FILE", cap, 1) == 0);

	const char *old_term = getenv("TERM");
	char *saved_term = old_term ? strdup(old_term) : NULL;
	assert(setenv("TERM", "xterm", 1) == 0);

	char rice_bin[1100];
	assert(getcwd(rice_bin, sizeof(rice_bin) - 8) != NULL);
	strcat(rice_bin, "/rice");

	char pty_cmd[3400];

	/* 1. Long output on a TTY (24 rows) invokes the pager with full output */
	snprintf(pty_cmd, sizeof(pty_cmd), "python3 '%s' 24 '%s' list >/dev/null 2>&1", pty_py, rice_bin);
	char *pty_sh[] = {"sh", "-c", pty_cmd, NULL};
	assert(run_process(pty_sh) == 0);
	assert(file_exists(cap) == 1);
	{
		FILE *f = fopen(cap, "r");
		assert(f != NULL);
		char buf[8192];
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		buf[n] = '\0';
		fclose(f);
		assert(strstr(buf, "├── .f000\n") != NULL && strstr(buf, "└── .f049\n") != NULL);
	}
	assert(unlink(cap) == 0);

	/* 2. Output that fits the terminal height does not invoke the pager */
	snprintf(pty_cmd, sizeof(pty_cmd), "python3 '%s' 500 '%s' list >/dev/null 2>&1", pty_py, rice_bin);
	char *pty_short[] = {"sh", "-c", pty_cmd, NULL};
	assert(run_process(pty_short) == 0);
	assert(file_exists(cap) == 0);

	/* 3. Long output piped/redirected is pager-free */
	char *piped_argv[] = {"./rice", "list", NULL};
	char *piped_out = NULL;
	assert(run_process_capture(piped_argv, &piped_out) == RICE_OK);
	assert(piped_out && strstr(piped_out, "├── .f000\n") != NULL && strstr(piped_out, "└── .f049\n") != NULL);
	free(piped_out);
	assert(file_exists(cap) == 0);

	/* 3b. rice st: long output on TTY invokes pager, short TTY & piped do not */
	snprintf(pty_cmd, sizeof(pty_cmd), "python3 '%s' 24 '%s' st >/dev/null 2>&1", pty_py, rice_bin);
	char *pty_st[] = {"sh", "-c", pty_cmd, NULL};
	assert(run_process(pty_st) == 0);
	assert(file_exists(cap) == 1);
	{
		FILE *f = fopen(cap, "r");
		assert(f != NULL);
		char buf[8192];
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		buf[n] = '\0';
		fclose(f);
		assert(strstr(buf, "Added (50)") != NULL && strstr(buf, ".f049") != NULL);
	}
	assert(unlink(cap) == 0);

	snprintf(pty_cmd, sizeof(pty_cmd), "python3 '%s' 500 '%s' st >/dev/null 2>&1", pty_py, rice_bin);
	char *pty_st_short[] = {"sh", "-c", pty_cmd, NULL};
	assert(run_process(pty_st_short) == 0);
	assert(file_exists(cap) == 0);

	char *st_piped_argv[] = {"./rice", "st", NULL};
	piped_out = NULL;
	assert(run_process_capture(st_piped_argv, &piped_out) == RICE_OK);
	assert(piped_out && strstr(piped_out, "Added (50)") != NULL && strstr(piped_out, ".f049") != NULL);
	free(piped_out);
	assert(file_exists(cap) == 0);

	/* 4. Default pager: 'less -FRX' when $PAGER is unset */
	unsetenv("PAGER");
	char *bindir = path_join(root, "bin");
	assert(mkdir_p(bindir) == 0);
	char *fake_less = path_join(bindir, "less");
	char *args_file = path_join(root, "less_args.txt");
	char less_script[2200];
	snprintf(less_script, sizeof(less_script), "#!/bin/sh\necho \"$*\" > '%s'\ncat > /dev/null\n", args_file);
	write_text(fake_less, less_script);
	assert(chmod(fake_less, 0755) == 0);
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", bindir, old_path ? old_path : "");
	assert(setenv("PATH", new_path, 1) == 0);

	snprintf(pty_cmd, sizeof(pty_cmd), "python3 '%s' 24 '%s' list >/dev/null 2>&1", pty_py, rice_bin);
	char *pty_less[] = {"sh", "-c", pty_cmd, NULL};
	assert(run_process(pty_less) == 0);
	{
		FILE *f = fopen(args_file, "r");
		assert(f != NULL);
		char buf[128];
		size_t n = fread(buf, 1, sizeof(buf) - 1, f);
		buf[n] = '\0';
		fclose(f);
		while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
			buf[--n] = '\0';
		assert(strcmp(buf, "-FRX") == 0);
	}

	if (saved_path) { setenv("PATH", saved_path, 1); free(saved_path); }
	if (saved_term) { setenv("TERM", saved_term, 1); free(saved_term); } else unsetenv("TERM");
	unsetenv("CAPTURE_FILE");
	free(args_file);
	free(fake_less);
	free(bindir);
	free(cap);
	free(pty_py);
	free(fake_pager);
	free(home);
	rm_rf(root);
}

int main(void)
{
	/* 1. Help aliases & pre-validation --help */
	char *out = NULL;
	char *h1[] = {"./rice", "--help", NULL};
	assert(run_process_capture(h1, &out) == RICE_OK);
	assert(out && strstr(out, "REPOSITORY") && strstr(out, "INSTALLATION") && strstr(out, "UTILITIES"));
	assert(strstr(out, "\033[") == NULL); /* Non-TTY must not emit ANSI escapes */
	free(out);

	char *h2[] = {"./rice", "help", "i", NULL};
	assert(run_process_capture(h2, &out) == RICE_OK);
	assert(out && strstr(out, "rice i https://github.com/user/repo/tree/main/browser") != NULL);
	free(out);

	char *h3[] = {"./rice", "i", "--help", NULL};
	assert(run_process_capture(h3, &out) == RICE_OK);
	assert(out && strstr(out, "rice install <src> [dest]") != NULL);
	free(out);

	/* --help handled before validating extra/invalid arguments */
	char *h4[] = {"./rice", "install", "bad/arg/1", "extra", "--help", NULL};
	assert(run_process_capture(h4, &out) == RICE_OK);
	assert(out && strstr(out, "ARGUMENTS\n") != NULL);
	free(out);

	/* 2. Color handling (NO_COLOR & non-TTY) */
	assert(setenv("NO_COLOR", "1", 1) == 0);
	assert(ui_use_color(stdout) == 0);
	assert(strcmp(ui_color(stdout, UI_CLR_OK), "") == 0);
	unsetenv("NO_COLOR");

	/* 3. Destination selection & quiet GitHub tree install via local git redirect */
	char tmpl[] = "/tmp/rice-ux-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *repo_src = path_join(root, "upstream");
	char *browser_dir = path_join(repo_src, "browser");
	assert(mkdir_p(browser_dir) == 0);
	char *bf1 = path_join(browser_dir, "prefs.js");
	char *bf2 = path_join(browser_dir, "user.css");
	write_text(bf1, "// prefs\n");
	write_text(bf2, "/* css */\n");

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && "
	         "git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "git -C '%s' add . && "
	         "git -C '%s' commit -m init",
	         repo_src, repo_src, repo_src, repo_src, repo_src);
	char *mk_repo[] = {"sh", "-c", cmd, NULL};
	assert(run_process_io(mk_repo, NULL, NULL) == 0);

	/* Work in an isolated CWD */
	char *work1 = path_join(root, "work1");
	char *work2 = path_join(root, "work2");
	assert(mkdir_p(work1) == 0 && mkdir_p(work2) == 0);

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	/* Redirect https://github.com/user/repo.git -> repo_src */
	assert(setenv("GIT_CONFIG_COUNT", "1", 1) == 0);
	assert(setenv("GIT_CONFIG_KEY_0", "url.", 1) == 0); /* overwritten below */
	char key0[256];
	snprintf(key0, sizeof(key0), "url.%s.insteadOf", repo_src);
	assert(setenv("GIT_CONFIG_KEY_0", key0, 1) == 0);
	assert(setenv("GIT_CONFIG_VALUE_0", "https://github.com/user/repo.git", 1) == 0);

	char old_cwd[1024];
	assert(getcwd(old_cwd, sizeof(old_cwd)) != NULL);

	/* Case A: rice i https://github.com/user/repo/tree/main/browser -> ./browser/ */
	assert(chdir(work1) == 0);
	char *inst_sub[] = {rice_bin, "i", "https://github.com/user/repo/tree/main/browser", NULL};
	assert(run_process_capture(inst_sub, &out) == RICE_OK);
	assert(out && strstr(out, "Cloning into") == NULL);
	assert(strstr(out, "Installed 2 file(s) to ") != NULL);
	assert(strstr(out, "/browser") != NULL);
	free(out);

	char *w1_prefs = path_join(work1, "browser/prefs.js");
	char *w1_css = path_join(work1, "browser/user.css");
	assert(file_exists(w1_prefs) == 1 && file_exists(w1_css) == 1);
	free(w1_prefs);
	free(w1_css);

	/* Case B: rice i https://github.com/user/repo/tree/main/browser . -> ./ */
	assert(chdir(work2) == 0);
	char *inst_dot[] = {rice_bin, "i", "https://github.com/user/repo/tree/main/browser", ".", NULL};
	assert(run_process_capture(inst_dot, &out) == RICE_OK);
	assert(out && strstr(out, "Installed 2 file(s) to ") != NULL);
	free(out);

	char *w2_prefs = path_join(work2, "prefs.js");
	char *w2_css = path_join(work2, "user.css");
	assert(file_exists(w2_prefs) == 1 && file_exists(w2_css) == 1);
	free(w2_prefs);
	free(w2_css);

	assert(chdir(old_cwd) == 0);
	unsetenv("GIT_CONFIG_COUNT");
	unsetenv("GIT_CONFIG_KEY_0");
	unsetenv("GIT_CONFIG_VALUE_0");

	free(rice_bin);
	free(work2);
	free(work1);
	free(bf2);
	free(bf1);
	free(browser_dir);
	free(repo_src);
	rm_rf(root);
	test_ui_formatting_and_tty();
	test_subprocess_failures_and_progress();
	test_help_and_push_commit();
	test_list_paging();
	printf("test_ux: all tests passed\n");
	return 0;
}
