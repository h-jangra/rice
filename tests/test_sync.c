#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

int main(void)
{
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

	/* Discard -f reverts tracked edit */
	char *dis_argv[] = {"./rice", "dis", "-f", bashrc, NULL};
	assert(run_process(dis_argv) == RICE_OK);

	FILE *f = fopen(bashrc, "r");
	assert(f != NULL);
	char buf[32] = {0};
	assert(fgets(buf, sizeof(buf), f) != NULL);
	fclose(f);
	assert(strcmp(buf, "v2\n") == 0);

	/* Discard -f on untracked symlink removes symlink without touching target */
	char *target = path_join(fake_home, "keep.txt");
	char *linkpath = path_join(fake_home, "untracked_link");
	write_text(target, "keep");
	assert(symlink(target, linkpath) == 0);
	char *dis_link[] = {"./rice", "discard", "-f", linkpath, NULL};
	assert(run_process(dis_link) == RICE_OK);
	assert(file_exists(linkpath) == 0);
	assert(file_exists(target) == 1);

	/* Switch back to master and pull when clean */
	char *sw_master[] = {"./rice", "sw", "master", NULL};
	assert(run_process(sw_master) == RICE_OK);
	assert(run_process(pull_argv) == RICE_OK);

	free(target);
	free(linkpath);
	free(bashrc);
	free(rice_dir);
	rm_rf_test(fake_home);
	rm_rf_test(remote_dir);
	test_metadata_only_pull();
	test_two_machine_per_machine_tracking();
	test_legacy_migration_and_nondestructive_sync();
	test_subdir_cwd_migration_and_status();
	printf("test_sync: all tests passed\n");
	return 0;
}
