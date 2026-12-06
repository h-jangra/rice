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

static void rm_rf_test(const char *path)
{
	char *argv[] = {"rm", "-rf", (char *)path, NULL};
	assert(run_process(argv) == 0);
}

static void test_metadata_only_pull(void)
{
	char tmpl[] = "/tmp/rice-pull-meta-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *peer = path_join(root, "peer");
	char *home = path_join(root, "home");
	assert(mkdir_p(peer) == 0 && mkdir_p(home) == 0);

	char *mk_rem[] = {"git", "init", "--bare", rem, NULL};
	assert(run_process(mk_rem) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);

	/* Seed remote with .bashrc = v1 */
	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && "
	         "git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "printf 'v1\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && git -C '%s' commit -m v1 && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' config uploadpack.allowFilter true && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         peer, peer, peer, peer, peer, peer, peer, rem, rem, rem);
	char *sh_seed[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_seed) == 0);

	assert(setenv("HOME", home, 1) == 0);
	char *init_argv[] = {"./rice", "init", rem, NULL};
	assert(run_process(init_argv) == RICE_OK);
	char *rs_argv[] = {"./rice", "restore", NULL};
	assert(run_process(rs_argv) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	char *cfg_n[] = {"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_n) == 0 && run_process(cfg_e) == 0);

	/* 1. Fast-forward pull must NOT overwrite $HOME/.bashrc or create $HOME/.remote_new */
	snprintf(cmd, sizeof(cmd),
	         "printf 'v2-remote\\n' > '%s/.bashrc' && "
	         "printf 'remote-new\\n' > '%s/.remote_new' && "
	         "git -C '%s' add .bashrc .remote_new && "
	         "git -C '%s' commit -m v2 && "
	         "git -C '%s' push '%s' HEAD:main",
	         peer, peer, peer, peer, peer, rem);
	char *sh_ff[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_ff) == 0);

	char *pull_argv[] = {"./rice", "pull", NULL};
	assert(run_process(pull_argv) == RICE_OK);

	/* Verify $HOME/.bashrc is still v1 and .remote_new does not exist in $HOME */
	char *bashrc = path_join(home, ".bashrc");
	char *rem_new = path_join(home, ".remote_new");
	FILE *f = fopen(bashrc, "r");
	assert(f != NULL);
	char buf[64] = {0};
	assert(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);
	assert(strcmp(buf, "v1\n") == 0);
	assert(file_exists(rem_new) == 0);

	/* Verify HEAD and index advanced to origin/main */
	char *idx_chk[] = {"git", "--git-dir", rice_dir, "diff-index", "--cached", "--quiet", "origin/main", NULL};
	assert(run_process(idx_chk) == 0);

	/* 2. Diverged clean merge preserves local commit and does not touch $HOME */
	assert(unlink(bashrc) == 0);
	assert(run_process(rs_argv) == RICE_OK); /* sync $HOME to v2 so working tree is clean */
	char *loc_only = path_join(home, ".local_only");
	write_text(loc_only, "local\n");
	char *add_loc[] = {"./rice", "add", loc_only, NULL};
	assert(run_process(add_loc) == RICE_OK);
	char *ci_loc[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "local-commit", NULL};
	assert(run_process(ci_loc) == 0);

	snprintf(cmd, sizeof(cmd),
	         "printf 'other-remote\\n' > '%s/.other_remote' && "
	         "git -C '%s' add .other_remote && "
	         "git -C '%s' commit -m other && "
	         "git -C '%s' push '%s' HEAD:main",
	         peer, peer, peer, peer, rem);
	char *sh_div[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_div) == 0);

	assert(run_process(pull_argv) == RICE_OK);
	char *other_rem = path_join(home, ".other_remote");
	assert(file_exists(other_rem) == 0); /* Not written to $HOME */

	/* Both local-commit and other are in HEAD history */
	char *log_out = NULL;
	char *log_argv[] = {"git", "--git-dir", rice_dir, "log", "--oneline", NULL};
	assert(run_process_capture(log_argv, &log_out) == 0 && log_out);
	assert(strstr(log_out, "local-commit") != NULL && strstr(log_out, "other") != NULL);
	free(log_out);

	/* 3. Merge conflict fails cleanly without touching HEAD or $HOME */
	write_text(bashrc, "local-conflict\n");
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "add", "-u", NULL}) == 0);
	char *ci_conf[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "local-conf", NULL};
	assert(run_process(ci_conf) == 0);

	snprintf(cmd, sizeof(cmd),
	         "printf 'remote-conflict\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && "
	         "git -C '%s' commit -m rem-conf && "
	         "git -C '%s' push '%s' HEAD:main",
	         peer, peer, peer, peer, rem);
	char *sh_conf[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_conf) == 0);

	char *out = NULL, *err = NULL;
	assert(run_process_io(pull_argv, &out, &err) == RICE_ERR_GENERAL);
	assert(err && strstr(err, "merge conflict") != NULL);
	free(out);
	free(err);

	f = fopen(bashrc, "r");
	assert(f != NULL);
	memset(buf, 0, sizeof(buf));
	assert(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);
	assert(strcmp(buf, "local-conflict\n") == 0);

	free(other_rem);
	free(loc_only);
	free(rem_new);
	free(bashrc);
	free(rice_dir);
	free(home);
	free(peer);
	free(rem);
	rm_rf_test(root);
}


