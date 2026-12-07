#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int run_with_stdin(char *const argv[], const char *input)
{
	int fds[2];
	assert(pipe(fds) == 0);
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		dup2(fds[0], STDIN_FILENO);
		close(fds[0]);
		close(fds[1]);
		execvp(argv[0], argv);
		_exit(127);
	}
	close(fds[0]);
	if (input) {
		size_t len = strlen(input);
		assert(write(fds[1], input, len) == (ssize_t)len);
	}
	close(fds[1]);
	int st = 0;
	assert(waitpid(pid, &st, 0) == pid);
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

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
	assert(freopen("/dev/null", "r", stdin) != NULL);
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
	char *rs_cap = NULL;
	assert(run_process_capture(rs_argv, &rs_cap) == RICE_OK);
	assert(rs_cap && strstr(rs_cap, "Restored .bashrc") != NULL);
	assert(strstr(rs_cap, "Restored 1 file") != NULL);
	free(rs_cap);
	assert(path_is_symlink(bashrc2) == 0);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-bashrc\n") == 0);

	/* Up-to-date restore reports All dotfiles up to date */
	rs_cap = NULL;
	assert(run_process_capture(rs_argv, &rs_cap) == RICE_OK);
	assert(rs_cap && strstr(rs_cap, "All dotfiles up to date") != NULL);
	free(rs_cap);

	/* Declined prompt ('n') and EOF preserve conflict */
	write_text(bashrc2, "local-decline\n");
	assert(run_with_stdin(rs_argv, "n\n") != RICE_OK);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "local-decline\n") == 0);
	assert(run_with_stdin(rs_argv, NULL) != RICE_OK);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "local-decline\n") == 0);

	/* Accepted prompt ('y') backs up to .bak and replaces file; existing .bak/.bak.1 are never overwritten */
	assert(run_with_stdin(rs_argv, "y\n") == RICE_OK);
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-bashrc\n") == 0);
	char *bak0 = path_join(home2, ".bashrc.bak");
	read_text(bak0, buf, sizeof(buf));
	assert(strcmp(buf, "local-decline\n") == 0);

	/* Existing .bashrc.bak (file) -> .bashrc.bak.1 */
	write_text(bashrc2, "local-second\n");
	assert(run_with_stdin(rs_argv, "y\n") == RICE_OK);
	read_text(bak0, buf, sizeof(buf));
	assert(strcmp(buf, "local-decline\n") == 0);
	char *bak1 = path_join(home2, ".bashrc.bak.1");
	read_text(bak1, buf, sizeof(buf));
	assert(strcmp(buf, "local-second\n") == 0);

	/* Existing .bashrc.bak.2 as dangling symlink -> .bashrc.bak.3 */
	char *bak2 = path_join(home2, ".bashrc.bak.2");
	char *bak3 = path_join(home2, ".bashrc.bak.3");
	assert(symlink("/nonexistent/dangling-bak", bak2) == 0);
	assert(unlink(bashrc2) == 0);
	assert(mkdir_p(bashrc2) == 0); /* conflicting directory */
	assert(run_with_stdin(rs_argv, "y\n") == RICE_OK);
	assert(path_is_symlink(bak2) == 1);
	struct stat b3_st;
	assert(lstat(bak3, &b3_st) == 0 && S_ISDIR(b3_st.st_mode));
	read_text(bashrc2, buf, sizeof(buf));
	assert(strcmp(buf, "repo-bashrc\n") == 0);

	/* Backup rename failure (read-only home2 for non-root) aborts without replacing conflict */
	if (geteuid() != 0) {
		write_text(bashrc2, "local-ro\n");
		assert(chmod(home2, 0555) == 0);
		assert(run_with_stdin(rs_argv, "y\n") != RICE_OK);
		assert(chmod(home2, 0755) == 0);
		read_text(bashrc2, buf, sizeof(buf));
		assert(strcmp(buf, "local-ro\n") == 0);
		assert(run_with_stdin(rs_argv, "y\n") == RICE_OK);
	}
	assert(rmdir(bak3) == 0);
	assert(unlink(bak2) == 0);
	assert(unlink(bak1) == 0);
	assert(unlink(bak0) == 0);
	free(bak3);
	free(bak2);
	free(bak1);
	free(bak0);

	/* rice clean: summary, confirmation, -f, and strict scope */
	char cdir[64];
	snprintf(cdir, sizeof(cdir), "/tmp/rice-%lu", (unsigned long)getuid());
	assert(mkdir_p(cdir) == 0);
	char *tmp_rice = path_join(cdir, "rice-clean-test.tar.gz");
	char *tmp_unrel = path_join(cdir, "unrelated-clean-keep.txt");
	write_text(tmp_rice, "0123456789abcdef");
	write_text(tmp_unrel, "keep-tmp\n");

	char *mbak0 = path_join(home2, ".bashrc.bak");
	char *mbak1 = path_join(home2, ".bashrc.bak.1");
	char *user_bak = path_join(home2, "notes.txt.bak");
	write_text(mbak0, "managed-bak-0\n");
	write_text(mbak1, "managed-bak-1\n");
	write_text(user_bak, "user-bak-keep\n");

	/* Create a git stash in home2 to verify rice clean preserves stashes */
	write_text(bashrc2, "stashed-local\n");
	assert(run_process((char *[]){"git", "--git-dir", rice2, "--work-tree", home2,
	                               "-c", "core.bare=false", "stash", "push", "-m", "clean-keep-stash", NULL}) == 0);

	/* Declined & EOF preserve all files */
	char *cl_argv[] = {"./rice", "clean", NULL};
	assert(run_with_stdin(cl_argv, "n\n") != RICE_OK);
	assert(run_with_stdin(cl_argv, NULL) != RICE_OK);
	assert(file_exists(tmp_rice) == 1 && file_exists(mbak0) == 1 && file_exists(mbak1) == 1);

	/* Accepted removes only rice temp files and managed backups */
	assert(run_with_stdin(cl_argv, "y\n") == RICE_OK);
	assert(file_exists(tmp_rice) == 0 && file_exists(mbak0) == 0 && file_exists(mbak1) == 0);
	assert(file_exists(tmp_unrel) == 1 && file_exists(user_bak) == 1);

	char *st_out = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice2, "--work-tree", home2,
	                                       "-c", "core.bare=false", "stash", "list", NULL}, &st_out) == 0);
	assert(st_out && strstr(st_out, "clean-keep-stash") != NULL);
	free(st_out);

	/* rice clean -f skips confirmation and displays paths (with ~ for $HOME) */
	write_text(tmp_rice, "more-bytes");
	write_text(mbak0, "managed-f\n");
	char *clf_argv[] = {"./rice", "clean", "-f", NULL};
	char *clf_out = NULL;
	assert(run_process_capture(clf_argv, &clf_out) == RICE_OK);
	assert(clf_out && strstr(clf_out, "Temporary downloads: 1 file") != NULL);
	assert(strstr(clf_out, tmp_rice) != NULL);
	assert(strstr(clf_out, "Managed backups:     1 file") != NULL);
	assert(strstr(clf_out, "~/.bashrc.bak") != NULL);
	free(clf_out);
	assert(file_exists(tmp_rice) == 0 && file_exists(mbak0) == 0);
	assert(file_exists(tmp_unrel) == 1 && file_exists(user_bak) == 1);

	/* Nothing to clean succeeds */
	char *cl_out = NULL;
	assert(run_process_capture(cl_argv, &cl_out) == RICE_OK);
	assert(cl_out && strstr(cl_out, "Nothing to clean") != NULL);
	free(cl_out);

	unlink(tmp_unrel);
	unlink(user_bak);
	free(user_bak);
	free(mbak1);
	free(mbak0);
	free(tmp_unrel);
	free(tmp_rice);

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

	/* Declining conflict in rice restore still restores non-conflicting missing files and returns RICE_ERR_CANCEL */
	{
		write_text(bashrc2, "keep-local-edit\n");
		unlink(utf8_2);
		assert(file_exists(utf8_2) == 0);
		char *decl_argv[] = {"sh", "-c", "printf 'n\\n' | ./rice restore", NULL};
		assert(run_process(decl_argv) == RICE_ERR_CANCEL);
		read_text(bashrc2, buf, sizeof(buf));
		assert(strcmp(buf, "keep-local-edit\n") == 0);
		assert(file_exists(utf8_2) == 1);
	}

	/* External restore (-r / --repo) works without rice init and leaves ~/.rice untouched */
	{
		char ext_tmpl[] = "/tmp/rice-ext-rs-XXXXXX";
		char *ext_home = mkdtemp(ext_tmpl);
		assert(ext_home != NULL);
		assert(setenv("HOME", ext_home, 1) == 0);

		char *ext_rice = path_join(ext_home, ".rice");
		assert(file_exists(ext_rice) == 0);

		assert(run_process((char *[]){"git", "--git-dir", remote, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", remote, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);

		/* Invalid -r / -b invocations */
		assert(run_process((char *[]){"./rice", "restore", "-r", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "restore", "-r", remote, "-r", remote, NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "restore", "-r", remote, "extra", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "restore", "-r", remote, "-b", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "restore", "-r", remote, "-b", "no-such-branch", NULL}) == RICE_ERR_SOURCE);

		/* Push a secondary branch 'alt' to remote and restore from it with -b */
		char *alt_seed = path_join(ext_home, "alt_seed");
		char alt_cmd[2048];
		snprintf(alt_cmd, sizeof(alt_cmd),
		         "git clone '%s' '%s' && git -C '%s' checkout -b alt && "
		         "git -C '%s' config user.name T && git -C '%s' config user.email t@e.com && "
		         "printf 'from-alt\\n' > '%s/.alt_only' && "
		         "git -C '%s' add .alt_only && git -C '%s' commit -m alt && "
		         "git -C '%s' push origin alt",
		         remote, alt_seed, alt_seed, alt_seed, alt_seed, alt_seed, alt_seed, alt_seed, alt_seed);
		assert(run_process((char *[]){"sh", "-c", alt_cmd, NULL}) == 0);
		rm_rf_test(alt_seed);
		free(alt_seed);
		char *ext_alt = path_join(ext_home, ".alt_only");
		assert(run_process((char *[]){"./rice", "restore", "-r", remote, "-b", "alt", NULL}) == RICE_OK);
		read_text(ext_alt, buf, sizeof(buf));
		assert(strcmp(buf, "from-alt\n") == 0);
		unlink(ext_alt);
		free(ext_alt);

		/* Restores all files from external repo without .rice */
		char *ext_bashrc = path_join(ext_home, ".bashrc");
		char *ext_app = path_join(ext_home, ".config/app.conf");
		char *ext_rs[] = {"./rice", "restore", "-r", remote, NULL};
		assert(run_process(ext_rs) == RICE_OK);
		assert(file_exists(ext_rice) == 0);
		read_text(ext_bashrc, buf, sizeof(buf));
		assert(strcmp(buf, "repo-bashrc\n") == 0);
		read_text(ext_app, buf, sizeof(buf));
		assert(strcmp(buf, "repo-app\n") == 0);

		/* Conflict prompt + backup works with --repo */
		write_text(ext_bashrc, "local-mod\n");
		char ext_cmd[1024];
		snprintf(ext_cmd, sizeof(ext_cmd), "printf 'y\\n' | ./rice restore --repo '%s'", remote);
		assert(run_process((char *[]){"sh", "-c", ext_cmd, NULL}) == RICE_OK);
		read_text(ext_bashrc, buf, sizeof(buf));
		assert(strcmp(buf, "repo-bashrc\n") == 0);
		char *ext_bak = path_join(ext_home, ".bashrc.bak");
		read_text(ext_bak, buf, sizeof(buf));
		assert(strcmp(buf, "local-mod\n") == 0);
		assert(file_exists(ext_rice) == 0);

		/* Existing ~/.rice is not modified by restore -r, and restore -b works on initialized ~/.rice */
		assert(run_process((char *[]){"./rice", "init", remote, NULL}) == RICE_OK);
		char *head_before = NULL;
		assert(run_process_capture((char *[]){"git", "--git-dir", ext_rice, "symbolic-ref", "HEAD"}, &head_before) == 0);
		unlink(ext_app);
		assert(run_process(ext_rs) == RICE_OK);
		assert(file_exists(ext_app) == 1);
		char *head_after = NULL;
		assert(run_process_capture((char *[]){"git", "--git-dir", ext_rice, "symbolic-ref", "HEAD"}, &head_after) == 0);
		assert(strcmp(head_before, head_after) == 0);
		free(head_after);

		/* restore -b alt on initialized ~/.rice fetches origin/alt without switching HEAD */
		char *ext_alt2 = path_join(ext_home, ".alt_only");
		assert(file_exists(ext_alt2) == 0);
		assert(run_process((char *[]){"./rice", "restore", "-b", "alt", NULL}) == RICE_OK);
		read_text(ext_alt2, buf, sizeof(buf));
		assert(strcmp(buf, "from-alt\n") == 0);
		assert(run_process((char *[]){"./rice", "restore", "-b", "no-such-branch", NULL}) == RICE_ERR_SOURCE);
		char *head_after_b = NULL;
		assert(run_process_capture((char *[]){"git", "--git-dir", ext_rice, "symbolic-ref", "HEAD"}, &head_after_b) == 0);
		assert(strcmp(head_before, head_after_b) == 0);
		free(head_after_b);
		free(head_before);
		free(ext_alt2);

		free(ext_bak);
		free(ext_app);
		free(ext_bashrc);
		free(ext_rice);
		rm_rf_test(ext_home);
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
