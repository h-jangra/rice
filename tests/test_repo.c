#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void write_text(const char *path, const char *text)
{
	FILE *f = fopen(path, "w");
	assert(f != NULL);
	fputs(text, f);
	fclose(f);
}

static void rm_rf_test(const char *path)
{
	char *argv[] = {"rm", "-rf", (char *)path, NULL};
	assert(run_process(argv) == 0);
}

static int run_with_pty(char *const argv[], const char *input)
{
	int master = posix_openpt(O_RDWR | O_NOCTTY);
	assert(master >= 0);
	assert(grantpt(master) == 0);
	assert(unlockpt(master) == 0);
	char *sname = ptsname(master);
	assert(sname != NULL);

	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		close(master);
		setsid();
		int slave = open(sname, O_RDWR);
		if (slave < 0)
			_exit(126);
		dup2(slave, STDIN_FILENO);
		dup2(slave, STDOUT_FILENO);
		dup2(slave, STDERR_FILENO);
		if (slave > 2)
			close(slave);
		execvp(argv[0], argv);
		_exit(127);
	}

	if (input) {
		size_t len = strlen(input);
		ssize_t w = write(master, input, len);
		(void)w;
	}

	int status = 0;
	char drain[256];
	for (;;) {
		ssize_t r = read(master, drain, sizeof(drain));
		if (r <= 0 && errno != EINTR)
			break;
	}
	close(master);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void test_init_reinit(void)
{
	char tmpl[] = "/tmp/rice-reinit-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *home = path_join(root, "home");
	char *rem1 = path_join(root, "rem1");
	char *rem2 = path_join(root, "rem2");
	char *bad_rem = path_join(root, "bad_rem");
	assert(mkdir_p(home) == 0);
	assert(setenv("HOME", home, 1) == 0);

	/* Create initial repo with a remote, a tracked file, and an unpushed commit */
	char *init1[] = {"./rice", "init", NULL};
	assert(run_process(init1) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git --git-dir='%s' config user.name T && "
	         "git --git-dir='%s' config user.email t@e && "
	         "git --git-dir='%s' remote add origin '%s'",
	         rice_dir, rice_dir, rice_dir, rem1);
	char *setup_sh[] = {"sh", "-c", cmd, NULL};
	assert(run_process(setup_sh) == 0);

	char *dot = path_join(home, ".zshrc");
	write_text(dot, "export ZSH=1\n");
	char *add_argv[] = {"./rice", "add", dot, NULL};
	assert(run_process(add_argv) == RICE_OK);
	char *ci_argv[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "unpushed-work", NULL};
	assert(run_process(ci_argv) == 0);

	/* 1. Non-TTY reinit without --force must refuse */
	char *re_no_force[] = {"./rice", "init", NULL};
	char *re_nontty[] = {"sh", "-c", "./rice init </dev/null", NULL};
	char *out = NULL, *err = NULL;
	assert(run_process_io(re_nontty, &out, &err) == RICE_ERR_GENERAL);
	assert(err && strstr(err, "--force") != NULL);
	free(out);
	free(err);

	/* 2. Interactive PTY cancellation with Enter and 'n' */
	assert(run_with_pty(re_no_force, "\n") == RICE_ERR_CANCEL);
	assert(run_with_pty(re_no_force, "n\n") == RICE_ERR_CANCEL);

	/* Original commit must still be intact */
	char *log_argv[] = {"git", "--git-dir", rice_dir, "log", "--oneline", NULL};
	assert(run_process_capture(log_argv, &out) == 0);
	assert(out && strstr(out, "unpushed-work") != NULL);
	free(out);

	/* 3. Create a bare remote without partial-clone filtering to test rollback on failure */
	char *src_bad = path_join(root, "src_bad");
	assert(mkdir_p(src_bad) == 0);
	snprintf(cmd, sizeof(cmd),
	         "git init --bare '%s' && "
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'x\\n' > '%s/x' && git -C '%s' add x && git -C '%s' commit -m x && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         bad_rem, src_bad, src_bad, src_bad, src_bad, src_bad, src_bad,
	         src_bad, bad_rem, bad_rem);
	char *bad_sh[] = {"sh", "-c", cmd, NULL};
	assert(run_process(bad_sh) == 0);

	char *re_fail[] = {"./rice", "init", bad_rem, "--force", NULL};
	assert(run_process(re_fail) == RICE_ERR_SOURCE);
	/* Existing repo must remain untouched after failed reinit */
	assert(run_process_capture(log_argv, &out) == 0);
	assert(out && strstr(out, "unpushed-work") != NULL);
	free(out);
	char *rem_chk[] = {"git", "--git-dir", rice_dir, "remote", "get-url", "origin", NULL};
	assert(run_process_capture(rem_chk, &out) == 0);
	assert(out && strstr(out, rem1) != NULL);
	free(out);

	/* 4. Forced reinitialization succeeds, prints backup path, and preserves work in backup */
	char *re_force[] = {"./rice", "init", rem2, "--force", NULL};
	assert(run_process_io(re_force, &out, &err) == RICE_OK);
	assert(out && strstr(out, "Backed up previous repository to ") != NULL);
	const char *bline = strstr(out, "Backed up previous repository to ");
	bline += strlen("Backed up previous repository to ");
	size_t blen = strcspn(bline, "\r\n");
	char *backup_dir = malloc(blen + 1);
	assert(backup_dir != NULL);
	memcpy(backup_dir, bline, blen);
	backup_dir[blen] = '\0';
	free(out);
	free(err);

	assert(file_exists(backup_dir) == 1);
	char *blog_argv[] = {"git", "--git-dir", backup_dir, "log", "--oneline", NULL};
	assert(run_process_capture(blog_argv, &out) == 0);
	assert(out && strstr(out, "unpushed-work") != NULL);
	free(out);

	char *brem_argv[] = {"git", "--git-dir", backup_dir, "remote", "get-url", "origin", NULL};
	assert(run_process_capture(brem_argv, &out) == 0);
	assert(out && strstr(out, rem1) != NULL);
	free(out);

	/* New repo has new remote */
	assert(run_process_capture(rem_chk, &out) == 0);
	assert(out && strstr(out, rem2) != NULL);
	free(out);

	/* 5. Interactive PTY confirmation with 'y' reinitializes */
	assert(run_with_pty(re_no_force, "y\n") == RICE_OK);

	free(backup_dir);
	free(src_bad);
	free(dot);
	free(rice_dir);
	free(bad_rem);
	free(rem2);
	free(rem1);
	free(home);
	rm_rf_test(root);
}