static void test_two_machine_per_machine_tracking(void)
{
	char tmpl[] = "/tmp/rice-2pc-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *home_a = path_join(root, "home_a");
	char *home_b = path_join(root, "home_b");
	assert(mkdir_p(home_a) == 0 && mkdir_p(home_b) == 0);

	char *mk_rem[] = {"git", "init", "--bare", rem, NULL};
	assert(run_process(mk_rem) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);
	char *flt[] = {"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL};
	assert(run_process(flt) == 0);

	/* Machine A initializes, adds 3 files, commits, and pushes */
	assert(setenv("HOME", home_a, 1) == 0);
	char *init_a[] = {"./rice", "init", NULL};
	assert(run_process(init_a) == RICE_OK);
	char *rice_a = path_join(home_a, ".rice");
	char *cfg_an[] = {"git", "--git-dir", rice_a, "config", "user.name", "A", NULL};
	char *cfg_ae[] = {"git", "--git-dir", rice_a, "config", "user.email", "a@e", NULL};
	char *add_rem_a[] = {"git", "--git-dir", rice_a, "remote", "add", "origin", rem, NULL};
	assert(run_process(cfg_an) == 0 && run_process(cfg_ae) == 0 && run_process(add_rem_a) == 0);

	char *a_bash = path_join(home_a, ".bashrc");
	char *a_zsh = path_join(home_a, ".zshrc");
	char *a_nvim_dir = path_join(home_a, ".config/nvim");
	char *a_nvim = path_join(home_a, ".config/nvim/init.lua");
	assert(mkdir_p(a_nvim_dir) == 0);
	write_text(a_bash, "a-bash-v1\n");
	write_text(a_zsh, "a-zsh-v1\n");
	write_text(a_nvim, "a-nvim-v1\n");

	char *add_a[] = {"./rice", "add", a_bash, a_zsh, a_nvim, NULL};
	char *push_a[] = {"./rice", "push", NULL};
	assert(run_process(add_a) == RICE_OK);
	assert(run_process(push_a) == RICE_OK);

	/* Machine B initializes same remote with different .zshrc, unrelated file, and missing .bashrc/nvim */
	assert(setenv("HOME", home_b, 1) == 0);
	char *b_zsh = path_join(home_b, ".zshrc");
	char *b_unrel = path_join(home_b, ".local_untracked");
	char *b_bash = path_join(home_b, ".bashrc");
	char *b_nvim = path_join(home_b, ".config/nvim/init.lua");
	write_text(b_zsh, "b-zsh-local\n");
	write_text(b_unrel, "keep-me\n");

	char *init_b[] = {"./rice", "init", rem, NULL};
	assert(run_process(init_b) == RICE_OK);
	char *rice_b = path_join(home_b, ".rice");
	char *cfg_bn[] = {"git", "--git-dir", rice_b, "config", "user.name", "B", NULL};
	char *cfg_be[] = {"git", "--git-dir", rice_b, "config", "user.email", "b@e", NULL};
	assert(run_process(cfg_bn) == 0 && run_process(cfg_be) == 0);

	/* Machine B initial status must report 0 tracked changes (inherited files inactive) */
	char *st_out = NULL;
	char *st_argv[] = {"./rice", "status", NULL};
	assert(run_process_capture(st_argv, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, "Clean working tree") != NULL &&
	       strstr(st_out, "Summary") == NULL &&
	       strstr(st_out, "Untracked") == NULL);
	assert(strstr(st_out, ".bashrc") == NULL && strstr(st_out, ".zshrc") == NULL &&
	       strstr(st_out, "init.lua") == NULL);
	free(st_out);

	/* Machine B explicitly adopts .zshrc and modifies it */
	char *add_b_zsh[] = {"./rice", "add", b_zsh, NULL};
	assert(run_process(add_b_zsh) == RICE_OK);
	write_text(b_zsh, "b-zsh-v2\n");

	/* Machine B adds .config/nvim containing a new file while inherited init.lua is absent */
	char *b_nvim_dir = path_join(home_b, ".config/nvim");
	char *b_nvim_plug = path_join(home_b, ".config/nvim/plugins.lua");
	assert(mkdir_p(b_nvim_dir) == 0);
	write_text(b_nvim_plug, "plug\n");
	char *add_b_nvim[] = {"./rice", "add", b_nvim_dir, NULL};
	assert(run_process(add_b_nvim) == RICE_OK);

	assert(run_process_capture(st_argv, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, "Modified (1)") != NULL && strstr(st_out, "  .zshrc\n") != NULL);
	assert(strstr(st_out, "Added (1)") != NULL && strstr(st_out, "  .config/nvim/plugins.lua\n") != NULL);
	assert(strstr(st_out, ".bashrc") == NULL && strstr(st_out, "init.lua") == NULL &&
	       strstr(st_out, "Deleted (") == NULL && strstr(st_out, "Summary") == NULL);
	free(st_out);
	free(b_nvim_plug);
	free(b_nvim_dir);

	/* Machine B commits and pushes; Machine A's other files must remain intact */
	char *push_b[] = {"./rice", "push", NULL};
	assert(run_process(push_b) == RICE_OK);

	assert(setenv("HOME", home_a, 1) == 0);
	char *pull_a[] = {"./rice", "pull", NULL};
	assert(run_process(pull_a) == RICE_OK);
	char *ls_out = NULL;
	char *ls_argv[] = {"./rice", "list", NULL};
	assert(run_process_capture(ls_argv, &ls_out) == RICE_OK && ls_out);
	assert(strstr(ls_out, ".bashrc") != NULL && strstr(ls_out, ".zshrc") != NULL &&
	       strstr(ls_out, "│   └── nvim\n│       ├── init.lua\n│       └── plugins.lua\n") != NULL);
	free(ls_out);

	/* Machine A updates .bashrc and pushes */
	write_text(a_bash, "a-bash-v2\n");
	assert(run_process(push_a) == RICE_OK);

	/* Machine B pulls and explicitly restores .bashrc without adopting init.lua */
	assert(setenv("HOME", home_b, 1) == 0);
	char *pull_b[] = {"./rice", "pull", NULL};
	assert(run_process(pull_b) == RICE_OK);
	assert(file_exists(b_bash) == 0);

	char *inst_bash[] = {"./rice", "i", ".bashrc", NULL};
	assert(run_process(inst_bash) == RICE_OK);
	assert(file_exists(b_nvim) == 0);

	FILE *fb = fopen(b_bash, "r");
	assert(fb != NULL);
	char buf[64] = {0};
	assert(fgets(buf, sizeof(buf), fb) != NULL);
	fclose(fb);
	assert(strcmp(buf, "a-bash-v2\n") == 0);

	/* Unrelated local file on Machine B remains untouched */
	FILE *fu = fopen(b_unrel, "r");
	assert(fu != NULL);
	memset(buf, 0, sizeof(buf));
	assert(fgets(buf, sizeof(buf), fu) != NULL);
	fclose(fu);
	assert(strcmp(buf, "keep-me\n") == 0);

	/* Machine B updates shared .bashrc and pushes; Machine A pulls and restores it */
	write_text(b_bash, "b-bash-v3\n");
	assert(run_process(push_b) == RICE_OK);

	assert(setenv("HOME", home_a, 1) == 0);
	assert(run_process(pull_a) == RICE_OK);
	/* Machine A's existing .bashrc is preserved on conflict; removing it allows restore */
	char *rs_a[] = {"./rice", "restore", NULL};
	assert(run_process(rs_a) != RICE_OK);
	FILE *fa_chk = fopen(a_bash, "r");
	assert(fa_chk != NULL);
	memset(buf, 0, sizeof(buf));
	assert(fgets(buf, sizeof(buf), fa_chk) != NULL);
	fclose(fa_chk);
	assert(strcmp(buf, "a-bash-v2\n") == 0);

	assert(unlink(a_bash) == 0);
	char *inst_a_bash[] = {"./rice", "i", ".bashrc", NULL};
	assert(run_process(inst_a_bash) == RICE_OK);

	FILE *fa = fopen(a_bash, "r");
	assert(fa != NULL);
	memset(buf, 0, sizeof(buf));
	assert(fgets(buf, sizeof(buf), fa) != NULL);
	fclose(fa);
	assert(strcmp(buf, "b-bash-v3\n") == 0);

	free(rice_b);
	free(b_nvim);
	free(b_bash);
	free(b_unrel);
	free(b_zsh);
	free(a_nvim);
	free(a_nvim_dir);
	free(a_zsh);
	free(a_bash);
	free(rice_a);
	free(home_b);
	free(home_a);
	free(rem);
	rm_rf_test(root);
}

static void test_legacy_migration_and_nondestructive_sync(void)
{
	char tmpl[] = "/tmp/rice-mig-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *peer = path_join(root, "peer");
	char *home = path_join(root, "home");
	assert(mkdir_p(peer) == 0 && mkdir_p(home) == 0);

	char *mk_rem[] = {"git", "init", "--bare", rem, NULL};
	assert(run_process(mk_rem) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);
	char *flt[] = {"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL};
	assert(run_process(flt) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && "
	         "git -C '%s' config user.name P && "
	         "git -C '%s' config user.email p@e && "
	         "printf 'rem-miss\\n' > '%s/.inherited_missing' && "
	         "printf 'rem-diff\\n' > '%s/.inherited_diff' && "
	         "printf 'rem-old\\n' > '%s/.old_remote' && "
	         "git -C '%s' add . && git -C '%s' commit -m seed && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         peer, peer, peer, peer, peer, peer, peer, peer, peer, rem, rem);
	char *sh_seed[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_seed) == 0);

	/* Simulate a legacy repository: bare repo + read-tree HEAD without skip-worktree or adoptionVersion */
	char *rice_dir = path_join(home, ".rice");
	snprintf(cmd, sizeof(cmd),
	         "git init --bare '%s' && "
	         "git --git-dir='%s' config core.worktree '%s' && "
	         "git --git-dir='%s' config status.showUntrackedFiles no && "
	         "git --git-dir='%s' config user.name L && "
	         "git --git-dir='%s' config user.email l@e && "
	         "git --git-dir='%s' remote add origin '%s' && "
	         "git --git-dir='%s' fetch origin +refs/heads/main:refs/remotes/origin/main && "
	         "git --git-dir='%s' branch -f main refs/remotes/origin/main && "
	         "git --git-dir='%s' branch --set-upstream-to=origin/main main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main && "
	         "git --git-dir='%s' --work-tree='%s' read-tree HEAD",
	         rice_dir, rice_dir, home, rice_dir, rice_dir, rice_dir, rice_dir,
	         rem, rice_dir, rice_dir, rice_dir, rice_dir, rice_dir, home);
	char *sh_leg[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_leg) == 0);

	/* Local HOME has a differing .inherited_diff, an .old_remote file, and a genuinely staged .local_staged */
	char *inh_diff = path_join(home, ".inherited_diff");
	char *old_rem = path_join(home, ".old_remote");
	char *loc_staged = path_join(home, ".local_staged");
	write_text(inh_diff, "local-diff\n");
	write_text(old_rem, "keep-local-old\n");
	write_text(loc_staged, "staged-v1\n");

	char *git_add_staged[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "add", "--", loc_staged, NULL};
	assert(run_process(git_add_staged) == 0);

	assert(setenv("HOME", home, 1) == 0);

	/* First rice status triggers safe migration: preserves .local_staged, hides inherited files, leaves $HOME untouched */
	char *st_out = NULL;
	char *st_argv[] = {"./rice", "status", NULL};
	assert(run_process_capture(st_argv, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, ".local_staged") != NULL);
	assert(strstr(st_out, ".inherited_missing") == NULL &&
	       strstr(st_out, ".inherited_diff") == NULL &&
	       strstr(st_out, ".old_remote") == NULL);
	free(st_out);

	/* Verify $HOME files were untouched by migration */
	FILE *f = fopen(inh_diff, "r");
	assert(f != NULL);
	char buf[64] = {0};
	assert(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);
	assert(strcmp(buf, "local-diff\n") == 0);

	/* Commit staged change; inherited files remain intact in HEAD */
	char *ci_argv[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "local-staged", NULL};
	assert(run_process(ci_argv) == 0);

	/* Explicitly adopt .inherited_diff and commit it */
	char *add_diff[] = {"./rice", "add", inh_diff, NULL};
	assert(run_process(add_diff) == RICE_OK);
	assert(run_process_capture(st_argv, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, ".inherited_diff") != NULL);
	free(st_out);
	char *ci_diff[] = {"git", "--git-dir", rice_dir, "--work-tree", home, "commit", "-m", "adopt-diff", NULL};
	assert(run_process(ci_diff) == 0);

	/* Peer adds .new_remote, modifies .inherited_missing, deletes .old_remote, and pushes */
	snprintf(cmd, sizeof(cmd),
	         "printf 'new-rem\\n' > '%s/.new_remote' && "
	         "printf 'rem-miss-v2\\n' > '%s/.inherited_missing' && "
	         "git -C '%s' rm -q .old_remote && "
	         "git -C '%s' add .new_remote .inherited_missing && "
	         "git -C '%s' commit -m remote-changes && "
	         "git -C '%s' push '%s' HEAD:main",
	         peer, peer, peer, peer, peer, peer, rem);
	char *sh_peer[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh_peer) == 0);

	/* Local pull integrates remote changes without deleting .old_remote on disk */
	char *pull_argv[] = {"./rice", "pull", NULL};
	assert(run_process(pull_argv) == RICE_OK);
	assert(file_exists(old_rem) == 1);
	char *new_rem = path_join(home, ".new_remote");
	assert(file_exists(new_rem) == 0);

	free(new_rem);
	free(loc_staged);
	free(old_rem);
	free(inh_diff);
	free(rice_dir);
	free(home);
	free(peer);
	free(rem);
	rm_rf_test(root);
}

