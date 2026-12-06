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

static void read_text(const char *path, char *buf, size_t cap)
{
	FILE *f = fopen(path, "r");
	assert(f != NULL);
	size_t n = fread(buf, 1, cap - 1, f);
	buf[n] = '\0';
	fclose(f);
}

static void rm_rf_test(const char *path)
{
	char *argv[] = {"rm", "-rf", (char *)path, NULL};
	assert(run_process(argv) == 0);
}

int main(void)
{
	char home1_tmpl[] = "/tmp/rice-p4-h1-XXXXXX";
	char rem_tmpl[] = "/tmp/rice-p4-rem-XXXXXX";
	char home2_tmpl[] = "/tmp/rice-p4-h2-XXXXXX";
	char *home1 = mkdtemp(home1_tmpl);
	char *remote = mkdtemp(rem_tmpl);
	char *home2 = mkdtemp(home2_tmpl);
	assert(home1 && remote && home2);

	/* Seed remote from home1 */
	assert(setenv("HOME", home1, 1) == 0);
	char *init_rem[] = {"git", "init", "--bare", remote, NULL};
	assert(run_process(init_rem) == 0);

	char *init1[] = {"./rice", "init", remote, NULL};
	assert(run_process(init1) == RICE_OK);

	char *rice1 = path_join(home1, ".rice");
	char *cfg_n[] = {"git", "--git-dir", rice1, "config", "user.name", "Test", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice1, "config", "user.email", "t@e.com", NULL};
	assert(run_process(cfg_n) == 0);
	assert(run_process(cfg_e) == 0);

	char *conf_dir = path_join(home1, ".config");
	assert(mkdir_p(conf_dir) == 0);
	char *bashrc1 = path_join(home1, ".bashrc");
	char *app1 = path_join(home1, ".config/app.conf");
	char *utf8_1 = path_join(home1, ".caf\xc3\xa9");
	char *quote_1 = path_join(home1, "my \"quoted\".conf");
	write_text(bashrc1, "repo-bashrc\n");
	write_text(app1, "repo-app\n");
	write_text(utf8_1, "repo-cafe\n");
	write_text(quote_1, "repo-quoted\n");

	char *add1[] = {"./rice", "add", bashrc1, app1, utf8_1, quote_1, NULL};
	assert(run_process(add1) == RICE_OK);
	char *ci1[] = {"git", "--git-dir", rice1, "--work-tree", home1, "commit", "-m", "seed", NULL};
	assert(run_process(ci1) == 0);
	char *push1[] = {"git", "--git-dir", rice1, "push", "-u", "origin", "HEAD", NULL};
	assert(run_process(push1) == 0);

	/* Clone bare repo into home2 (empty index!) and restore into empty home2 */
	assert(setenv("HOME", home2, 1) == 0);
	char *rice2 = path_join(home2, ".rice");
	char *clone2[] = {"git", "clone", "--bare", remote, rice2, NULL};
	assert(run_process(clone2) == 0);
	char *cfg_wt[] = {"git", "--git-dir", rice2, "config", "core.worktree", home2, NULL};
	assert(run_process(cfg_wt) == 0);

	char *rs_argv[] = {"./rice", "rs", NULL};
	assert(run_process(rs_argv) == RICE_OK);

	char *bashrc2 = path_join(home2, ".bashrc");
	char *app2 = path_join(home2, ".config/app.conf");
	char *utf8_2 = path_join(home2, ".caf\xc3\xa9");
	char *quote_2 = path_join(home2, "my \"quoted\".conf");
	char buf[64];
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-bashrc\n") == 0);
	read_text(app2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-app\n") == 0);
	read_text(utf8_2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-cafe\n") == 0);
	read_text(quote_2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-quoted\n") == 0);

	/* rice list displays UTF-8 and quoted filenames verbatim (unquoted by git) */
	char *ls_out = NULL;
	char *ls_argv[] = {"./rice", "list", NULL};
	assert(run_process_capture(ls_argv, &ls_out) == RICE_OK);
	assert(ls_out && strstr(ls_out, ".caf\xc3\xa9") != NULL);
	assert(strstr(ls_out, "my \"quoted\".conf") != NULL);
	free(ls_out);

	/* Modify .bashrc in home2 to create a conflict: restore preserves it and reports conflict */
	write_text(bashrc2, "local-edit\n");
	assert(run_process(rs_argv) != RICE_OK);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "local-edit\n") == 0);

	/* Existing directory at destination is preserved and reported as conflict, while missing app.conf is restored */
	assert(unlink(bashrc2) == 0);
	assert(mkdir_p(bashrc2) == 0);
	assert(unlink(app2) == 0);
	assert(run_process(rs_argv) != RICE_OK);
	struct stat dir_st;
	assert(lstat(bashrc2, &dir_st) == 0 && S_ISDIR(dir_st.st_mode));
	read_text(app2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-app\n") == 0);
	assert(rmdir(bashrc2) == 0);

	/* Existing valid symlink is preserved and never overwritten */
	char *sym_tgt = path_join(home2, "sym_target.txt");
	write_text(sym_tgt, "keep-target\n");
	assert(symlink(sym_tgt, bashrc2) == 0);
	assert(run_process(rs_argv) != RICE_OK);
	assert(path_is_symlink(bashrc2) == 1);
	read_text(sym_tgt, buf, sizeof(buf));
	assert(strcmp(buf, "keep-target\n") == 0);
	assert(unlink(bashrc2) == 0);
	assert(unlink(sym_tgt) == 0);
	free(sym_tgt);

	/* Existing dangling symlink is preserved and never overwritten */
	assert(symlink("/nonexistent/rice-dangling-target", bashrc2) == 0);
	assert(run_process(rs_argv) != RICE_OK);
	assert(path_is_symlink(bashrc2) == 1);

	/* Removing conflicting symlink lets restore recreate missing .bashrc */
	assert(unlink(bashrc2) == 0);
	assert(run_process(rs_argv) == RICE_OK);
	assert(path_is_symlink(bashrc2) == 0);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-bashrc\n") == 0);

	/* Doctor succeeds and reports tools (including sha256sum) + branch */
	char *doc_out = NULL;
	char *doc_argv[] = {"./rice", "doctor", NULL};
	assert(run_process_capture(doc_argv, &doc_out) == RICE_OK);
	assert(doc_out && strstr(doc_out, "git") && strstr(doc_out, "required") &&
	       strstr(doc_out, "sha256sum") &&
	       strstr(doc_out, "ok") && strstr(doc_out, "remote") && strstr(doc_out, "origin"));
	free(doc_out);

	/* Doctor returns RICE_ERR_DEP (3) when git is missing from PATH */
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	assert(setenv("PATH", "/nonexistent-bin-dir", 1) == 0);
	assert(run_process(doc_argv) == RICE_ERR_DEP);
	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}

	free(utf8_2);
	free(quote_2);
	free(bashrc2);
	free(app2);
	free(rice2);
	free(utf8_1);
	free(quote_1);
	free(bashrc1);
	free(app1);
	free(conf_dir);
	free(rice1);
	rm_rf_test(home1);
	rm_rf_test(remote);
	rm_rf_test(home2);
	printf("test_restore: all tests passed\n");
	return 0;
}