static void test_branches_switch_and_status(void)
{
	char tmpl[] = "/tmp/rice-br-st-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *seed = path_join(root, "seed");
	char *home = path_join(root, "home");
	assert(mkdir_p(seed) == 0 && mkdir_p(home) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git init --bare '%s' && "
	         "git -C '%s' init -b main && "
	         "git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'base\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && git -C '%s' commit -m base && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git -C '%s' checkout -b laptop && "
	         "printf 'laptop\\n' > '%s/.laptop' && "
	         "git -C '%s' add .laptop && git -C '%s' commit -m laptop && "
	         "git -C '%s' push '%s' HEAD:laptop && "
	         "git -C '%s' checkout -b work && "
	         "printf 'work\\n' > '%s/.work' && "
	         "git -C '%s' add .work && git -C '%s' commit -m work && "
	         "git -C '%s' push '%s' HEAD:work && "
	         "git --git-dir='%s' config uploadpack.allowFilter true && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         rem, seed, seed, seed, seed, seed, seed, seed, rem,
	         seed, seed, seed, seed, seed, rem,
	         seed, seed, seed, seed, seed, rem, rem, rem);
	char *sh_mk[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_mk) == 0);

	assert(setenv("HOME", home, 1) == 0);

	char *init_argv[] = {"./rice", "init", rem, NULL};
	assert(run_process(init_argv) == RICE_OK);

	/* 1. rice branches lists only local 'main' initially */
	char *out = NULL;
	char *br_local[] = {"./rice", "branches", NULL};
	assert(run_process_capture(br_local, &out) == RICE_OK);
	assert(out && strstr(out, "main") != NULL);
	assert(strstr(out, "origin/laptop") == NULL);
	free(out);

	/* 2. rice branches -a / --all discovers remote branches without downloading blobs */
	char *br_all[] = {"./rice", "branches", "--all", NULL};
	assert(run_process_capture(br_all, &out) == RICE_OK);
	assert(out && strstr(out, "origin/laptop") != NULL && strstr(out, "origin/work") != NULL);
	assert(strstr(out, "origin/HEAD") == NULL);
	free(out);

	char *rice_dir = path_join(home, ".rice");
	char *rev_miss[] = {"git", "--git-dir", rice_dir, "rev-list", "--objects", "--all", "--missing=print", NULL};
	assert(run_process_capture(rev_miss, &out) == 0 && out && strchr(out, '?') != NULL);
	free(out);

	/* 3. Switching to an unfetched remote branch auto-fetches without blobs, creates tracking branch, and leaves HOME untouched */
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' checkout -b server-new && "
	         "printf 'srv\\n' > '%s/.srv' && "
	         "git -C '%s' add .srv && git -C '%s' commit -m srv && "
	         "git -C '%s' push '%s' HEAD:server-new",
	         seed, seed, seed, seed, seed, rem);
	char *sh_new[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_new) == 0);

	char *srv_home = path_join(home, ".srv");
	assert(file_exists(srv_home) == 0);

	char *sw_srv[] = {"./rice", "switch", "server-new", NULL};
	assert(run_process(sw_srv) == RICE_OK);
	/* HOME must NOT be modified by switch */
	assert(file_exists(srv_home) == 0);
	free(srv_home);

	/* Upstream must be origin/server-new and no blobs downloaded */
	char *up_chk[] = {"git", "--git-dir", rice_dir, "rev-parse", "--abbrev-ref", "server-new@{upstream}", NULL};
	assert(run_process_capture(up_chk, &out) == 0 && out && strstr(out, "origin/server-new") != NULL);
	free(out);
	assert(run_process_capture(rev_miss, &out) == 0 && out && strchr(out, '?') != NULL);
	free(out);

	/* Nonexistent branch on reachable origin reports clear Rice error */
	char *sw_nope[] = {"./rice", "switch", "does-not-exist", NULL};
	char *err = NULL;
	assert(run_process_io(sw_nope, &out, &err) == RICE_ERR_SOURCE);
	assert(err && strstr(err, "not found locally or on origin") != NULL);
	free(out);
	free(err);

	/* Switching to an existing local branch ('main') must NOT fetch even if origin is broken */
	char *orig_url = NULL;
	char *get_url[] = {"git", "--git-dir", rice_dir, "remote", "get-url", "origin", NULL};
	assert(run_process_capture(get_url, &orig_url) == 0 && orig_url);
	orig_url[strcspn(orig_url, "\r\n")] = '\0';
	char *bad_url[] = {"git", "--git-dir", rice_dir, "remote", "set-url", "origin", "/nonexistent/rem.git", NULL};
	assert(run_process(bad_url) == 0);

	char *sw_main[] = {"./rice", "switch", "main", NULL};
	assert(run_process(sw_main) == RICE_OK);
	/* Missing branch with unreachable origin reports fetch failure */
	assert(run_process_io(sw_nope, &out, &err) == RICE_ERR_SOURCE);
	assert(err && strstr(err, "failed to fetch from remote") != NULL);
	free(out);
	free(err);

	char *rest_url[] = {"git", "--git-dir", rice_dir, "remote", "set-url", "origin", orig_url, NULL};
	assert(run_process(rest_url) == 0);
	free(orig_url);

	assert(run_process(sw_srv) == RICE_OK);

	/* Restore dotfiles on server-new so working tree is clean */
	char *rs_srv[] = {"./rice", "restore", NULL};
	assert(run_process(rs_srv) == RICE_OK);

	/* 4. Status: clean repo */
	char *st_argv[] = {"./rice", "st", NULL};
	assert(run_process_capture(st_argv, &out) == RICE_OK);
	assert(out && strstr(out, "Branch: server-new") != NULL &&
	       strstr(out, "Clean working tree") != NULL &&
	       strstr(out, "Summary") == NULL &&
	       strstr(out, "Untracked") == NULL);
	free(out);

	/* 5. Status: staged addition (not untracked!), unstaged modification, deletion, rename, untracked */
	char *f_add = path_join(home, ".added_rc");
	write_text(f_add, "added\n");
	char *add_rc[] = {"./rice", "add", f_add, NULL};
	assert(run_process(add_rc) == RICE_OK);

	char *f_srv = path_join(home, ".srv");
	write_text(f_srv, "modified-srv\n");

	char *f_untr = path_join(home, "scratch_note.txt");
	write_text(f_untr, "u\n");

	/* Staged rename: add & commit a file, then git mv it */
	char *f_ren1 = path_join(home, ".ren_old");
	char *f_ren2 = path_join(home, ".ren_new");
	write_text(f_ren1, "rename-content-unique-12345\n");
	char *add_r1[] = {"./rice", "add", f_ren1, NULL};
	assert(run_process(add_r1) == RICE_OK);
	char *cfg_n[] = {"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_n) == 0 && run_process(cfg_e) == 0);
	char *ci_r1[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "ren", "--", f_ren1, NULL};
	assert(run_process(ci_r1) == 0);
	assert(rename(f_ren1, f_ren2) == 0);
	char *rm_r1[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "rm", "--cached", "--", f_ren1, NULL};
	char *add_r2[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "add", "--", f_ren2, NULL};
	assert(run_process(rm_r1) == 0 && run_process(add_r2) == 0);

	assert(run_process_capture(st_argv, &out) == RICE_OK);
	assert(out && strstr(out, "Added (1)") != NULL && strstr(out, "  .added_rc\n") != NULL);
	assert(strstr(out, "Modified (1)") != NULL && strstr(out, "  .srv\n") != NULL);
	assert(strstr(out, "Renamed (1)") != NULL && strstr(out, "  .ren_new\n") != NULL);
	assert(strstr(out, "Deleted (") == NULL && strstr(out, "Summary") == NULL);
	assert(strstr(out, "Untracked") == NULL && strstr(out, "scratch_note.txt") == NULL);
	free(out);

	free(f_ren2);
	free(f_ren1);
	free(f_untr);
	free(f_srv);
	free(f_add);
	free(rice_dir);
	free(home);
	free(seed);
	free(rem);
	rm_rf_test(root);
}