static void test_subdir_cwd_migration_and_status(void)
{
	char tmpl[] = "/tmp/rice-cwd-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *home_a = path_join(root, "home_a");
	char *home_b = path_join(root, "home_b");
	char *subdir_b = path_join(home_b, "Projects/rice");
	assert(mkdir_p(home_a) == 0 && mkdir_p(subdir_b) == 0);

	char *mk_rem[] = {"git", "init", "--bare", rem, NULL};
	assert(run_process(mk_rem) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);
	char *flt[] = {"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL};
	assert(run_process(flt) == 0);

	/* Machine A commits several dotfiles and pushes */
	assert(setenv("HOME", home_a, 1) == 0);
	assert(run_process((char *[]){"./rice", "init", NULL}) == RICE_OK);
	char *rice_a = path_join(home_a, ".rice");
	assert(run_process((char *[]){"git", "--git-dir", rice_a, "config", "user.name", "A", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_a, "config", "user.email", "a@e", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_a, "remote", "add", "origin", rem, NULL}) == 0);

	char *a_bash = path_join(home_a, ".bashrc");
	char *a_fish_dir = path_join(home_a, ".config/fish");
	char *a_fish = path_join(home_a, ".config/fish/config.fish");
	char *a_miss = path_join(home_a, ".missing_on_b");
	assert(mkdir_p(a_fish_dir) == 0);
	write_text(a_bash, "a-bash\n");
	write_text(a_fish, "a-fish\n");
	write_text(a_miss, "a-miss\n");
	assert(run_process((char *[]){"./rice", "add", a_bash, a_fish, a_miss, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "push", NULL}) == RICE_OK);

	/* Machine B has differing .bashrc and .config/fish/config.fish, lacks .missing_on_b, and has broken v1 state */
	char *b_bash = path_join(home_b, ".bashrc");
	char *b_fish_dir = path_join(home_b, ".config/fish");
	char *b_fish = path_join(home_b, ".config/fish/config.fish");
	char *b_untr = path_join(home_b, ".local_note");
	assert(mkdir_p(b_fish_dir) == 0);
	write_text(b_bash, "b-local-bash\n");
	write_text(b_fish, "b-local-fish\n");
	write_text(b_untr, "untracked\n");

	char *rice_b = path_join(home_b, ".rice");
	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git init --bare '%s' && "
	         "git --git-dir='%s' config core.worktree '%s' && "
	         "git --git-dir='%s' config status.showUntrackedFiles no && "
	         "git --git-dir='%s' config user.name B && "
	         "git --git-dir='%s' config user.email b@e && "
	         "git --git-dir='%s' config rice.adoptionVersion 1 && "
	         "git --git-dir='%s' remote add origin '%s' && "
	         "git --git-dir='%s' fetch origin +refs/heads/master:refs/remotes/origin/master && "
	         "git --git-dir='%s' branch -f master refs/remotes/origin/master && "
	         "git --git-dir='%s' branch --set-upstream-to=origin/master master && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/master && "
	         "git --git-dir='%s' --work-tree='%s' read-tree HEAD",
	         rice_b, rice_b, home_b, rice_b, rice_b, rice_b, rice_b,
	         rice_b, rem, rice_b, rice_b, rice_b, rice_b, rice_b, home_b);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);
	assert(setenv("HOME", home_b, 1) == 0);

	/* Run rice status from inside home_b/Projects/rice */
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' status", subdir_b, rice_bin);
	char *st_out = NULL;
	assert(run_process_capture((char *[]){"sh", "-c", cmd, NULL}, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, "Clean working tree") != NULL &&
	       strstr(st_out, "Summary") == NULL &&
	       strstr(st_out, "Untracked") == NULL);
	assert(strstr(st_out, ".bashrc") == NULL && strstr(st_out, "config.fish") == NULL);
	free(st_out);

	/* Adopt .bashrc from subdir, modify it, verify status shows '.bashrc' (not '../../.bashrc') */
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' add ../../.bashrc", subdir_b, rice_bin);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);
	write_text(b_bash, "b-edited-bash\n");
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' status", subdir_b, rice_bin);
	assert(run_process_capture((char *[]){"sh", "-c", cmd, NULL}, &st_out) == RICE_OK && st_out);
	assert(strstr(st_out, "Modified (1)") != NULL && strstr(st_out, "  .bashrc\n") != NULL);
	assert(strstr(st_out, "../../") == NULL && strstr(st_out, "config.fish") == NULL &&
	       strstr(st_out, "Deleted (") == NULL && strstr(st_out, "Summary") == NULL);
	free(st_out);

	/* Commit and push from subdir; Machine A's other files remain intact */
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' push", subdir_b, rice_bin);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);

	assert(setenv("HOME", home_a, 1) == 0);
	assert(run_process((char *[]){"./rice", "pull", NULL}) == RICE_OK);
	char *ls_out = NULL;
	assert(run_process_capture((char *[]){"./rice", "list", NULL}, &ls_out) == RICE_OK && ls_out);
	assert(strstr(ls_out, ".bashrc") != NULL &&
	       strstr(ls_out, "│   └── fish\n│       └── config.fish\n") != NULL &&
	       strstr(ls_out, ".missing_on_b") != NULL);
	free(ls_out);

	free(rice_bin);
	free(rice_b);
	free(b_untr);
	free(b_fish);
	free(b_fish_dir);
	free(b_bash);
	free(a_miss);
	free(a_fish);
	free(a_fish_dir);
	free(a_bash);
	free(rice_a);
	free(subdir_b);
	free(home_b);
	free(home_a);
	free(rem);
	rm_rf_test(root);
}

