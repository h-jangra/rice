#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void test_path_join(void)
{
	char *p;

	p = path_join("/home/user", ".bashrc");
	assert(p && strcmp(p, "/home/user/.bashrc") == 0);
	free(p);

	p = path_join("/home/user/", "/.config/rice");
	assert(p && strcmp(p, "/home/user/.config/rice") == 0);
	free(p);

	p = path_join("/", "etc");
	assert(p && strcmp(p, "/etc") == 0);
	free(p);

	p = path_join("/home/user/", "");
	assert(p && strcmp(p, "/home/user") == 0);
	free(p);

	assert(path_join(NULL, "a") == NULL);
	assert(path_join("a", NULL) == NULL);
}

static void test_path_is_within(void)
{
	assert(path_is_within("/home/user", "/home/user") == 1);
	assert(path_is_within("/home/user/.bashrc", "/home/user") == 1);
	assert(path_is_within("/home/user/.bashrc", "/home/user/") == 1);
	assert(path_is_within("/home/user2/.bashrc", "/home/user") == 0);
	assert(path_is_within("/home/user2", "/home/user") == 0);
	assert(path_is_within("/home", "/home/user") == 0);
	assert(path_is_within("/etc/passwd", "/") == 1);
	assert(path_is_within("relative/path", "/home/user") == 0);
	assert(path_is_within(NULL, "/home/user") == 0);
}

static void test_path_normalize_and_fs(void)
{
	char tmpl[] = "/tmp/rice-test-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *real_root = path_normalize(root);
	assert(real_root != NULL);

	/* Create nested directory and regular file */
	char *nested = path_join(real_root, "a/b/c");
	assert(mkdir_p(nested) == 0);
	assert(file_exists(nested) == 1);
	assert(path_is_symlink(nested) == 0);

	char *file_path = path_join(nested, "test.txt");
	FILE *f = fopen(file_path, "w");
	assert(f != NULL);
	fputs("ok", f);
	fclose(f);

	/* Non-existent child under existing parent with .. traversal */
	char *messy = path_join(real_root, "a/b/../b/c/./missing/newfile");
	char *norm = path_normalize(messy);
	char *expected = path_join(real_root, "a/b/c/missing/newfile");
	assert(norm && strcmp(norm, expected) == 0);
	assert(path_is_within(norm, real_root) == 1);
	free(messy);
	free(norm);
	free(expected);

	/* mkdir_p fails when a regular file blocks a parent component */
	char *blocked = path_join(file_path, "sub");
	assert(mkdir_p(blocked) == -1);
	free(blocked);

	/* Symlink pointing outside root is caught by normalize + is_within */
	char *escape_link = path_join(real_root, "escape");
	assert(symlink("/etc", escape_link) == 0);
	assert(path_is_symlink(escape_link) == 1);

	char *escaped_target = path_join(escape_link, "passwd");
	char *norm_escape = path_normalize(escaped_target);
	assert(norm_escape != NULL);
	assert(path_is_within(norm_escape, real_root) == 0);
	free(escaped_target);
	free(norm_escape);

	/* Dangling symlink still resolves parent and reports existence via lstat */
	char *dangling = path_join(real_root, "dangling");
	assert(symlink("/nonexistent/target/xyz", dangling) == 0);
	assert(file_exists(dangling) == 1);
	assert(path_is_symlink(dangling) == 1);
	char *norm_dangling = path_normalize(dangling);
	char *exp_dangling = path_join(real_root, "dangling");
	assert(norm_dangling && strcmp(norm_dangling, exp_dangling) == 0);
	free(norm_dangling);
	free(exp_dangling);

	assert(path_normalize(NULL) == NULL);
	assert(path_normalize("") == NULL);

	/* copy_file and stage_copy_atomic preserve executable permissions */
	char *exec_src = path_join(real_root, "script.sh");
	char *exec_cp = path_join(real_root, "script_cp.sh");
	char *exec_st = path_join(real_root, "script_st.sh");
	FILE *ef = fopen(exec_src, "w");
	assert(ef != NULL);
	fputs("#!/bin/sh\necho ok\n", ef);
	fclose(ef);
	assert(chmod(exec_src, 0755) == 0);
	assert(copy_file(exec_src, exec_cp) == 0);
	assert(stage_copy_atomic(exec_src, exec_st) == 0);
	struct stat st_cp, st_st;
	assert(lstat(exec_cp, &st_cp) == 0 && (st_cp.st_mode & 0777) == 0755);
	assert(lstat(exec_st, &st_st) == 0 && (st_st.st_mode & 0777) == 0755);
	unlink(exec_src);
	unlink(exec_cp);
	unlink(exec_st);
	free(exec_src);
	free(exec_cp);
	free(exec_st);

	/* Cleanup */
	unlink(dangling);
	unlink(escape_link);
	unlink(file_path);
	rmdir(nested);
	char *ab = path_join(real_root, "a/b");
	char *a = path_join(real_root, "a");
	rmdir(ab);
	rmdir(a);
	rmdir(real_root);
	free(ab);
	free(a);
	free(dangling);
	free(escape_link);
	free(file_path);
	free(nested);
	free(real_root);
}

static void test_process_execution(void)
{
	char *ok_argv[] = {"true", NULL};
	assert(run_process(ok_argv) == 0);

	char *fail_argv[] = {"false", NULL};
	assert(run_process(fail_argv) == 1);

	char *missing_argv[] = {"rice-definitely-missing-cmd-xyz", NULL};
	assert(run_process(missing_argv) == 127);

	assert(run_process(NULL) == -1);
	char *empty_argv[] = {NULL};
	assert(run_process(empty_argv) == -1);

	/* Capture short output */
	char *out = NULL;
	char *echo_argv[] = {"printf", "hello\\nworld\\n", NULL};
	assert(run_process_capture(echo_argv, &out) == 0);
	assert(out && strcmp(out, "hello\nworld\n") == 0);
	free(out);

	/* Capture >4096 bytes to exercise buffer growth */
	out = NULL;
	char *seq_argv[] = {"seq", "1", "2000", NULL};
	assert(run_process_capture(seq_argv, &out) == 0);
	assert(out != NULL && strlen(out) > 4096);
	free(out);

	/* Missing command in capture mode */
	out = NULL;
	assert(run_process_capture(missing_argv, &out) == 127);
	free(out);
}

static void test_cli_binary(void)
{
	if (!file_exists("./rice"))
		return;

	char *out = NULL;
	char *ver_argv[] = {"./rice", "version", NULL};
	assert(run_process_capture(ver_argv, &out) == 0);
	assert(out && strcmp(out, "rice " RICE_VERSION "\n") == 0);
	free(out);

	out = NULL;
	char *v_argv[] = {"./rice", "-v", NULL};
	assert(run_process_capture(v_argv, &out) == 0);
	assert(out && strcmp(out, "rice " RICE_VERSION "\n") == 0);
	free(out);

	char *help_argv[] = {"./rice", "help", NULL};
	assert(run_process_capture(help_argv, &out) == 0);
	assert(out && strstr(out, "USAGE") != NULL);
	free(out);

	char *bad_argv[] = {"./rice", "unknown-cmd", NULL};
	assert(run_process_capture(bad_argv, &out) == RICE_ERR_ARGS);
	free(out);
}

int main(void)
{
	test_path_join();
	test_path_is_within();
	test_path_normalize_and_fs();
	test_process_execution();
	test_cli_binary();
	printf("test_util: all tests passed\n");
	return 0;
}