static void assert_file_state(const char *path, const char *expected_content, mode_t expected_mode)
{
	struct stat st;
	assert(lstat(path, &st) == 0);
	assert((st.st_mode & 0777) == expected_mode);
	FILE *f = fopen(path, "r");
	assert(f != NULL);
	char buf[256] = {0};
	size_t n = fread(buf, 1, sizeof(buf) - 1, f);
	buf[n] = '\0';
	fclose(f);
	assert(strcmp(buf, expected_content) == 0);
}

static void test_metadata_only_switch(void)
{
	char tmpl[] = "/tmp/rice-meta-sw-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *home = path_join(root, "home");
	assert(mkdir_p(home) == 0);
	assert(setenv("HOME", home, 1) == 0);

	char *init_argv[] = {"./rice", "init", NULL};
	assert(run_process(init_argv) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char *cfg_n[] = {"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_n) == 0 && run_process(cfg_e) == 0);

	/* Initial commit on master/main with .bashrc and .deleted_rc */
	char *bashrc = path_join(home, ".bashrc");
	char *del_rc = path_join(home, ".deleted_rc");
	write_text(bashrc, "v1-bashrc\n");
	write_text(del_rc, "will-delete\n");
	char *add1[] = {"./rice", "add", bashrc, del_rc, NULL};
	assert(run_process(add1) == RICE_OK);
	char *ci1[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "base", NULL};
	assert(run_process(ci1) == 0);

	/* Create 'target' branch with a conflicting .target_only file */
	char *sw_c[] = {"./rice", "switch", "-c", "target", NULL};
	assert(run_process(sw_c) == RICE_OK);
	char *target_only = path_join(home, ".target_only");
	write_text(target_only, "branch-target-content\n");
	char *add2[] = {"./rice", "add", target_only, NULL};
	assert(run_process(add2) == RICE_OK);
	char *ci2[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "target", NULL};
	assert(run_process(ci2) == 0);

	/* Switch back to initial branch */
	char *br_out = NULL;
	char *br_cmd[] = {"git", "--git-dir", rice_dir, "for-each-ref", "--format=%(refname:short)", "refs/heads", NULL};
	assert(run_process_capture(br_cmd, &br_out) == 0 && br_out);
	const char *base_br = strstr(br_out, "main") ? "main" : "master";
	char *sw_base[] = {"./rice", "switch", (char *)base_br, NULL};
	assert(run_process(sw_base) == RICE_OK);
	free(br_out);

	/* Prepare test HOME state before switching to 'target':
	 * 1) Modified tracked file (.bashrc) with mode 0600
	 * 2) Deleted tracked file (.deleted_rc) removed from HOME
	 * 3) Untracked file (untracked_keep.txt) with mode 0640
	 * 4) Conflicting file (.target_only) with different content and mode 0600
	 */
	write_text(bashrc, "local-modified-bashrc\n");
	assert(chmod(bashrc, 0600) == 0);
	assert(unlink(del_rc) == 0);
	char *untr = path_join(home, "untracked_keep.txt");
	write_text(untr, "keep-untracked\n");
	assert(chmod(untr, 0640) == 0);
	write_text(target_only, "local-conflict-must-survive\n");
	assert(chmod(target_only, 0600) == 0);

	/* Switch to 'target' — update adopted files safely, keep local conflicts/untracked */
	char *sw_target[] = {"./rice", "switch", "target", NULL};
	assert(run_process(sw_target) == RICE_OK);

	assert_file_state(bashrc, "local-modified-bashrc\n", 0600);
	assert_file_state(del_rc, "delete-me\n", 0644);
	assert_file_state(untr, "keep-untracked\n", 0640);
	assert_file_state(target_only, "local-conflict-must-survive\n", 0600);

	/* Verify HEAD points to 'target' and index matches 'target' tree */
	char *head_chk[] = {"git", "--git-dir", rice_dir, "symbolic-ref", "--short", "HEAD", NULL};
	char *out = NULL;
	assert(run_process_capture(head_chk, &out) == 0 && out && strcmp(out, "target\n") == 0);
	free(out);

	char *idx_chk[] = {"git", "--git-dir", rice_dir, "diff-index", "--cached", "--quiet", "target", NULL};
	assert(run_process(idx_chk) == 0);

	/* Unavailable branch fails and leaves HEAD/index untouched */
	char *sw_miss[] = {"./rice", "switch", "no-such-branch", NULL};
	char *err = NULL;
	assert(run_process_io(sw_miss, &out, &err) == RICE_ERR_SOURCE);
	assert(err && strstr(err, "not found locally or on origin") != NULL);
	free(out);
	free(err);

	/* Failed read-tree rolls back HEAD and index safely */
	char *blob_hash = NULL;
	char *ho_args[] = {"git", "--git-dir", rice_dir, "hash-object", "-w", bashrc, NULL};
	assert(run_process_capture(ho_args, &blob_hash) == 0 && blob_hash);
	blob_hash[strcspn(blob_hash, "\r\n")] = '\0';
	char *broken_ref = path_join(rice_dir, "refs/heads/broken");
	write_text(broken_ref, blob_hash);
	free(broken_ref);
	free(blob_hash);

	char *sw_broken[] = {"./rice", "switch", "broken", NULL};
	assert(run_process_io(sw_broken, &out, &err) == RICE_ERR_GENERAL);
	free(out);
	free(err);

	/* HEAD and index must still be on 'target' */
	assert(run_process_capture(head_chk, &out) == 0 && out && strcmp(out, "target\n") == 0);
	free(out);
	assert(run_process(idx_chk) == 0);

	/* Staged changes in index must block switching branches without touching HOME */
	char *staged_f = path_join(home, ".staged_keep");
	write_text(staged_f, "staged-data\n");
	char *add_staged[] = {"./rice", "add", staged_f, NULL};
	assert(run_process(add_staged) == RICE_OK);
	char *sw_blocked[] = {"./rice", "switch", (char *)base_br, NULL};
	assert(run_process(sw_blocked) != RICE_OK);
	assert(run_process_capture(head_chk, &out) == 0 && out && strcmp(out, "target\n") == 0);
	free(out);
	char *ls_staged[] = {"git", "--git-dir", rice_dir, "ls-files", "--error-unmatch", ".staged_keep", NULL};
	assert(run_process(ls_staged) == 0);
	free(staged_f);

	free(untr);
	free(target_only);
	free(del_rc);
	free(bashrc);
	free(rice_dir);
	free(home);
	rm_rf_test(root);
}

static void test_path_handling_and_list(void)
{
	char old_cwd[1024];
	assert(getcwd(old_cwd, sizeof(old_cwd)) != NULL);
	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	char home_tmpl[] = "/tmp/rice-path-XXXXXX";
	char *home = mkdtemp(home_tmpl);
	assert(home != NULL);
	assert(setenv("HOME", home, 1) == 0);

	char *init_argv[] = {rice_bin, "init", NULL};
	assert(run_process(init_argv) == RICE_OK);

	/* Create test tree inside temporary HOME */
	char *bashrc = path_join(home, ".bashrc");
	char *fish_dir = path_join(home, ".config/fish");
	char *waybar_dir = path_join(home, ".config/waybar");
	char *nvim_dir = path_join(home, ".config/nvim");
	char *nested_dir = path_join(home, "a/b/c");
	char *space_dir = path_join(home, "dir with spaces");
	assert(mkdir_p(fish_dir) == 0);
	assert(mkdir_p(waybar_dir) == 0);
	assert(mkdir_p(nvim_dir) == 0);
	assert(mkdir_p(nested_dir) == 0);
	assert(mkdir_p(space_dir) == 0);

	char *fish_theme = path_join(fish_dir, "theme.css");
	char *waybar_cfg = path_join(waybar_dir, "config");
	char *waybar_style = path_join(waybar_dir, "style.css");
	char *nvim_init = path_join(nvim_dir, "init.lua");
	char *nested_file = path_join(nested_dir, "deep.conf");
	char *space_file = path_join(space_dir, "my file.txt");

	write_text(bashrc, "bash\n");
	write_text(fish_theme, "fish\n");
	write_text(waybar_cfg, "wb-cfg\n");
	write_text(waybar_style, "wb-style\n");
	write_text(nvim_init, "nvim\n");
	write_text(nested_file, "deep\n");
	write_text(space_file, "spaced\n");

	/* Reject '.' from HOME itself and paths outside HOME */
	assert(chdir(home) == 0);
	char *add_dot_home[] = {rice_bin, "add", ".", NULL};
	assert(run_process(add_dot_home) != RICE_OK);
	char *add_outside[] = {rice_bin, "add", "../", NULL};
	assert(run_process(add_outside) != RICE_OK);
	char *add_abs_outside[] = {rice_bin, "add", "/etc/passwd", NULL};
	assert(run_process(add_abs_outside) != RICE_OK);

	/* Filename relative to subdirectory CWD */
	assert(chdir(fish_dir) == 0);
	char *add_rel_file[] = {rice_bin, "add", "theme.css", NULL};
	assert(run_process(add_rel_file) == RICE_OK);

	/* '.' from subdirectory adds that directory's contents */
	assert(chdir(waybar_dir) == 0);
	char *add_dot_sub[] = {rice_bin, "add", ".", NULL};
	assert(run_process(add_dot_sub) == RICE_OK);

	/* '..' relative path from subdirectory */
	char *add_parent_rel[] = {rice_bin, "add", "../nvim/init.lua", NULL};
	assert(run_process(add_parent_rel) == RICE_OK);

	/* '..' escaping HOME must still be rejected */
	char *add_escape[] = {rice_bin, "add", "../../../etc/passwd", NULL};
	assert(run_process(add_escape) != RICE_OK);

	/* Nested directory relative to HOME */
	assert(chdir(home) == 0);
	char *add_nested[] = {rice_bin, "add", "a/b/c/deep.conf", NULL};
	assert(run_process(add_nested) == RICE_OK);

	/* Path with spaces */
	char *add_space[] = {rice_bin, "add", "dir with spaces/my file.txt", NULL};
	assert(run_process(add_space) == RICE_OK);

	/* Absolute path from outside HOME */
	assert(chdir("/tmp") == 0);
	char *add_abs[] = {rice_bin, "add", bashrc, NULL};
	assert(run_process(add_abs) == RICE_OK);

	/* Verify internal Git paths remain HOME-relative */
	char *repo = path_join(home, ".rice");
	char *git_ls[] = {"git", "--git-dir", repo, "ls-files", NULL};
	char *git_out = NULL;
	assert(run_process_capture(git_ls, &git_out) == 0 && git_out);
	assert(strstr(git_out, ".bashrc\n") != NULL);
	assert(strstr(git_out, ".config/fish/theme.css\n") != NULL);
	assert(strstr(git_out, ".config/waybar/config\n") != NULL);
	assert(strstr(git_out, ".config/waybar/style.css\n") != NULL);
	assert(strstr(git_out, ".config/nvim/init.lua\n") != NULL);
	assert(strstr(git_out, "a/b/c/deep.conf\n") != NULL);
	assert(strstr(git_out, "dir with spaces/my file.txt\n") != NULL);
	assert(strstr(git_out, home) == NULL);
	free(git_out);

	/* rice list renders a hierarchical tree rooted at '~/' with directories first */
	char *ls_argv[] = {rice_bin, "list", NULL};
	char *ls_out = NULL;
	assert(run_process_capture(ls_argv, &ls_out) == RICE_OK && ls_out);
	const char *expected_tree =
		"~/\n"
		"├── .config\n"
		"│   ├── fish\n"
		"│   │   └── theme.css\n"
		"│   ├── nvim\n"
		"│   │   └── init.lua\n"
		"│   └── waybar\n"
		"│       ├── config\n"
		"│       └── style.css\n"
		"├── a\n"
		"│   └── b\n"
		"│       └── c\n"
		"│           └── deep.conf\n"
		"├── dir with spaces\n"
		"│   └── my file.txt\n"
		"└── .bashrc\n";
	assert(strcmp(ls_out, expected_tree) == 0);
	free(ls_out);

	assert(chdir(old_cwd) == 0);
	free(repo);
	free(space_file);
	free(nested_file);
	free(nvim_init);
	free(waybar_style);
	free(waybar_cfg);
	free(fish_theme);
	free(space_dir);
	free(nested_dir);
	free(nvim_dir);
	free(waybar_dir);
	free(fish_dir);
	free(bashrc);
	free(rice_bin);
	rm_rf_test(home);
}

static void test_remove_absent_file(void)
{
	char rem_tmpl[] = "/tmp/rice-rm-abs-rem-XXXXXX";
	char seed_tmpl[] = "/tmp/rice-rm-abs-seed-XXXXXX";
	char h_tmpl[] = "/tmp/rice-rm-abs-home-XXXXXX";
	char *rem_dir = mkdtemp(rem_tmpl);
	char *seed_dir = mkdtemp(seed_tmpl);
	char *h_dir = mkdtemp(h_tmpl);
	assert(rem_dir && seed_dir && h_dir);

	char *mk_rem[] = {"git", "init", "--bare", rem_dir, NULL};
	assert(run_process(mk_rem) == 0);
	char *cfg_flt[] = {"git", "--git-dir", rem_dir, "config", "uploadpack.allowFilter", "true", NULL};
	assert(run_process(cfg_flt) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'key=val\\n' > '%s/.rice.ini' && "
	         "printf 'export A=1\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .rice.ini .bashrc && git -C '%s' commit -m seed && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         seed_dir, seed_dir, seed_dir, seed_dir, seed_dir,
	         seed_dir, seed_dir, seed_dir, rem_dir, rem_dir);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	assert(setenv("HOME", h_dir, 1) == 0);
	assert(run_process((char *[]){"./rice", "init", rem_dir, NULL}) == RICE_OK);

	char *rice_dir = path_join(h_dir, ".rice");
	char *rice_ini = path_join(h_dir, ".rice.ini");
	assert(file_exists(rice_ini) == 0);

	/* .rice.ini is tracked in the index (skip-worktree) before rice rm */
	char *out = NULL;
	char *ls_idx[] = {"git", "--git-dir", rice_dir, "ls-files", NULL};
	assert(run_process_capture(ls_idx, &out) == 0 && out &&
	       strstr(out, ".rice.ini") != NULL && strstr(out, ".bashrc") != NULL);
	free(out);
	out = NULL;

	/* rice rm on absent file removes it from index without creating it on disk */
	assert(run_process((char *[]){"./rice", "rm", rice_ini, NULL}) == RICE_OK);
	assert(file_exists(rice_ini) == 0);

	assert(run_process_capture(ls_idx, &out) == 0 && out &&
	       strstr(out, ".rice.ini") == NULL && strstr(out, ".bashrc") != NULL);
	free(out);
	out = NULL;

	assert(run_process_capture((char *[]){"./rice", "ls", NULL}, &out) == RICE_OK && out &&
	       strstr(out, ".rice.ini") == NULL && strstr(out, ".bashrc") != NULL);
	free(out);

	free(rice_ini);
	free(rice_dir);
	rm_rf_test(rem_dir);
	rm_rf_test(seed_dir);
	rm_rf_test(h_dir);
}

static void test_add_nested_git_dir(void)
{
	char tmpl[] = "/tmp/rice-nestedgit-XXXXXX";
	char *home = mkdtemp(tmpl);
	assert(home != NULL);
	assert(setenv("HOME", home, 1) == 0);

	char *init_av[] = {"./rice", "init", NULL};
	assert(run_process(init_av) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char *nvim_dir = path_join(home, ".config/nvim");
	char *nvim_git = path_join(nvim_dir, ".git");
	char *nvim_lua = path_join(nvim_dir, "lua");
	assert(mkdir_p(nvim_git) == 0);
	assert(mkdir_p(nvim_lua) == 0);

	char *git_head = path_join(nvim_git, "HEAD");
	char *gitignore = path_join(nvim_dir, ".gitignore");
	char *init_lua = path_join(nvim_dir, "init.lua");
	char *plug_lua = path_join(nvim_lua, "plugins.lua");
	char *ignored_lua = path_join(nvim_dir, "ignored.lua");
	write_text(git_head, "ref: refs/heads/main\n");
	write_text(gitignore, "ignored.lua\n");
	write_text(init_lua, "-- init\n");
	write_text(plug_lua, "-- plugins\n");
	write_text(ignored_lua, "-- local\n");

	char *add_av[] = {"./rice", "add", nvim_dir, NULL};
	assert(run_process(add_av) == RICE_OK);

	char *ls_out = NULL;
	char *ls_av[] = {"git", "--git-dir", rice_dir, "--work-tree", home,
	                 "ls-files", "--full-name", NULL};
	assert(run_process_capture(ls_av, &ls_out) == 0 && ls_out != NULL);
	assert(strstr(ls_out, ".config/nvim/init.lua") != NULL);
	assert(strstr(ls_out, ".config/nvim/lua/plugins.lua") != NULL);
	assert(strstr(ls_out, ".config/nvim/ignored.lua") != NULL);
	assert(strstr(ls_out, ".git") == NULL);
	free(ls_out);

	/* Local .git and .gitignore on disk must remain untouched */
	assert(file_exists(git_head) == 1);
	assert(file_exists(gitignore) == 1);

	/* Also verify replacing a pre-existing 160000 gitlink and rice rm on a staged gitlink */
	char *dummy = path_join(home, ".dummy");
	write_text(dummy, "x\n");
	char *cfg_u[] = {"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_u) == 0);
	assert(run_process(cfg_e) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "reset", "-q", NULL}) == 0);
	assert(run_process((char *[]){"./rice", "add", dummy, NULL}) == RICE_OK);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-q", "-m", "seed", NULL}) == 0);

	/* Make nvim_dir a real git repo and force-stage it as a 160000 gitlink */
	assert(run_process((char *[]){"git", "-C", nvim_dir, "init", "-q", NULL}) == 0);
	assert(run_process((char *[]){"git", "-C", nvim_dir, "add", "init.lua", NULL}) == 0);
	assert(run_process((char *[]){"git", "-C", nvim_dir, "-c", "user.name=T", "-c", "user.email=t@e", "commit", "-q", "-m", "sub", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "add", "--", ".config/nvim", NULL}) == 0);

	/* rice rm must untrack the staged gitlink without failing */
	assert(run_process((char *[]){"./rice", "rm", nvim_dir, NULL}) == RICE_OK);

	/* Re-stage as 160000 gitlink, then rice add must replace it with non-git files */
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "add", "--", ".config/nvim", NULL}) == 0);
	assert(run_process(add_av) == RICE_OK);
	ls_out = NULL;
	assert(run_process_capture(ls_av, &ls_out) == 0 && ls_out != NULL);
	assert(strstr(ls_out, ".config/nvim/init.lua") != NULL);
	assert(strstr(ls_out, ".config/nvim/lua/plugins.lua") != NULL);
	free(ls_out);
	free(dummy);

	free(ignored_lua);
	free(plug_lua);
	free(init_lua);
	free(gitignore);
	free(git_head);
	free(nvim_lua);
	free(nvim_git);
	free(nvim_dir);
	free(rice_dir);
	rm_rf_test(home);
}