static void test_pull_autostash(void)
{
	char tmpl[] = "/tmp/rice-autostash-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *peer = path_join(root, "peer");
	char *home = path_join(root, "home");
	assert(mkdir_p(peer) == 0 && mkdir_p(home) == 0);

	char *mk_rem[] = {"git", "init", "--bare", rem, NULL};
	assert(run_process(mk_rem) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL}) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git init '%s' && "
	         "git -C '%s' config user.name P && "
	         "git -C '%s' config user.email p@e && "
	         "printf 'base\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && "
	         "git -C '%s' commit -m init && "
	         "git -C '%s' branch -M main && "
	         "git -C '%s' push '%s' main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         peer, peer, peer, peer, peer, peer, peer, peer, rem, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	assert(setenv("HOME", home, 1) == 0);
	assert(run_process((char *[]){"./rice", "init", rem, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "restore", NULL}) == RICE_OK);

	char *rice_dir = path_join(home, ".rice");
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL}) == 0);

	/* Unrelated untracked files & dirs in $HOME must remain untouched */
	char *ssh_dir = path_join(home, ".ssh");
	char *docs_dir = path_join(home, "Documents");
	assert(mkdir_p(ssh_dir) == 0 && mkdir_p(docs_dir) == 0);
	char *ssh_key = path_join(ssh_dir, "id_test");
	char *doc_note = path_join(docs_dir, "note.txt");
	write_text(ssh_key, "keep-ssh\n");
	write_text(doc_note, "keep-doc\n");

	/* Pre-existing user stash must never be dropped */
	char *bashrc = path_join(home, ".bashrc");
	write_text(bashrc, "user-stash\n");
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home,
	                               "-c", "core.bare=false", "stash", "push", "-m", "user-keep", NULL}) == 0);

	/* 1. Tracked modification + staged new file + remote update on another file */
	write_text(bashrc, "local-edit\n");
	char *staged_new = path_join(home, ".staged_new");
	write_text(staged_new, "staged-content\n");
	assert(run_process((char *[]){"./rice", "add", staged_new, NULL}) == RICE_OK);

	snprintf(cmd, sizeof(cmd),
	         "printf 'rem-file\\n' > '%s/.rem_file' && "
	         "git -C '%s' add .rem_file && "
	         "git -C '%s' commit -m rem-upd && "
	         "git -C '%s' push '%s' main",
	         peer, peer, peer, peer, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	assert(run_process((char *[]){"./rice", "pull", NULL}) == RICE_OK);

	/* Tracked edit, staged file, unrelated untracked files, .rice, and user stash are all intact */
	char buf[128] = {0};
	FILE *f = fopen(bashrc, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-edit\n") == 0);
	fclose(f);
	f = fopen(staged_new, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "staged-content\n") == 0);
	fclose(f);
	f = fopen(ssh_key, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "keep-ssh\n") == 0);
	fclose(f);
	f = fopen(doc_note, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "keep-doc\n") == 0);
	fclose(f);
	assert(file_exists(rice_dir) == 1);

	char *st_list = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
	assert(st_list && strstr(st_list, "user-keep") != NULL && strstr(st_list, "rice-pull-autostash") == NULL);
	free(st_list);

	/* 2. Pull failure preserves the created stash */
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "remote", "set-url", "origin", "/nonexistent/rem.git", NULL}) == 0);
	assert(run_process((char *[]){"./rice", "pull", NULL}) != RICE_OK);
	st_list = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
	assert(st_list && strstr(st_list, "rice-pull-autostash") != NULL && strstr(st_list, "user-keep") != NULL);
	free(st_list);

	/* Restore remote URL and pop the preserved stash back */
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "remote", "set-url", "origin", rem, NULL}) == 0);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home,
	                               "-c", "core.bare=false", "stash", "pop", NULL}) == 0);

	/* 3. Stash apply conflict: EOF / declined / accepted / collision / multi-conflict / backup failure */
	snprintf(cmd, sizeof(cmd),
	         "printf 'remote-clash\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && "
	         "git -C '%s' commit -m clash && "
	         "git -C '%s' push '%s' main",
	         peer, peer, peer, peer, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	/* 3a. Non-interactive EOF preserves local file & stash */
	write_text(bashrc, "local-clash\n");
	assert(run_process((char *[]){"./rice", "pull", NULL}) != RICE_OK);
	f = fopen(bashrc, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-clash\n") == 0);
	fclose(f);
	st_list = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
	assert(st_list && strstr(st_list, "rice-pull-autostash") != NULL && strstr(st_list, "user-keep") != NULL);
	free(st_list);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "drop", "stash@{0}", NULL}) == 0);

	/* 3b. Declined ('n') preserves local file & stash */
	snprintf(cmd, sizeof(cmd),
	         "printf 'remote-clash2\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && "
	         "git -C '%s' commit -m clash2 && "
	         "git -C '%s' push '%s' main",
	         peer, peer, peer, peer, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	write_text(bashrc, "local-clash2\n");
	assert(run_with_stdin((char *[]){"./rice", "pull", NULL}, "n\n") != RICE_OK);
	f = fopen(bashrc, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-clash2\n") == 0);
	fclose(f);
	st_list = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
	assert(st_list && strstr(st_list, "rice-pull-autostash") != NULL);
	free(st_list);
	assert(run_process((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "drop", "stash@{0}", NULL}) == 0);

	/* 3c. Accepted ('y') backs up to .bak, restores remote version, and drops pull stash */
	snprintf(cmd, sizeof(cmd),
	         "printf 'remote-clash3\\n' > '%s/.bashrc' && "
	         "git -C '%s' add .bashrc && "
	         "git -C '%s' commit -m clash3 && "
	         "git -C '%s' push '%s' main",
	         peer, peer, peer, peer, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	write_text(bashrc, "local-clash3\n");
	assert(run_with_stdin((char *[]){"./rice", "pull", NULL}, "y\n") == RICE_OK);
	char *bak0 = path_join(home, ".bashrc.bak");
	f = fopen(bak0, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-clash3\n") == 0);
	fclose(f);
	f = fopen(bashrc, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "remote-clash3\n") == 0);
	fclose(f);
	st_list = NULL;
	assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
	assert(st_list && strstr(st_list, "user-keep") != NULL && strstr(st_list, "rice-pull-autostash") == NULL);
	free(st_list);

	/* 3d. Multiple conflicts + existing .bashrc.bak collision -> .bak.1 & .rem_file.bak */
	char *rem_file = path_join(home, ".rem_file");
	assert(run_process((char *[]){"./rice", "restore", NULL}) == RICE_OK);
	snprintf(cmd, sizeof(cmd),
	         "printf 'remote-m1\\n' > '%s/.bashrc' && "
	         "printf 'remote-m2\\n' > '%s/.rem_file' && "
	         "git -C '%s' add .bashrc .rem_file && "
	         "git -C '%s' commit -m multi && "
	         "git -C '%s' push '%s' main",
	         peer, peer, peer, peer, peer, rem);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	write_text(bashrc, "local-m1\n");
	write_text(rem_file, "local-m2\n");
	assert(run_with_stdin((char *[]){"./rice", "pull", NULL}, "y\ny\n") == RICE_OK);
	char *bak1 = path_join(home, ".bashrc.bak.1");
	char *rem_bak = path_join(home, ".rem_file.bak");
	f = fopen(bak0, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-clash3\n") == 0);
	fclose(f);
	f = fopen(bak1, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-m1\n") == 0);
	fclose(f);
	f = fopen(rem_bak, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "local-m2\n") == 0);
	fclose(f);
	f = fopen(bashrc, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "remote-m1\n") == 0);
	fclose(f);
	f = fopen(rem_file, "r");
	assert(f && fgets(buf, sizeof(buf), f) && strcmp(buf, "remote-m2\n") == 0);
	fclose(f);
	free(rem_bak);
	free(bak1);
	free(bak0);
	free(rem_file);

	/* 3e. Backup failure (read-only home for non-root) aborts safely and preserves stash */
	if (geteuid() != 0) {
		snprintf(cmd, sizeof(cmd),
		         "printf 'remote-ro\\n' > '%s/.bashrc' && "
		         "git -C '%s' add .bashrc && "
		         "git -C '%s' commit -m ro && "
		         "git -C '%s' push '%s' main",
		         peer, peer, peer, peer, rem);
		assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);
		write_text(bashrc, "local-ro\n");
		assert(chmod(home, 0555) == 0);
		assert(run_with_stdin((char *[]){"./rice", "pull", NULL}, "y\n") != RICE_OK);
		assert(chmod(home, 0755) == 0);
		st_list = NULL;
		assert(run_process_capture((char *[]){"git", "--git-dir", rice_dir, "--work-tree", home, "-c", "core.bare=false", "stash", "list", NULL}, &st_list) == 0);
		assert(st_list && strstr(st_list, "rice-pull-autostash") != NULL);
		free(st_list);
	}

	free(staged_new);
	free(bashrc);
	free(doc_note);
	free(ssh_key);
	free(docs_dir);
	free(ssh_dir);
	free(rice_dir);
	free(home);
	free(peer);
	free(rem);
	rm_rf_test(root);
}

int main(void)
{
	assert(freopen("/dev/null", "r", stdin) != NULL);
	char home_tmpl[] = "/tmp/rice-p3-home-XXXXXX";
	char remote_tmpl[] = "/tmp/rice-p3-remote-XXXXXX";
	char *fake_home = mkdtemp(home_tmpl);
	char *remote_dir = mkdtemp(remote_tmpl);
	assert(fake_home && remote_dir);
	assert(setenv("HOME", fake_home, 1) == 0);

	/* Create bare remote */
	char *init_rem[] = {"git", "init", "--bare", remote_dir, NULL};
	assert(run_process(init_rem) == 0);

	/* Init rice with remote */
	char *init_argv[] = {"./rice", "init", remote_dir, NULL};
	assert(run_process(init_argv) == RICE_OK);

	/* Configure git identity inside ~/.rice */
	char *rice_dir = path_join(fake_home, ".rice");
	char *cfg_name[] = {"git", "--git-dir", rice_dir, "config", "user.name", "Test User", NULL};
	char *cfg_email[] = {"git", "--git-dir", rice_dir, "config", "user.email", "test@example.com", NULL};
	assert(run_process(cfg_name) == 0);
	assert(run_process(cfg_email) == 0);

	/* Push before any commit fails cleanly */
	char *push_argv[] = {"./rice", "p", NULL};
	assert(run_process(push_argv) != RICE_OK);

	/* Add and commit .bashrc */
	char *bashrc = path_join(fake_home, ".bashrc");
	write_text(bashrc, "v1\n");
	char *add_argv[] = {"./rice", "a", bashrc, NULL};
	assert(run_process(add_argv) == RICE_OK);

	char *ci_argv[] = {"git", "--git-dir", rice_dir, "--work-tree", fake_home, "commit", "-m", "initial", NULL};
	assert(run_process(ci_argv) == 0);

	/* Push to remote with upstream */
	char *set_up[] = {"git", "--git-dir", rice_dir, "push", "-u", "origin", "HEAD", NULL};
	assert(run_process(set_up) == 0);

	/* Subsequent rice push auto-commits and pushes */
	write_text(bashrc, "v2\n");
	assert(run_process(push_argv) == RICE_OK);

	/* Switch -c and branches -a */
	char *sw_new[] = {"./rice", "sw", "-c", "feature", NULL};
	assert(run_process(sw_new) == RICE_OK);
	char *br_out = NULL;
	char *br_argv[] = {"./rice", "br", "-a", NULL};
	assert(run_process_capture(br_argv, &br_out) == RICE_OK);
	assert(br_out && strstr(br_out, "feature") != NULL);
	free(br_out);

	/* Local dirty edit blocks pull */
	write_text(bashrc, "dirty\n");
	char *pull_argv[] = {"./rice", "pl", NULL};
	assert(run_process(pull_argv) != RICE_OK);

	/* Restore clean content and switch back to master and pull when clean */
	write_text(bashrc, "v2\n");
	char *sw_master[] = {"./rice", "sw", "master", NULL};
	assert(run_process(sw_master) == RICE_OK);
	assert(run_process(pull_argv) == RICE_OK);

	free(bashrc);
	free(rice_dir);
	rm_rf_test(fake_home);
	rm_rf_test(remote_dir);
	test_metadata_only_pull();
	test_two_machine_per_machine_tracking();
	test_legacy_migration_and_nondestructive_sync();
	test_subdir_cwd_migration_and_status();
	test_pull_autostash();
	/* Pull from a non-origin tracking remote ('upstream') without any 'origin' remote */
	{
		char up_tmpl[] = "/tmp/rice-up-rem-XXXXXX";
		char *up_root = mkdtemp(up_tmpl);
		assert(up_root != NULL);
		char *up_rem = path_join(up_root, "rem.git");
		char *up_seed = path_join(up_root, "seed");
		char *up_home = path_join(up_root, "home");
		assert(mkdir_p(up_rem) == 0 && mkdir_p(up_seed) == 0 && mkdir_p(up_home) == 0);

		assert(run_process((char *[]){"git", "init", "--bare", up_rem, NULL}) == 0);
		assert(run_process((char *[]){"git", "init", up_seed, NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "config", "user.name", "T", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "config", "user.email", "t@e", NULL}) == 0);
		char *s_rc = path_join(up_seed, ".bashrc");
		write_text(s_rc, "v1\n");
		assert(run_process((char *[]){"git", "-C", up_seed, "add", ".bashrc", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "commit", "-m", "v1", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "branch", "-M", "main", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "remote", "add", "upstream", up_rem, NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "push", "-u", "upstream", "main", NULL}) == 0);

		assert(setenv("HOME", up_home, 1) == 0);
		assert(run_process((char *[]){"./rice", "init", NULL}) == RICE_OK);
		char *up_rice = path_join(up_home, ".rice");
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "remote", "add", "upstream", up_rem, NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "fetch", "upstream", "main", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "branch", "-f", "main", "upstream/main", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "config", "branch.main.remote", "upstream", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "config", "branch.main.merge", "refs/heads/main", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "symbolic-ref", "HEAD", "refs/heads/main", NULL}) == 0);
		assert(run_process((char *[]){"git", "--git-dir", up_rice, "read-tree", "HEAD", NULL}) == 0);
		char *h_rc = path_join(up_home, ".bashrc");
		write_text(h_rc, "v1\n");
		free(h_rc);

		write_text(s_rc, "v2\n");
		assert(run_process((char *[]){"git", "-C", up_seed, "add", ".bashrc", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "commit", "-m", "v2", NULL}) == 0);
		assert(run_process((char *[]){"git", "-C", up_seed, "push", "upstream", "main", NULL}) == 0);

		assert(run_process((char *[]){"./rice", "pull", NULL}) == RICE_OK);
		char *seed_oid = NULL, *home_oid = NULL;
		assert(run_process_capture((char *[]){"git", "-C", up_seed, "rev-parse", "HEAD", NULL}, &seed_oid) == 0);
		assert(run_process_capture((char *[]){"git", "--git-dir", up_rice, "rev-parse", "HEAD", NULL}, &home_oid) == 0);
		assert(seed_oid && home_oid && strcmp(seed_oid, home_oid) == 0);

		free(seed_oid);
		free(home_oid);
		free(up_rice);
		free(s_rc);
		free(up_home);
		free(up_seed);
		free(up_rem);
		rm_rf_test(up_root);
	}

	printf("test_sync: all tests passed\n");
	return 0;
}