static void test_discard(void)
{
	char tmpl[] = "/tmp/rice-discard-XXXXXX";
	char *home = mkdtemp(tmpl);
	assert(home != NULL);
	assert(setenv("HOME", home, 1) == 0);

	char *init_av[] = {"./rice", "init", NULL};
	assert(run_process(init_av) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char *cfg_user[] = {"git", "--git-dir", rice_dir, "config", "user.name", "Tester", NULL};
	char *cfg_mail[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e.com", NULL};
	assert(run_process(cfg_user) == 0);
	assert(run_process(cfg_mail) == 0);

	/* 1. Discard newly added file before any commit (unborn HEAD) */
	char *pre = path_join(home, ".prerc");
	write_text(pre, "pre\n");
	char *add_pre[] = {"./rice", "add", pre, NULL};
	assert(run_process(add_pre) == RICE_OK);
	char *dis_pre[] = {"./rice", "dis", pre, NULL};
	assert(run_process(dis_pre) == RICE_OK);
	assert(file_exists(pre) == 1);

	char *st_out = NULL;
	char *st_av[] = {"./rice", "st", NULL};
	assert(run_process_capture(st_av, &st_out) == 0 && st_out != NULL);
	assert(strstr(st_out, "Clean working tree") != NULL);
	free(st_out);

	/* 2. Commit initial files */
	char *bashrc = path_join(home, ".bashrc");
	char *dir = path_join(home, ".mydir");
	char *f_a = path_join(dir, "a.conf");
	char *f_b = path_join(dir, "b.conf");
	assert(mkdir_p(dir) == 0);
	write_text(bashrc, "v1\n");
	write_text(f_a, "a1\n");
	write_text(f_b, "b1\n");

	char *add_init[] = {"./rice", "add", bashrc, dir, NULL};
	assert(run_process(add_init) == RICE_OK);
	char *ci_av[] = {"git", "--git-dir", rice_dir, "--work-tree", home,
	                 "commit", "-m", "init", NULL};
	assert(run_process(ci_av) == 0);

	/* Modify .bashrc (unstaged), modify+stage a.conf, stage rm b.conf, add new c.conf */
	write_text(bashrc, "v2\n");
	write_text(f_a, "a2\n");
	char *add_a[] = {"./rice", "add", f_a, NULL};
	assert(run_process(add_a) == RICE_OK);
	char *rm_b[] = {"./rice", "rm", f_b, NULL};
	assert(run_process(rm_b) == RICE_OK);
	char *f_c = path_join(dir, "c.conf");
	write_text(f_c, "c1\n");
	char *add_c[] = {"./rice", "add", f_c, NULL};
	assert(run_process(add_c) == RICE_OK);

	/* Discard .bashrc and .mydir */
	char *dis_av[] = {"./rice", "discard", bashrc, dir, NULL};
	assert(run_process(dis_av) == RICE_OK);

	/* Status must be clean */
	assert(run_process_capture(st_av, &st_out) == 0 && st_out != NULL);
	assert(strstr(st_out, "Clean working tree") != NULL);
	free(st_out);

	/* Local files must remain intact with their local edits */
	FILE *fp = fopen(bashrc, "r");
	assert(fp != NULL);
	char buf[32] = {0};
	assert(fgets(buf, sizeof(buf), fp) != NULL);
	fclose(fp);
	assert(strcmp(buf, "v2\n") == 0);
	assert(file_exists(f_a) == 1);
	assert(file_exists(f_b) == 1);
	assert(file_exists(f_c) == 1);

	/* Re-adding .bashrc adopts and stages local changes again */
	char *readd[] = {"./rice", "add", bashrc, NULL};
	assert(run_process(readd) == RICE_OK);
	assert(run_process_capture(st_av, &st_out) == 0 && st_out != NULL);
	assert(strstr(st_out, ".bashrc") != NULL);
	free(st_out);

	/* Discarding an untracked path fails */
	char *untracked = path_join(home, ".nope");
	write_text(untracked, "x\n");
	char *dis_nope[] = {"./rice", "dis", untracked, NULL};
	assert(run_process(dis_nope) != RICE_OK);

	free(untracked);
	free(f_c);
	free(f_b);
	free(f_a);
	free(dir);
	free(bashrc);
	free(pre);
	free(rice_dir);
	rm_rf_test(home);
}

int main(void)
{
	assert(freopen("/dev/null", "r", stdin) != NULL);
	char tmpl[] = "/tmp/rice-p2-XXXXXX";
	char *fake_home = mkdtemp(tmpl);
	assert(fake_home != NULL);
	assert(setenv("HOME", fake_home, 1) == 0);

	/* Ensure git has identity configured locally or via env for later ops */
	char *out = NULL;
	char *init_argv[] = {"./rice", "init", NULL};
	assert(run_process(init_argv) == RICE_OK);

	/* List on empty repo prints clear message */
	char *empty_ls[] = {"./rice", "list", NULL};
	assert(run_process_capture(empty_ls, &out) == RICE_OK);
	assert(out && strstr(out, "No tracked dotfiles.") != NULL);
	free(out);

	/* Re-init without --force in non-TTY must be rejected */
	char *nontty_init[] = {"sh", "-c", "./rice init </dev/null", NULL};
	assert(run_process(nontty_init) != RICE_OK);

	/* Create dotfiles and an untracked file */
	char *bashrc = path_join(fake_home, ".bashrc");
	char *envfile = path_join(fake_home, ".env");
	char *untracked = path_join(fake_home, "notes.txt");
	write_text(bashrc, "export PATH=$HOME/.local/bin:$PATH\n");
	write_text(envfile, "SECRET=123\n");
	write_text(untracked, "hello\n");

	/* Reject outside HOME, HOME itself, and .rice */
	char *bad_outside[] = {"./rice", "add", "/etc/passwd", NULL};
	assert(run_process(bad_outside) == RICE_ERR_ARGS);

	char *bad_home[] = {"./rice", "add", fake_home, NULL};
	assert(run_process(bad_home) == RICE_ERR_ARGS);

	char *rice_dir = path_join(fake_home, ".rice");
	char *bad_repo[] = {"./rice", "add", rice_dir, NULL};
	assert(run_process(bad_repo) == RICE_ERR_ARGS);
	free(rice_dir);

	/* Add .bashrc and .env via alias 'a' */
	char *add_argv[] = {"./rice", "a", bashrc, envfile, NULL};
	assert(run_process(add_argv) == RICE_OK);

	/* List tracked files via alias 'ls' */
	char *ls_argv[] = {"./rice", "ls", NULL};
	assert(run_process_capture(ls_argv, &out) == RICE_OK);
	assert(out && strstr(out, ".bashrc") && strstr(out, ".env"));
	free(out);

	/* Status hides untracked files */
	char *st_argv[] = {"./rice", "st", NULL};
	assert(run_process_capture(st_argv, &out) == RICE_OK);
	assert(out && strstr(out, "notes.txt") == NULL);
	free(out);

	/* Modify .bashrc and verify diff */
	write_text(bashrc, "export PATH=$HOME/.local/bin:$PATH\n# edited\n");
	char *diff_argv[] = {"./rice", "d", bashrc, NULL};
	assert(run_process_capture(diff_argv, &out) == RICE_OK);
	assert(out && strstr(out, "# edited") != NULL);
	free(out);

	/* Remove .env from index while keeping file on disk */
	char *rm_argv[] = {"./rice", "rm", envfile, NULL};
	assert(run_process(rm_argv) == RICE_OK);
	assert(file_exists(envfile) == 1);

	assert(run_process_capture(ls_argv, &out) == RICE_OK);
	assert(out && strstr(out, ".env") == NULL && strstr(out, ".bashrc") != NULL);
	free(out);

	free(bashrc);
	free(envfile);
	free(untracked);
	rm_rf_test(fake_home);

	/* Test rice init <remote> against a populated bare remote */
	char rem_tmpl[] = "/tmp/rice-p2-rem-XXXXXX";
	char seed_tmpl[] = "/tmp/rice-p2-seed-XXXXXX";
	char h2_tmpl[] = "/tmp/rice-p2-h2-XXXXXX";
	char *rem_dir = mkdtemp(rem_tmpl);
	char *seed_dir = mkdtemp(seed_tmpl);
	char *h2_dir = mkdtemp(h2_tmpl);
	assert(rem_dir && seed_dir && h2_dir);

	char *mk_rem[] = {"git", "init", "--bare", rem_dir, NULL};
	assert(run_process(mk_rem) == 0);
	char *allow_flt[] = {"git", "--git-dir", rem_dir, "config", "uploadpack.allowFilter", "true", NULL};
	char *allow_any[] = {"git", "--git-dir", rem_dir, "config", "uploadpack.allowAnySHA1InWant", "true", NULL};
	assert(run_process(allow_flt) == 0 && run_process(allow_any) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'remote-file\\n' > '%s/.remote_only' && "
	         "git -C '%s' add .remote_only && git -C '%s' commit -m seed && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git -C '%s' checkout -b extra-branch && "
	         "printf 'extra-branch\\n' > '%s/.extra_br' && "
	         "git -C '%s' add .extra_br && git -C '%s' commit -m extra && "
	         "git -C '%s' push '%s' HEAD:extra-branch && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         seed_dir, seed_dir, seed_dir, seed_dir, seed_dir, seed_dir, seed_dir, rem_dir,
	         seed_dir, seed_dir, seed_dir, seed_dir, seed_dir, rem_dir, rem_dir);
	char *seed_sh[] = {"sh", "-c", cmd, NULL};
	assert(run_process(seed_sh) == 0);

	/* Test shorthand URL normalization (github.com/user/repo -> https://github.com/user/repo.git) */
	assert(setenv("GIT_CONFIG_COUNT", "1", 1) == 0);
	char key0[256];
	snprintf(key0, sizeof(key0), "url.%s.insteadOf", rem_dir);
	assert(setenv("GIT_CONFIG_KEY_0", key0, 1) == 0);
	assert(setenv("GIT_CONFIG_VALUE_0", "https://github.com/testuser/dots.git", 1) == 0);

	assert(setenv("HOME", h2_dir, 1) == 0);
	char *init_rem[] = {"./rice", "init", "github.com/testuser/dots", NULL};
	assert(run_process(init_rem) == RICE_OK);

	/* Remote files must NOT appear in HOME after init */
	char *remote_only = path_join(h2_dir, ".remote_only");
	assert(file_exists(remote_only) == 0);

	/* Verify normalized origin URL, bare config, fetch refspec, and detected default branch 'main' */
	char *rice2 = path_join(h2_dir, ".rice");
	char *cfg_url[] = {"git", "--git-dir", rice2, "config", "--get", "remote.origin.url", NULL};
	assert(run_process_capture(cfg_url, &out) == 0 && out &&
	       strstr(out, "https://github.com/testuser/dots.git") != NULL);
	free(out);

	char *cfg_bare[] = {"git", "--git-dir", rice2, "config", "--get", "core.bare", NULL};
	assert(run_process_capture(cfg_bare, &out) == 0 && out && strstr(out, "true") != NULL);
	free(out);

	char *cfg_fetch[] = {"git", "--git-dir", rice2, "config", "--get", "remote.origin.fetch", NULL};
	assert(run_process_capture(cfg_fetch, &out) == 0 && out &&
	       strstr(out, "+refs/heads/main:refs/remotes/origin/main") != NULL);
	free(out);

	char *cfg_prom[] = {"git", "--git-dir", rice2, "config", "--get", "remote.origin.promisor", NULL};
	assert(run_process_capture(cfg_prom, &out) == 0 && out && strstr(out, "true") != NULL);
	free(out);

	char *cfg_pfilt[] = {"git", "--git-dir", rice2, "config", "--get", "remote.origin.partialclonefilter", NULL};
	assert(run_process_capture(cfg_pfilt, &out) == 0 && out && strstr(out, "blob:none") != NULL);
	free(out);

	/* Verify NO file blobs were downloaded during init */
	char *rev_miss[] = {"git", "--git-dir", rice2, "rev-list", "--objects", "--all", "--missing=print", NULL};
	assert(run_process_capture(rev_miss, &out) == 0 && out && strchr(out, '?') != NULL);
	free(out);

	/* Verify ONLY default branch 'main' was fetched (not 'extra-branch') */
	char *ref_main[] = {"git", "--git-dir", rice2, "show-ref", "--verify", "--quiet", "refs/remotes/origin/main", NULL};
	char *ref_extra[] = {"git", "--git-dir", rice2, "show-ref", "--verify", "--quiet", "refs/remotes/origin/extra-branch", NULL};
	assert(run_process(ref_main) == 0);
	assert(run_process(ref_extra) != 0);

	char *head_br[] = {"git", "--git-dir", rice2, "symbolic-ref", "--short", "HEAD", NULL};
	assert(run_process_capture(head_br, &out) == 0 && out && strcmp(out, "main\n") == 0);
	free(out);

	/* rice list must immediately discover committed files BEFORE rice restore, even from a subdir of HOME */
	char *sub_cwd = path_join(h2_dir, "projects/app");
	assert(mkdir_p(sub_cwd) == 0);
	char old_cwd[1024];
	assert(getcwd(old_cwd, sizeof(old_cwd)) != NULL);
	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);
	assert(chdir(sub_cwd) == 0);
	char *ls2[] = {rice_bin, "list", NULL};
	assert(run_process_capture(ls2, &out) == RICE_OK && out && strstr(out, ".remote_only") != NULL);
	free(out);
	assert(chdir(old_cwd) == 0);
	free(rice_bin);
	free(sub_cwd);

	/* Verify rice st does NOT report staged deletions right after init */
	char *st2[] = {"./rice", "st", NULL};
	assert(run_process_capture(st2, &out) == RICE_OK && out &&
	       strstr(out, "Changes to be committed") == NULL);
	free(out);

	/* Create conflicting local .remote_only: restore must preserve it and report conflict */
	write_text(remote_only, "local-conflict\n");
	char *rs_conf[] = {"./rice", "restore", NULL};
	assert(run_process(rs_conf) != RICE_OK);
	FILE *cf = fopen(remote_only, "r");
	assert(cf != NULL);
	char cbuf[64] = {0};
	assert(fgets(cbuf, sizeof(cbuf), cf) != NULL);
	fclose(cf);
	assert(strcmp(cbuf, "local-conflict\n") == 0);

	/* Remove local conflict, then restore missing .remote_only */
	assert(unlink(remote_only) == 0);
	assert(run_process(rs_conf) == RICE_OK);

	/* Tracked modification appears in rice st under Modified (1) */
	write_text(remote_only, "modified-locally\n");
	assert(run_process_capture(st2, &out) == RICE_OK && out &&
	       strstr(out, "Modified (1)") != NULL && strstr(out, "  .remote_only\n") != NULL &&
	       strstr(out, "Added (") == NULL && strstr(out, "Deleted (") == NULL);
	free(out);

	/* Untracked file is ignored by rice st; -a is rejected */
	char *untr2 = path_join(h2_dir, "untracked_note.txt");
	write_text(untr2, "hi\n");
	assert(run_process_capture(st2, &out) == RICE_OK && out &&
	       strstr(out, "untracked_note.txt") == NULL &&
	       strstr(out, "Untracked") == NULL);
	free(out);

	char *sta2[] = {"./rice", "st", "-a", NULL};
	assert(run_process(sta2) != RICE_OK);

	/* Legitimate tracked deletion (rice rm) appears under Deleted (1) */
	char *rm_ro[] = {"./rice", "rm", remote_only, NULL};
	assert(run_process(rm_ro) == RICE_OK);
	assert(run_process_capture(st2, &out) == RICE_OK && out &&
	       strstr(out, "Deleted (1)") != NULL && strstr(out, "  .remote_only\n") != NULL);
	free(out);
	free(untr2);

	/* Re-restore missing .remote_only for remaining checks */
	assert(unlink(remote_only) == 0);
	assert(run_process(rs_conf) == RICE_OK);

	FILE *rf = fopen(remote_only, "r");
	assert(rf != NULL);
	char rbuf[64] = {0};
	assert(fgets(rbuf, sizeof(rbuf), rf) != NULL);
	fclose(rf);
	assert(strcmp(rbuf, "remote-file\n") == 0);

	/* Verify add, commit, push work immediately with fetched repo without manual git commands */
	char *cfg_n2[] = {"git", "--git-dir", rice2, "config", "user.name", "T", NULL};
	char *cfg_e2[] = {"git", "--git-dir", rice2, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_n2) == 0 && run_process(cfg_e2) == 0);
	char *extra_dot = path_join(h2_dir, ".extra");
	write_text(extra_dot, "extra\n");
	char *add_extra[] = {"./rice", "add", extra_dot, NULL};
	char *push_extra[] = {"./rice", "push", NULL};
	assert(run_process(add_extra) == RICE_OK);
	assert(run_process(push_extra) == RICE_OK);
	free(extra_dot);
	free(remote_only);

	/* Re-init with another URL without --force in non-TTY must fail and preserve original remote */
	char *reinit[] = {"sh", "-c", "./rice init https://example.com/other.git </dev/null", NULL};
	assert(run_process(reinit) != RICE_OK);
	assert(run_process_capture(cfg_url, &out) == 0 && out &&
	       strstr(out, "https://github.com/testuser/dots.git") != NULL);
	free(out);

	unsetenv("GIT_CONFIG_COUNT");
	unsetenv("GIT_CONFIG_KEY_0");
	unsetenv("GIT_CONFIG_VALUE_0");

	free(rice2);
	rm_rf_test(rem_dir);
	rm_rf_test(seed_dir);
	rm_rf_test(h2_dir);

	/* Test server without partial-clone filtering fails gracefully without full clone fallback */
	char noflt_rem_tmpl[] = "/tmp/rice-p2-noflt-rem-XXXXXX";
	char noflt_src_tmpl[] = "/tmp/rice-p2-noflt-src-XXXXXX";
	char noflt_h_tmpl[] = "/tmp/rice-p2-noflt-h-XXXXXX";
	char *noflt_rem = mkdtemp(noflt_rem_tmpl);
	char *noflt_src = mkdtemp(noflt_src_tmpl);
	char *noflt_h = mkdtemp(noflt_h_tmpl);
	assert(noflt_rem && noflt_src && noflt_h);

	char *mk_nf[] = {"git", "init", "--bare", noflt_rem, NULL};
	assert(run_process(mk_nf) == 0);
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'x\\n' > '%s/x' && git -C '%s' add x && git -C '%s' commit -m x && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         noflt_src, noflt_src, noflt_src, noflt_src, noflt_src, noflt_src,
	         noflt_src, noflt_rem, noflt_rem);
	char *nf_sh[] = {"sh", "-c", cmd, NULL};
	assert(run_process(nf_sh) == 0);

	assert(setenv("HOME", noflt_h, 1) == 0);
	char *init_nf[] = {"./rice", "init", noflt_rem, NULL};
	assert(run_process(init_nf) == RICE_ERR_SOURCE);
	char *nf_rice = path_join(noflt_h, ".rice");
	assert(file_exists(nf_rice) == 0);
	free(nf_rice);
	rm_rf_test(noflt_rem);
	rm_rf_test(noflt_src);
	rm_rf_test(noflt_h);

	test_init_reinit();
	test_branches_switch_and_status();
	test_metadata_only_switch();
	test_path_handling_and_list();
	test_remove_absent_file();
	test_add_nested_git_dir();
	test_discard();

	printf("test_repo: all tests passed\n");
	return 0;
}
