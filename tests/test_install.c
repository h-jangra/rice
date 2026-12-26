#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <dirent.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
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

/* rice i filename resolution: exact match, unique stem, ambiguity, full-path install */
static void test_repo_filename_resolution(void)
{
	char root_tmpl[] = "/tmp/rice-resolve-XXXXXX";
	char *root = mkdtemp(root_tmpl);
	assert(root != NULL);

	char *rem = path_join(root, "rem.git");
	char *seed = path_join(root, "seed");
	char *home = path_join(root, "home");
	assert(mkdir_p(seed) == 0 && mkdir_p(home) == 0);

	char *alpha = path_join(seed, "alpha.conf");
	char *beta_conf = path_join(seed, "beta.conf");
	char *beta_json = path_join(seed, "beta.json");
	char *gamma = path_join(seed, "gamma");
	char *gamma_conf = path_join(seed, "gamma.conf");
	char *nested = path_join(seed, "nested");
	assert(mkdir_p(nested) == 0);
	char *delta = path_join(nested, "delta.conf");
	write_text(alpha, "alpha\n");
	write_text(beta_conf, "beta-conf\n");
	write_text(beta_json, "beta-json\n");
	write_text(gamma, "gamma-exact\n");
	write_text(gamma_conf, "gamma-conf\n");
	write_text(delta, "delta\n");

	char seed_cmd[2048];
	snprintf(seed_cmd, sizeof(seed_cmd),
	         "git init --bare '%s' && git -C '%s' init -b main && "
	         "git -C '%s' config user.name T && git -C '%s' config user.email t@e && "
	         "git -C '%s' add . && git -C '%s' commit -m seed && "
	         "git -C '%s' push '%s' HEAD:master",
	         rem, seed, seed, seed, seed, seed, seed, rem);
	char *seed_sh[] = {"sh", "-c", seed_cmd, NULL};
	assert(run_process(seed_sh) == 0);

	char *af1[] = {"git", "--git-dir", rem, "config", "uploadpack.allowFilter", "true", NULL};
	char *af2[] = {"git", "--git-dir", rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL};
	assert(run_process(af1) == 0 && run_process(af2) == 0);

	assert(setenv("HOME", home, 1) == 0);
	char *init_argv[] = {"./rice", "init", rem, NULL};
	assert(run_process(init_argv) == RICE_OK);

	char *h_alpha = path_join(home, "alpha.conf");
	char *h_beta_conf = path_join(home, "beta.conf");
	char *h_beta_json = path_join(home, "beta.json");
	char *h_gamma = path_join(home, "gamma");
	char *h_gamma_conf = path_join(home, "gamma.conf");
	char *h_delta = path_join(home, "nested/delta.conf");
	char buf[64];

	/* 1. Exact filename match */
	char *exact[] = {"./rice", "i", "alpha.conf", NULL};
	assert(run_process(exact) == RICE_OK);
	read_text(h_alpha, buf, sizeof(buf));
	assert(strcmp(buf, "alpha\n") == 0);

	/* 2. Extensionless match when exactly one filename stem matches */
	char *stem[] = {"./rice", "i", "delta", NULL};
	assert(run_process(stem) == RICE_OK);
	read_text(h_delta, buf, sizeof(buf));
	assert(strcmp(buf, "delta\n") == 0);

	/* 3. Exact name beats stem match */
	char *exact_beats_stem[] = {"./rice", "i", "gamma", NULL};
	assert(run_process(exact_beats_stem) == RICE_OK);
	read_text(h_gamma, buf, sizeof(buf));
	assert(strcmp(buf, "gamma-exact\n") == 0);
	assert(file_exists(h_gamma_conf) == 0);

	/* 4. Ambiguous stem (multiple extensions): error lists matches, installs nothing */
	char *amb[] = {"./rice", "i", "beta", NULL};
	char *amb_out = NULL, *amb_err = NULL;
	assert(run_process_io(amb, &amb_out, &amb_err) != RICE_OK);
	assert(amb_err && strstr(amb_err, "ambiguous") != NULL);
	assert(strstr(amb_err, "beta.conf") != NULL && strstr(amb_err, "beta.json") != NULL);
	free(amb_out);
	free(amb_err);
	assert(file_exists(h_beta_conf) == 0);
	assert(file_exists(h_beta_json) == 0);

	/* 5. Full-path installation behavior preserved */
	char *dst = path_join(root, "dst");
	assert(mkdir_p(dst) == 0);
	char *fullpath[] = {"./rice", "i", alpha, dst, NULL};
	assert(run_process(fullpath) == RICE_OK);
	char *dst_alpha = path_join(dst, "alpha.conf");
	read_text(dst_alpha, buf, sizeof(buf));
	assert(strcmp(buf, "alpha\n") == 0);

	free(dst_alpha);
	free(dst);
	free(h_delta);
	free(h_gamma_conf);
	free(h_gamma);
	free(h_beta_json);
	free(h_beta_conf);
	free(h_alpha);
	free(delta);
	free(nested);
	free(gamma_conf);
	free(gamma);
	free(beta_json);
	free(beta_conf);
	free(alpha);
	free(home);
	free(seed);
	free(rem);
	rm_rf(root);
}

static int rice_tmp_count(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return -1;
	int n = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strncmp(ent->d_name, "rice-install-", 13) == 0)
			n++;
	}
	closedir(d);
	return n;
}

/* Whole-repository install: git metadata excluded, symlinks/permissions preserved, cleanup */
static void test_git_repo_install(void)
{
	char root_tmpl[] = "/tmp/rice-gitrepo-XXXXXX";
	char *root = mkdtemp(root_tmpl);
	assert(root != NULL);

	char *seed = path_join(root, "seed");
	char *home = path_join(root, "home");
	char *tmp = path_join(root, "tmp");
	char *dst = path_join(root, "dst");
	assert(mkdir_p(seed) == 0 && mkdir_p(home) == 0 && mkdir_p(tmp) == 0);

	char *bin_dir = path_join(seed, "bin");
	char *conf_dir = path_join(seed, "conf");
	char *nested_dir = path_join(conf_dir, "nested");
	assert(mkdir_p(bin_dir) == 0 && mkdir_p(nested_dir) == 0);
	char *tool = path_join(bin_dir, "tool.sh");
	char *plain = path_join(conf_dir, "plain.conf");
	char *deep = path_join(nested_dir, "deep.conf");
	write_text(tool, "#!/bin/sh\necho ok\n");
	write_text(plain, "plain\n");
	write_text(deep, "deep\n");
	assert(chmod(tool, 0755) == 0 && chmod(plain, 0644) == 0);

	char *link_file = path_join(seed, "link-file");
	char *link_dir = path_join(seed, "link-dir");
	assert(symlink("conf/plain.conf", link_file) == 0);
	assert(symlink("conf/nested", link_dir) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && git -C '%s' add . && "
	         "git -C '%s' commit -m seed",
	         seed, seed, seed, seed, seed);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	/* Unsafe symlink repos: absolute and escaping targets */
	char *bad_dirs[2] = {path_join(root, "bad_abs"), path_join(root, "bad_esc")};
	const char *bad_targets[2] = {"/etc/passwd", "../outside"};
	const char *bad_urls[2] = {"https://github.com/test/badabs.git",
	                           "https://github.com/test/badesc.git"};
	for (int i = 0; i < 2; i++) {
		assert(mkdir_p(bad_dirs[i]) == 0);
		char *ok = path_join(bad_dirs[i], "ok.txt");
		char *evil = path_join(bad_dirs[i], "evil");
		write_text(ok, "ok\n");
		assert(symlink(bad_targets[i], evil) == 0);
		snprintf(cmd, sizeof(cmd),
		         "git -C '%s' init -b main && git -C '%s' config user.name T && "
		         "git -C '%s' config user.email t@e && git -C '%s' add . && "
		         "git -C '%s' commit -m seed",
		         bad_dirs[i], bad_dirs[i], bad_dirs[i], bad_dirs[i], bad_dirs[i]);
		assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);
		free(ok);
		free(evil);
	}

	/* Redirect clone URLs to local repositories */
	char *gitcfg = path_join(home, ".gitconfig");
	FILE *f = fopen(gitcfg, "w");
	assert(f != NULL);
	fprintf(f, "[url \"file://%s\"]\n\tinsteadOf = https://github.com/test/good.git\n", seed);
	for (int i = 0; i < 2; i++)
		fprintf(f, "[url \"file://%s\"]\n\tinsteadOf = %s\n", bad_dirs[i], bad_urls[i]);
	fclose(f);

	const char *old_home = getenv("HOME");
	char *saved_home = old_home ? strdup(old_home) : NULL;
	const char *old_tmp = getenv("TMPDIR");
	char *saved_tmp = old_tmp ? strdup(old_tmp) : NULL;
	assert(setenv("HOME", home, 1) == 0);
	assert(setenv("TMPDIR", tmp, 1) == 0);

	char *good_argv[] = {"./rice", "i", "https://github.com/test/good.git", dst, NULL};
	assert(run_process(good_argv) == RICE_OK);
	assert(rice_tmp_count(tmp) == 0);

	char buf[64];
	char *dst_plain = path_join(dst, "conf/plain.conf");
	char *dst_deep = path_join(dst, "conf/nested/deep.conf");
	char *dst_tool = path_join(dst, "bin/tool.sh");
	char *dst_link_file = path_join(dst, "link-file");
	char *dst_link_dir = path_join(dst, "link-dir");
	char *dst_git = path_join(dst, ".git");
	read_text(dst_plain, buf, sizeof(buf));
	assert(strcmp(buf, "plain\n") == 0);
	read_text(dst_deep, buf, sizeof(buf));
	assert(strcmp(buf, "deep\n") == 0);

	struct stat st;
	assert(lstat(dst_tool, &st) == 0 && (st.st_mode & 0777) == 0755);
	assert(lstat(dst_plain, &st) == 0 && (st.st_mode & 0777) == 0644);

	/* Symlinks are copied as links, not followed */
	char link_buf[512];
	assert(lstat(dst_link_file, &st) == 0 && S_ISLNK(st.st_mode));
	ssize_t n = readlink(dst_link_file, link_buf, sizeof(link_buf) - 1);
	assert(n > 0);
	link_buf[n] = '\0';
	assert(strcmp(link_buf, "conf/plain.conf") == 0);
	assert(lstat(dst_link_dir, &st) == 0 && S_ISLNK(st.st_mode));
	assert(file_exists(dst_git) == 0);

	/* Unsafe symlinks reject the whole install and clean up temp files */
	for (int i = 0; i < 2; i++) {
		char *bad_dst = path_join(root, i == 0 ? "bad_abs_dst" : "bad_esc_dst");
		char *bad_argv[] = {"./rice", "i", (char *)bad_urls[i], bad_dst, NULL};
		assert(run_process(bad_argv) != RICE_OK);
		assert(file_exists(bad_dst) == 0);
		assert(rice_tmp_count(tmp) == 0);
		free(bad_dst);
	}

	if (saved_home) { setenv("HOME", saved_home, 1); free(saved_home); } else unsetenv("HOME");
	if (saved_tmp) { setenv("TMPDIR", saved_tmp, 1); free(saved_tmp); } else unsetenv("TMPDIR");

	free(dst_git);
	free(dst_link_dir);
	free(dst_link_file);
	free(dst_tool);
	free(dst_deep);
	free(dst_plain);
	free(gitcfg);
	for (int i = 0; i < 2; i++)
		free(bad_dirs[i]);
	free(link_dir);
	free(link_file);
	free(deep);
	free(plain);
	free(tool);
	free(nested_dir);
	free(conf_dir);
	free(bin_dir);
	free(dst);
	free(tmp);
	free(home);
	free(seed);
	if (saved_tmp) { setenv("TMPDIR", saved_tmp, 1); free(saved_tmp); } else unsetenv("TMPDIR");
	rm_rf(root);
}

static int count_dir_entries(const char *dir)
{
	DIR *d = opendir(dir);
	assert(d != NULL);
	int count = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
			count++;
	}
	closedir(d);
	return count;
}

static void test_install_edit(void)
{
	char root_tmpl[] = "/tmp/rice-edit-XXXXXX";
	char *root = mkdtemp(root_tmpl);
	assert(root != NULL);

	char *home = path_join(root, "home");
	char *tmp = path_join(root, "tmp");
	char *src = path_join(root, "srcpkg");
	char *fonts = path_join(src, "fonts");
	char *spaced = path_join(src, "my dir");
	assert(mkdir_p(home) == 0 && mkdir_p(tmp) == 0 && mkdir_p(fonts) == 0 && mkdir_p(spaced) == 0);

	char *f_reg = path_join(fonts, "Regular.ttf");
	char *f_bold = path_join(fonts, "Bold.ttf");
	char *f_sp = path_join(spaced, "hello world.txt");
	write_text(f_reg, "reg\n");
	write_text(f_bold, "bold\n");
	write_text(f_sp, "spaced\n");

	/* Archive source */
	char *tgz = path_join(root, "pkg.tar.gz");
	char *tar_argv[] = {"tar", "-czf", tgz, "-C", src, ".", NULL};
	assert(run_process(tar_argv) == 0);

	const char *old_tmp = getenv("TMPDIR");
	char *saved_tmp = old_tmp ? strdup(old_tmp) : NULL;
	assert(setenv("HOME", home, 1) == 0);
	assert(setenv("TMPDIR", tmp, 1) == 0);

	/* 1. Selection, exclusion, $ expansion, destination redirect, spaces, $VISUAL */
	char *ed1 = path_join(root, "ed1.sh");
	write_text(ed1,
	           "#!/bin/sh\n"
	           "cat > \"$1\" << 'EOF'\n"
	           "# edited manifest\n"
	           "fonts/Regular.ttf : ~/.local/share/fonts/$\n"
	           "my dir/hello world.txt : ~/out dir/$\n"
	           "EOF\n");
	assert(chmod(ed1, 0755) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "printf 'y\\n' | VISUAL='%s' EDITOR=false ./rice i -e '%s'",
	         ed1, tgz);
	char *sh1[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh1) == RICE_OK);

	char *out_reg = path_join(home, ".local/share/fonts/Regular.ttf");
	char *out_bold = path_join(home, ".local/share/fonts/Bold.ttf");
	char *out_sp = path_join(home, "out dir/hello world.txt");
	char buf[64];
	assert(file_exists(out_reg) == 1);
	read_text(out_reg, buf, sizeof(buf));
	assert(strcmp(buf, "reg\n") == 0);
	assert(file_exists(out_bold) == 0); /* excluded */
	assert(file_exists(out_sp) == 1);
	read_text(out_sp, buf, sizeof(buf));
	assert(strcmp(buf, "spaced\n") == 0);
	assert(count_dir_entries(tmp) == 0);

	/* 2. Cancellation via 'n' + $EDITOR fallback + --edit */
	char *ed2 = path_join(root, "ed2.sh");
	write_text(ed2,
	           "#!/bin/sh\n"
	           "cat > \"$1\" << 'EOF'\n"
	           "fonts/Bold.ttf : ~/cancelled/$\n"
	           "EOF\n");
	assert(chmod(ed2, 0755) == 0);

	snprintf(cmd, sizeof(cmd),
	         "printf 'n\\n' | VISUAL='' EDITOR='%s' ./rice install --edit '%s'",
	         ed2, src);
	char *sh2[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh2) == RICE_ERR_CANCEL);
	char *out_cancel = path_join(home, "cancelled/Bold.ttf");
	assert(file_exists(out_cancel) == 0);
	assert(count_dir_entries(tmp) == 0);

	/* 3. Empty manifest cancels and cleans up */
	char *ed_empty = path_join(root, "ed_empty.sh");
	write_text(ed_empty, "#!/bin/sh\necho '# all removed' > \"$1\"\n");
	assert(chmod(ed_empty, 0755) == 0);
	snprintf(cmd, sizeof(cmd), "VISUAL='%s' ./rice i -e '%s'", ed_empty, src);
	char *sh3[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh3) == RICE_ERR_CANCEL);
	assert(count_dir_entries(tmp) == 0);

	/* 4. Malformed manifest rejected */
	char *ed_bad = path_join(root, "ed_bad.sh");
	write_text(ed_bad, "#!/bin/sh\necho 'missing_colon' > \"$1\"\n");
	assert(chmod(ed_bad, 0755) == 0);
	snprintf(cmd, sizeof(cmd), "VISUAL='%s' ./rice i -e '%s'", ed_bad, src);
	char *sh4[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh4) == RICE_ERR_ARGS);
	assert(count_dir_entries(tmp) == 0);

	/* 5. Destination traversal '..' rejected */
	char *ed_trav = path_join(root, "ed_trav.sh");
	write_text(ed_trav, "#!/bin/sh\necho 'fonts/Regular.ttf : ~/../../etc/pwn' > \"$1\"\n");
	assert(chmod(ed_trav, 0755) == 0);
	snprintf(cmd, sizeof(cmd), "VISUAL='%s' ./rice i -e '%s'", ed_trav, src);
	char *sh5[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh5) == RICE_ERR_SOURCE);
	assert(count_dir_entries(tmp) == 0);

	/* 6. Unknown source in manifest rejected */
	char *ed_unk = path_join(root, "ed_unk.sh");
	write_text(ed_unk, "#!/bin/sh\necho '/etc/passwd : ~/passwd' > \"$1\"\n");
	assert(chmod(ed_unk, 0755) == 0);
	snprintf(cmd, sizeof(cmd), "VISUAL='%s' ./rice i -e '%s'", ed_unk, src);
	char *sh6[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh6) == RICE_ERR_SOURCE);
	assert(count_dir_entries(tmp) == 0);

	/* 7. Symlink escape in destination rejected */
	char *outside = path_join(root, "outside");
	assert(mkdir_p(outside) == 0);
	char *sym_dir = path_join(home, "sym_escape");
	assert(symlink(outside, sym_dir) == 0);
	char *ed_sym = path_join(root, "ed_sym.sh");
	write_text(ed_sym, "#!/bin/sh\necho 'fonts/Regular.ttf : ~/sym_escape/$' > \"$1\"\n");
	assert(chmod(ed_sym, 0755) == 0);
	snprintf(cmd, sizeof(cmd), "VISUAL='%s' ./rice i -e '%s'", ed_sym, src);
	char *sh7[] = {"sh", "-c", cmd, NULL};
	assert(run_process(sh7) == RICE_ERR_SOURCE);
	char *esc_file = path_join(outside, "Regular.ttf");
	assert(file_exists(esc_file) == 0);
	assert(count_dir_entries(tmp) == 0);

	/* 8. GitHub release/archive URL is treated as direct URL, not git repo */
	char *gh_rel[] = {"./rice", "i", "-e", "https://github.com/user/repo/releases/download/v1.0/pkg.zip", NULL};
	char *gh_out = NULL, *gh_err = NULL;
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	assert(setenv("PATH", "/nonexistent", 1) == 0);
	assert(run_process_io(gh_rel, &gh_out, &gh_err) == RICE_ERR_DEP);
	if (saved_path) { setenv("PATH", saved_path, 1); free(saved_path); }
	assert(gh_err && strstr(gh_err, "curl") != NULL);
	free(gh_out);
	free(gh_err);
	assert(count_dir_entries(tmp) == 0);

	free(esc_file);
	free(ed_sym);
	free(sym_dir);
	free(outside);
	free(ed_unk);
	free(ed_trav);
	free(ed_bad);
	free(ed_empty);
	free(out_cancel);
	free(ed2);
	free(out_sp);
	free(out_bold);
	free(out_reg);
	free(ed1);
	free(tgz);
	free(f_sp);
	free(f_bold);
	free(f_reg);
	free(spaced);
	free(fonts);
	free(src);
	free(tmp);
	free(home);
	if (saved_tmp) { setenv("TMPDIR", saved_tmp, 1); free(saved_tmp); } else unsetenv("TMPDIR");
	rm_rf(root);
}

static void test_install_fetch_strategies(void)
{
	char tmpl[] = "/tmp/rice-fetch-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *home = path_join(root, "home");
	char *bindir = path_join(root, "bin");
	char *stage = path_join(root, "stage");
	char *top = path_join(stage, "dots-HEAD");
	assert(mkdir_p(home) == 0 && mkdir_p(bindir) == 0 && mkdir_p(top) == 0);

	/* Prepare a tarball with a top-level dir, a file, and a safe relative symlink */
	char *tar_rc = path_join(top, ".vimrc");
	char *tar_sub = path_join(top, "conf");
	assert(mkdir_p(tar_sub) == 0);
	char *tar_cf = path_join(tar_sub, "app.conf");
	char *tar_lnk = path_join(top, "rc-link");
	write_text(tar_rc, "set number\n");
	write_text(tar_cf, "k=v\n");
	assert(symlink(".vimrc", tar_lnk) == 0);

	char *tarball = path_join(root, "repo.tar.gz");
	char *rawfile = path_join(root, "raw.txt");
	write_text(rawfile, "raw-content\n");

	char cmd[2048];
	snprintf(cmd, sizeof(cmd), "tar -czf '%s' -C '%s' dots-HEAD", tarball, stage);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	/* Prepare a local git repo for sparse-checkout and fallback tests */
	char *git_seed = path_join(root, "git_seed");
	char *gs_sub = path_join(git_seed, "sub");
	char *gs_oth = path_join(git_seed, "other");
	assert(mkdir_p(gs_sub) == 0 && mkdir_p(gs_oth) == 0);
	char *gs_f1 = path_join(gs_sub, "only.conf");
	char *gs_f2 = path_join(gs_oth, "ignored.conf");
	write_text(gs_f1, "sparse-ok\n");
	write_text(gs_f2, "nope\n");
	snprintf(cmd, sizeof(cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && git -C '%s' add . && "
	         "git -C '%s' commit -m seed",
	         git_seed, git_seed, git_seed, git_seed, git_seed);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	char *gitcfg = path_join(home, ".gitconfig");
	FILE *gf = fopen(gitcfg, "w");
	assert(gf != NULL);
	fprintf(gf, "[url \"file://%s\"]\n\tinsteadOf = https://github.com/test/sparse.git\n", git_seed);
	fprintf(gf, "[url \"file://%s\"]\n\tinsteadOf = https://github.com/test/fallback.git\n", git_seed);
	fclose(gf);

	/* Fake curl: logs URL and serves tarball/rawfile unless URL contains "fallback" */
	char *curl_log = path_join(root, "curl.log");
	char *fake_curl = path_join(bindir, "curl");
	char curl_script[4096];
	snprintf(curl_script, sizeof(curl_script),
	         "#!/bin/sh\n"
	         "out=\"\"; url=\"\"\n"
	         "while [ $# -gt 0 ]; do\n"
	         "  case \"$1\" in\n"
	         "    -o) out=\"$2\"; shift 2;;\n"
	         "    http://*|https://*) url=\"$1\"; shift;;\n"
	         "    *) shift;;\n"
	         "  esac\n"
	         "done\n"
	         "printf '%%s\\n' \"$url\" >> '%s'\n"
	         "case \"$url\" in\n"
	         "  *fallback*) exit 22;;\n"
	         "  *.tar.gz) cp '%s' \"$out\";;\n"
	         "  *) cp '%s' \"$out\";;\n"
	         "esac\n",
	         curl_log, tarball, rawfile);
	write_text(fake_curl, curl_script);
	assert(chmod(fake_curl, 0755) == 0);

	const char *old_home = getenv("HOME");
	char *saved_home = old_home ? strdup(old_home) : NULL;
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", bindir, old_path ? old_path : "");
	assert(setenv("HOME", home, 1) == 0);
	assert(setenv("PATH", new_path, 1) == 0);

	char clr[128];
	snprintf(clr, sizeof(clr), "rm -f /tmp/rice-%lu/rice-*", (unsigned long)getuid());
	assert(run_process((char *[]){"sh", "-c", clr, NULL}) == 0);

	/* 1. GitHub whole repo -> tarball (preserves symlinks, no .git) */
	char *dst_gh = path_join(root, "dst_gh");
	assert(run_process((char *[]){"./rice", "i", "acme/dots", dst_gh, NULL}) == RICE_OK);
	char buf[64];
	char *p_rc = path_join(dst_gh, ".vimrc");
	char *p_lnk = path_join(dst_gh, "rc-link");
	char *p_git = path_join(dst_gh, ".git");
	read_text(p_rc, buf, sizeof(buf));
	assert(strcmp(buf, "set number\n") == 0);
	struct stat lst;
	assert(lstat(p_lnk, &lst) == 0 && S_ISLNK(lst.st_mode));
	assert(file_exists(p_git) == 0);
	free(p_git);
	free(p_lnk);
	free(p_rc);

	/* 2. GitLab & Codeberg whole repo -> tarball */
	char *dst_gl = path_join(root, "dst_gl");
	char *dst_cb = path_join(root, "dst_cb");
	assert(run_process((char *[]){"./rice", "i", "https://gitlab.com/acme/dots/-/tree/dev", dst_gl, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "i", "https://codeberg.org/acme/dots", dst_cb, NULL}) == RICE_OK);

	/* 3. Single files (GitHub blob, GitLab -/blob, Codeberg src/branch) -> raw URLs */
	char *dst_raw1 = path_join(root, "raw1.txt");
	char *dst_raw2 = path_join(root, "raw2.txt");
	char *dst_raw3 = path_join(root, "raw3.txt");
	assert(run_process((char *[]){"./rice", "i", "https://github.com/acme/dots/blob/main/.bashrc", dst_raw1, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "i", "https://gitlab.com/acme/dots/-/blob/main/.zshrc", dst_raw2, NULL}) == RICE_OK);
	assert(run_process((char *[]){"./rice", "i", "https://codeberg.org/acme/dots/src/branch/main/.config", dst_raw3, NULL}) == RICE_OK);
	read_text(dst_raw1, buf, sizeof(buf));
	assert(strcmp(buf, "raw-content\n") == 0);

	/* Verify curl received the expected optimized URLs */
	char logbuf[4096];
	read_text(curl_log, logbuf, sizeof(logbuf));
	assert(strstr(logbuf, "https://github.com/acme/dots/archive/HEAD.tar.gz\n") != NULL);
	assert(strstr(logbuf, "https://gitlab.com/acme/dots/-/archive/dev/dots-dev.tar.gz\n") != NULL);
	assert(strstr(logbuf, "https://codeberg.org/acme/dots/archive/HEAD.tar.gz\n") != NULL);
	assert(strstr(logbuf, "https://raw.githubusercontent.com/acme/dots/main/.bashrc\n") != NULL);
	assert(strstr(logbuf, "https://gitlab.com/acme/dots/-/raw/main/.zshrc\n") != NULL);
	assert(strstr(logbuf, "https://codeberg.org/acme/dots/raw/branch/main/.config\n") != NULL);

	/* 4. Fallback to shallow git clone when tarball download fails (no intermediate error) */
	char *dst_fb = path_join(root, "dst_fb");
	char *fb_out = NULL, *fb_err = NULL;
	assert(run_process_io((char *[]){"./rice", "i", "https://github.com/test/fallback", dst_fb, NULL}, &fb_out, &fb_err) == RICE_OK);
	assert(!fb_err || strstr(fb_err, "failed to download") == NULL);
	free(fb_out);
	free(fb_err);
	char *fb_f = path_join(dst_fb, "sub/only.conf");
	read_text(fb_f, buf, sizeof(buf));
	assert(strcmp(buf, "sparse-ok\n") == 0);
	free(fb_f);

	/* 5. Subdirectory -> shallow sparse checkout */
	char *dst_sp = path_join(root, "dst_sp");
	assert(run_process((char *[]){"./rice", "i", "https://github.com/test/sparse/tree/main/sub", dst_sp, NULL}) == RICE_OK);
	char *sp_f = path_join(dst_sp, "only.conf");
	char *sp_ig = path_join(dst_sp, "ignored.conf");
	read_text(sp_f, buf, sizeof(buf));
	assert(strcmp(buf, "sparse-ok\n") == 0);
	assert(file_exists(sp_ig) == 0);
	free(sp_ig);
	free(sp_f);

	if (saved_path) { setenv("PATH", saved_path, 1); free(saved_path); }
	if (saved_home) { setenv("HOME", saved_home, 1); free(saved_home); } else unsetenv("HOME");

	free(dst_sp);
	free(dst_fb);
	free(dst_raw3);
	free(dst_raw2);
	free(dst_raw1);
	free(dst_cb);
	free(dst_gl);
	free(dst_gh);
	free(fake_curl);
	free(curl_log);
	free(gitcfg);
	free(gs_f2);
	free(gs_f1);
	free(gs_oth);
	free(gs_sub);
	free(git_seed);
	free(rawfile);
	free(tarball);
	free(tar_lnk);
	free(tar_cf);
	free(tar_sub);
	free(tar_rc);
	free(top);
	free(stage);
	free(bindir);
	free(home);
	rm_rf(root);
}

static void test_zip_install_behavior(void)
{
	char tmpl[] = "/tmp/rice-zip-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *work = path_join(root, "work");
	char *bindir = path_join(root, "bin");
	char *zip_path = path_join(root, "sample-simple.zip");
	char *empty_zip = path_join(root, "empty-sample.zip");
	assert(mkdir_p(work) == 0 && mkdir_p(bindir) == 0);

	char cmd[2048];
	snprintf(cmd, sizeof(cmd),
	         "python3 -c \"import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'w'); z.writestr('sub/hello.txt','hi-zip'); z.close(); zipfile.ZipFile(sys.argv[2],'w').close()\" '%s' '%s'",
	         zip_path, empty_zip);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

	char *fake_curl = path_join(bindir, "curl");
	char curl_script[2048];
	snprintf(curl_script, sizeof(curl_script),
	         "#!/bin/sh\n"
	         "out=\"\"; url=\"\"\n"
	         "while [ $# -gt 0 ]; do\n"
	         "  case \"$1\" in -o) out=\"$2\"; shift 2;; http://*|https://*) url=\"$1\"; shift;; *) shift;; esac\n"
	         "done\n"
	         "case \"$url\" in *empty*) cp '%s' \"$out\";; *) cp '%s' \"$out\";; esac\n",
	         empty_zip, zip_path);
	write_text(fake_curl, curl_script);
	assert(chmod(fake_curl, 0755) == 0);

	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", bindir, old_path ? old_path : "");
	assert(setenv("PATH", new_path, 1) == 0);

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	const char *url = "https://example.com/sample-simple.zip";
	char buf[64];

	/* 1. rice i <url> -> ./sample-simple/ */
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' i '%s'", work, rice_bin, url);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);
	char *f1 = path_join(work, "sample-simple/sub/hello.txt");
	read_text(f1, buf, sizeof(buf));
	assert(strcmp(buf, "hi-zip") == 0);

	/* 2. rice i <url> . -> current directory (existing unrelated file preserved) */
	char *unrel = path_join(work, "keep.txt");
	write_text(unrel, "keep\n");
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' i '%s' .", work, rice_bin, url);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);
	char *f2 = path_join(work, "sub/hello.txt");
	read_text(f2, buf, sizeof(buf));
	assert(strcmp(buf, "hi-zip") == 0);
	read_text(unrel, buf, sizeof(buf));
	assert(strcmp(buf, "keep\n") == 0);

	/* 3. rice i <url> <dir> -> specified directory */
	char *custom = path_join(work, "custom");
	assert(run_process((char *[]){"./rice", "i", (char *)url, custom, NULL}) == RICE_OK);
	char *f3 = path_join(custom, "sub/hello.txt");
	read_text(f3, buf, sizeof(buf));
	assert(strcmp(buf, "hi-zip") == 0);

	/* 4. Existing conflicting file is not overwritten silently */
	write_text(f3, "modified\n");
	snprintf(cmd, sizeof(cmd), "printf 'n\\n' | '%s' i '%s' '%s'", rice_bin, url, custom);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_ERR_CANCEL);
	read_text(f3, buf, sizeof(buf));
	assert(strcmp(buf, "modified\n") == 0);

	/* 5. Empty ZIP archive reports message and exits successfully */
	const char *empty_url = "https://example.com/empty-sample.zip";
	snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' i '%s'", work, rice_bin, empty_url);
	char *e_out = NULL, *e_err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &e_out, &e_err) == RICE_OK);
	assert(e_out && strstr(e_out, "archive is empty; nothing to install") != NULL);
	char *empty_dir = path_join(work, "empty-sample");
	assert(file_exists(empty_dir) == 0);
	free(empty_dir);
	free(e_out);
	free(e_err);

	if (saved_path) { setenv("PATH", saved_path, 1); free(saved_path); }

	free(f3);
	free(custom);
	free(f2);
	free(unrel);
	free(f1);
	free(rice_bin);
	free(fake_curl);
	free(empty_zip);
	free(zip_path);
	free(bindir);
	free(work);
	rm_rf(root);
}

static void test_install_download_cache(void)
{
	char root_tmpl[] = "/tmp/rice-cache-test-XXXXXX";
	char *root = mkdtemp(root_tmpl);
	assert(root != NULL);

	char *home = path_join(root, "home");
	char *mockbin = path_join(root, "bin");
	char *src_dir = path_join(root, "src");
	char *dst_dir = path_join(root, "dst");
	char *tgz = path_join(root, "pkg.tar.gz");
	char *curl_log = path_join(root, "curl.log");
	assert(mkdir_p(home) == 0 && mkdir_p(mockbin) == 0 &&
	       mkdir_p(src_dir) == 0 && mkdir_p(dst_dir) == 0);

	char *f1 = path_join(src_dir, "hello.txt");
	write_text(f1, "cached-hello\n");
	char *tar_cmd[] = {"tar", "-czf", tgz, "-C", src_dir, "hello.txt", NULL};
	assert(run_process(tar_cmd) == 0);

	/* Mock curl: fails on fail.tar.gz (writing partial bytes), sleeps on slow.tar.gz, serves tgz otherwise */
	char *mock_curl = path_join(mockbin, "curl");
	char script[2048];
	snprintf(script, sizeof(script),
	         "#!/bin/sh\n"
	         "out=''\n"
	         "url=''\n"
	         "while [ \"$#\" -gt 0 ]; do\n"
	         "  case \"$1\" in\n"
	         "    -o) out=\"$2\"; shift 2;;\n"
	         "    --) url=\"$2\"; break;;\n"
	         "    -*) shift;;\n"
	         "    *) url=\"$1\"; shift;;\n"
	         "  esac\n"
	         "done\n"
	         "printf '%%s\\n' \"$url\" >> '%s'\n"
	         "case \"$url\" in\n"
	         "  *fail.tar.gz) printf 'partial' > \"$out\"; exit 22;;\n"
	         "  *slow.tar.gz) printf 'partial' > \"$out\"; sleep 5; exit 0;;\n"
	         "  *) cp '%s' \"$out\"; exit 0;;\n"
	         "esac\n",
	         curl_log, tgz);
	write_text(mock_curl, script);
	assert(chmod(mock_curl, 0755) == 0);

	const char *old_home = getenv("HOME");
	const char *old_path = getenv("PATH");
	char *saved_home = old_home ? strdup(old_home) : NULL;
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char *new_path = malloc(strlen(mockbin) + strlen(saved_path ? saved_path : "") + 2);
	assert(new_path != NULL);
	sprintf(new_path, "%s:%s", mockbin, saved_path ? saved_path : "");
	assert(setenv("HOME", home, 1) == 0);
	assert(setenv("PATH", new_path, 1) == 0);

	/* Unrelated file in /tmp/rice-<uid> must never be removed */
	char cache_dir[64];
	snprintf(cache_dir, sizeof(cache_dir), "/tmp/rice-%lu", (unsigned long)getuid());
	assert(mkdir_p(cache_dir) == 0);
	char *keep_file = path_join(cache_dir, "unrelated-keep.txt");
	write_text(keep_file, "keep-me\n");

	/* Start with clean rice-* entries for these test URLs */
	char clr_cmd[256];
	snprintf(clr_cmd, sizeof(clr_cmd), "rm -f '%s'/rice-*cache-test* '%s'/.rice-dl-*", cache_dir, cache_dir);
	assert(run_process((char *[]){"sh", "-c", clr_cmd, NULL}) == 0);

	char cmd[2048];
	const char *url = "https://example.com/cache-test-pkg.tar.gz";
	const char *url2 = "https://example.com/cache-test-pkg2.tar.gz";

	/* 1. Cache miss + failed install (no editor) -> downloads once and preserves cache */
	snprintf(cmd, sizeof(cmd),
	         "VISUAL='' EDITOR='' ./rice install --edit '%s'", url);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) != RICE_OK);

	char logbuf[4096];
	read_text(curl_log, logbuf, sizeof(logbuf));
	int count = 0;
	for (char *p = logbuf; (p = strstr(p, url)) != NULL; p += strlen(url))
		count++;
	assert(count == 1);

	/* 2. Repeated failed install -> cache hit (curl NOT called again) */
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) != RICE_OK);
	read_text(curl_log, logbuf, sizeof(logbuf));
	count = 0;
	for (char *p = logbuf; (p = strstr(p, url)) != NULL; p += strlen(url))
		count++;
	assert(count == 1);

	/* 3. Successful install -> reuses cache AND keeps cached archive */
	char *inst_ok[] = {"./rice", "install", (char *)url, dst_dir, NULL};
	assert(run_process(inst_ok) == RICE_OK);
	char *dst_f = path_join(dst_dir, "hello.txt");
	assert(file_exists(dst_f) == 1);

	/* 4. Repeated successful install -> STILL reuses cache (curl NOT called again) */
	assert(unlink(dst_f) == 0);
	assert(run_process(inst_ok) == RICE_OK);
	assert(file_exists(dst_f) == 1);
	read_text(curl_log, logbuf, sizeof(logbuf));
	count = 0;
	for (char *p = logbuf; (p = strstr(p, url)) != NULL; p += strlen(url))
		count++;
	assert(count == 1);
	assert(file_exists(keep_file) == 1);

	/* 5. Different URL gets its own cache entry and downloads */
	assert(unlink(dst_f) == 0);
	assert(run_process((char *[]){"./rice", "install", (char *)url2, dst_dir, NULL}) == RICE_OK);
	read_text(curl_log, logbuf, sizeof(logbuf));
	assert(strstr(logbuf, url2) != NULL);

	/* 6. Failed download and SIGINT-interrupted download leave no temp or cache files */
	assert(run_process((char *[]){"./rice", "install", "https://example.com/cache-test-fail.tar.gz", dst_dir, NULL}) != RICE_OK);
	pid_t pid = fork();
	assert(pid >= 0);
	if (pid == 0) {
		execl("./rice", "rice", "install", "https://example.com/cache-test-slow.tar.gz", dst_dir, (char *)NULL);
		_exit(127);
	}
	struct timespec ts = {0, 150000000L};
	nanosleep(&ts, NULL);
	kill(pid, SIGINT);
	int wst = 0;
	assert(waitpid(pid, &wst, 0) == pid);
	snprintf(clr_cmd, sizeof(clr_cmd), "ls '%s'/.rice-dl-* '%s'/rice-*cache-test-slow* 2>/dev/null | wc -l", cache_dir, cache_dir);
	char *chk_out = NULL;
	assert(run_process_capture((char *[]){"sh", "-c", clr_cmd, NULL}, &chk_out) == 0);
	assert(chk_out && atoi(chk_out) == 0);
	free(chk_out);

	/* 7. Corrupt cached archive is removed and re-downloaded */
	assert(unlink(dst_f) == 0);
	free(dst_f);
	snprintf(clr_cmd, sizeof(clr_cmd), "for f in '%s'/rice-*cache-test-pkg.tar.gz; do printf 'bad' > \"$f\"; done", cache_dir);
	assert(run_process((char *[]){"sh", "-c", clr_cmd, NULL}) == 0);
	assert(run_process(inst_ok) == RICE_OK);
	read_text(curl_log, logbuf, sizeof(logbuf));
	count = 0;
	for (char *p = logbuf; (p = strstr(p, url)) != NULL; p += strlen(url))
		count++;
	assert(count == 2);
	assert(file_exists(keep_file) == 1);

	unlink(keep_file);
	free(keep_file);
	snprintf(clr_cmd, sizeof(clr_cmd), "rm -f '%s'/rice-*cache-test*", cache_dir);
	assert(run_process((char *[]){"sh", "-c", clr_cmd, NULL}) == 0);
	if (saved_home) { setenv("HOME", saved_home, 1); free(saved_home); }
	if (saved_path) { setenv("PATH", saved_path, 1); free(saved_path); }
	free(new_path);
	free(curl_log);
	free(tgz);
	free(f1);
	free(dst_dir);
	free(src_dir);
	free(mock_curl);
	free(mockbin);
	free(home);
	rm_rf(root);
}

static void test_tar_archive_default_dest_and_edit_rollback(void)
{
	char tmpl[] = "/tmp/rice-tar-dst-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *src = path_join(root, "src");
	char *work = path_join(root, "work");
	assert(mkdir_p(src) == 0 && mkdir_p(work) == 0);
	char *sf = path_join(src, "hello.txt");
	write_text(sf, "hi-tar\n");

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	const char *exts[] = {"pkg1.tar.gz", "pkg2.tgz", "pkg3.tar.xz", "pkg4.tar.zst"};
	const char *dirs[] = {"pkg1", "pkg2", "pkg3", "pkg4"};
	const char *flags[] = {"-czf", "-czf", "-cJf", "--zstd -cf"};

	char cmd[2048];
	char buf[64];
	for (size_t i = 0; i < 4; i++) {
		char *arc = path_join(root, exts[i]);
		snprintf(cmd, sizeof(cmd), "tar %s '%s' -C '%s' .", flags[i], arc, src);
		assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == 0);

		snprintf(cmd, sizeof(cmd), "cd '%s' && '%s' install '%s'", work, rice_bin, arc);
		assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);

		char *out_rel = path_join(dirs[i], "hello.txt");
		char *out_path = path_join(work, out_rel);
		read_text(out_path, buf, sizeof(buf));
		assert(strcmp(buf, "hi-tar\n") == 0);
		free(out_rel);
		free(out_path);
		free(arc);
	}

	/* rice install -e: no leading space in manifest and transactional rollback on failure */
	char *ed_dir = path_join(root, "ed_src");
	char *ok_dst = path_join(root, "ed_ok");
	char *ro_dst = path_join(root, "ed_ro");
	assert(mkdir_p(ed_dir) == 0 && mkdir_p(ok_dst) == 0 && mkdir_p(ro_dst) == 0);
	char *ea = path_join(ed_dir, "a.txt");
	char *eb = path_join(ed_dir, "b.txt");
	write_text(ea, "new-a\n");
	write_text(eb, "new-b\n");

	char *existing_a = path_join(ok_dst, "a.txt");
	write_text(existing_a, "old-a\n");
	assert(chmod(ro_dst, 0555) == 0);

	char *fake_ed = path_join(root, "ed_check.sh");
	char *first_line_log = path_join(root, "first_line.txt");
	char ed_script[2048];
	snprintf(ed_script, sizeof(ed_script),
	         "#!/bin/sh\n"
	         "grep -v '^#' \"$1\" | grep -v '^$' | head -n 1 > '%s'\n"
	         "printf 'a.txt : %s/a.txt\\nb.txt : %s/b.txt\\n' > \"$1\"\n",
	         first_line_log, ok_dst, ro_dst);
	write_text(fake_ed, ed_script);
	assert(chmod(fake_ed, 0755) == 0);

	/* Ensure sudo is not found so writing to ro_dst fails and triggers rollback */
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	assert(setenv("PATH", "/bin:/usr/bin", 1) == 0);
	/* Use a subshell with PATH lacking sudo if /usr/bin/sudo exists: point PATH to empty dir with symlinks or fake failing sudo */
	char *nobin = path_join(root, "nobin");
	assert(mkdir_p(nobin) == 0);
	char *fail_sudo = path_join(nobin, "sudo");
	write_text(fail_sudo, "#!/bin/sh\nif [ \"$1\" = \"-v\" ]; then exit 0; fi\nexit 1\n");
	assert(chmod(fail_sudo, 0755) == 0);
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", nobin, old_path ? old_path : "");
	assert(setenv("PATH", new_path, 1) == 0);

	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | VISUAL='%s' '%s' install -e '%s'",
	         fake_ed, rice_bin, ed_dir);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) != RICE_OK);

	/* First non-comment line in generated manifest has no leading whitespace */
	char fline[128];
	read_text(first_line_log, fline, sizeof(fline));
	assert(fline[0] != ' ' && fline[0] != '\t');

	/* Rollback restored old-a and left no b.txt or temp/bak files */
	read_text(existing_a, buf, sizeof(buf));
	assert(strcmp(buf, "old-a\n") == 0);
	char *b_out = path_join(ro_dst, "b.txt");
	assert(file_exists(b_out) == 0);

	assert(chmod(ro_dst, 0755) == 0);
	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}
	free(b_out);
	free(fail_sudo);
	free(nobin);
	free(first_line_log);
	free(fake_ed);
	free(existing_a);
	free(eb);
	free(ea);
	free(ro_dst);
	free(ok_dst);
	free(ed_dir);
	free(rice_bin);
	free(sf);
	free(work);
	free(src);
	rm_rf(root);
}

static void test_install_privileged_destinations(void)
{
	char tmpl[] = "/tmp/rice-priv-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *bindir = path_join(root, "bin");
	char *src_dir = path_join(root, "src");
	char *writ_dst = path_join(root, "writable");
	char *priv_dst = path_join(root, "priv");
	assert(mkdir_p(bindir) == 0 && mkdir_p(src_dir) == 0 &&
	       mkdir_p(writ_dst) == 0 && mkdir_p(priv_dst) == 0);

	char *f1 = path_join(src_dir, "tool.sh");
	char *f2 = path_join(src_dir, "conf.txt");
	write_text(f1, "#!/bin/sh\necho hi\n");
	assert(chmod(f1, 0755) == 0);
	write_text(f2, "cfg=1\n");

	char *sudo_log = path_join(root, "sudo.log");
	char *sudo_mode = path_join(root, "sudo.mode");
	char *mock_sudo = path_join(bindir, "sudo");
	char sudo_script[4096];
	snprintf(sudo_script, sizeof(sudo_script),
	         "#!/bin/sh\n"
	         "echo \"$*\" >> '%s'\n"
	         "mode=$(cat '%s' 2>/dev/null || echo ok)\n"
	         "if [ \"$1\" = \"-v\" ]; then\n"
	         "  [ \"$mode\" = \"auth_fail\" ] && exit 1\n"
	         "  exit 0\n"
	         "fi\n"
	         "if [ \"$mode\" = \"fail_second\" ]; then\n"
	         "  case \"$*\" in\n"
	         "    *rice-priv-cp*)\n"
	         "      cnt_file='%s/cp.cnt'\n"
	         "      c=$(cat \"$cnt_file\" 2>/dev/null || echo 0)\n"
	         "      c=$((c + 1))\n"
	         "      echo \"$c\" > \"$cnt_file\"\n"
	         "      if [ \"$c\" -ge 2 ]; then\n"
	         "        exit 1\n"
	         "      fi\n"
	         "      ;;\n"
	         "  esac\n"
	         "fi\n"
	         "find '%s' -type d -exec chmod u+w {} +\n"
	         "\"$@\"\n"
	         "rc=$?\n"
	         "find '%s' -type d -exec chmod 0555 {} +\n"
	         "exit $rc\n",
	         sudo_log, sudo_mode, root, priv_dst, priv_dst);
	write_text(mock_sudo, sudo_script);
	assert(chmod(mock_sudo, 0755) == 0);

	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", bindir, old_path ? old_path : "");
	assert(setenv("PATH", new_path, 1) == 0);

	/* 1. Writable destination must NOT invoke sudo */
	write_text(sudo_mode, "ok");
	assert(run_process((char *[]){"./rice", "install", f1, writ_dst, NULL}) == RICE_OK);
	assert(file_exists(sudo_log) == 0);

	/* 2. Privileged single-file destination uses sudo -v + sudo fs op and preserves 0755 */
	assert(chmod(priv_dst, 0555) == 0);
	char *priv_tool = path_join(priv_dst, "nested/tool.sh");
	assert(run_process((char *[]){"./rice", "install", f1, priv_tool, NULL}) == RICE_OK);
	assert(file_exists(sudo_log) == 1);
	struct stat st;
	assert(lstat(priv_tool, &st) == 0 && (st.st_mode & 0777) == 0755);
	char buf[128];
	read_text(priv_tool, buf, sizeof(buf));
	assert(strcmp(buf, "#!/bin/sh\necho hi\n") == 0);

	/* Verify rice itself was never rerun under sudo */
	char log_buf[4096];
	read_text(sudo_log, log_buf, sizeof(log_buf));
	assert(strstr(log_buf, "-v") != NULL);
	assert(strstr(log_buf, "./rice") == NULL);

	/* 3. Authentication failure aborts cleanly without touching destination */
	write_text(sudo_mode, "auth_fail");
	char *priv_f2 = path_join(priv_dst, "conf.txt");
	assert(run_process((char *[]){"./rice", "install", f2, priv_f2, NULL}) == RICE_ERR_CANCEL);
	assert(file_exists(priv_f2) == 0);

	/* 4. Partial-install failure rolls back existing file and leaves no temp/bak files */
	write_text(sudo_mode, "ok");
	char *priv_dir2 = path_join(priv_dst, "pkg");
	assert(run_process((char *[]){"./rice", "install", src_dir, priv_dir2, NULL}) == RICE_OK);
	char *installed_conf = path_join(priv_dir2, "conf.txt");
	read_text(installed_conf, buf, sizeof(buf));
	assert(strcmp(buf, "cfg=1\n") == 0);

	/* Update src_dir/conf.txt and fail during 2nd file copy in priv_dir2 */
	write_text(f2, "cfg=2\n");
	write_text(sudo_mode, "fail_second");
	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "printf 'y\\ny\\n' | '%s' install '%s' '%s'",
	         rice_bin, src_dir, priv_dir2);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) != RICE_OK);
	read_text(installed_conf, buf, sizeof(buf));
	assert(strcmp(buf, "cfg=1\n") == 0);

	{
		char ucmd[512];
		snprintf(ucmd, sizeof(ucmd), "find '%s' -type d -exec chmod 0755 {} +", priv_dst);
		assert(run_process((char *[]){"sh", "-c", ucmd, NULL}) == 0);
	}
	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}
	free(rice_bin);
	free(installed_conf);
	free(priv_dir2);
	free(priv_f2);
	free(priv_tool);
	free(mock_sudo);
	free(sudo_mode);
	free(sudo_log);
	free(f2);
	free(f1);
	free(priv_dst);
	free(writ_dst);
	free(src_dir);
	free(bindir);
	rm_rf(root);
}

static void test_install_batch_eof_mode(void)
{
	char tmpl[] = "/tmp/rice-batch-eof-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *bindir = path_join(root, "bin");
	char *work = path_join(root, "work");
	char *src1 = path_join(root, "src1.txt");
	char *src2 = path_join(root, "src2.txt");
	assert(mkdir_p(bindir) == 0 && mkdir_p(work) == 0);
	write_text(src1, "url-one\n");
	write_text(src2, "url-two\n");

	char *fake_curl = path_join(bindir, "curl");
	char *curl_log = path_join(root, "curl.log");
	char script[2048];
	snprintf(script, sizeof(script),
	         "#!/bin/sh\n"
	         "out=''\n"
	         "url=''\n"
	         "while [ $# -gt 0 ]; do\n"
	         "  case \"$1\" in\n"
	         "    -o) out=\"$2\"; shift 2;;\n"
	         "    --) url=\"$2\"; break;;\n"
	         "    *) url=\"$1\"; shift;;\n"
	         "  esac\n"
	         "done\n"
	         "echo \"$url\" >> '%s'\n"
	         "case \"$url\" in\n"
	         "  *one.txt) cp '%s' \"$out\";;\n"
	         "  *two.txt) cp '%s' \"$out\";;\n"
	         "  *fail.txt) exit 22;;\n"
	         "  *) exit 22;;\n"
	         "esac\n",
	         curl_log, src1, src2);
	write_text(fake_curl, script);
	assert(chmod(fake_curl, 0755) == 0);

	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	char new_path[2200];
	snprintf(new_path, sizeof(new_path), "%s:%s", bindir, old_path ? old_path : "");
	assert(setenv("PATH", new_path, 1) == 0);

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	/* 1. Empty / comment-only input exits 0 without invoking curl */
	char cmd[4096];
	snprintf(cmd, sizeof(cmd), "cd '%s' && printf '\\n# comment\\n   \\n' | '%s' i",
	         work, rice_bin);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) == RICE_OK);
	assert(file_exists(curl_log) == 0);

	/* 2. Multiple URLs collected until EOF, then installed sequentially with progress */
	snprintf(cmd, sizeof(cmd),
	         "cd '%s' && printf 'https://example.com/one.txt\\nhttps://example.com/two.txt\\n' | '%s' i",
	         work, rice_bin);
	char *out = NULL, *err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_OK);
	assert(out && strstr(out, "Installing 2 source(s)") != NULL);
	assert(strstr(out, "[1/2]") != NULL && strstr(out, "[2/2]") != NULL);
	assert(strstr(out, "Installed 2 source(s)") != NULL);
	free(out);
	free(err);

	char *dst1 = path_join(work, "one.txt");
	char *dst2 = path_join(work, "two.txt");
	char buf[64];
	read_text(dst1, buf, sizeof(buf));
	assert(strcmp(buf, "url-one\n") == 0);
	read_text(dst2, buf, sizeof(buf));
	assert(strcmp(buf, "url-two\n") == 0);

	/* 3. Invalid entry + failing download do not prevent remaining valid URLs from installing */
	unlink(dst1);
	unlink(dst2);
	snprintf(cmd, sizeof(cmd),
	         "cd '%s' && printf 'https://example.com/one.txt\\n./nonexistent-bad-entry\\nhttps://example.com/fail.txt\\nhttps://example.com/two.txt\\n' | '%s' i",
	         work, rice_bin);
	assert(run_process((char *[]){"sh", "-c", cmd, NULL}) != RICE_OK);
	assert(file_exists(dst1) == 1);
	assert(file_exists(dst2) == 1);

	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}
	free(dst2);
	free(dst1);
	free(rice_bin);
	free(curl_log);
	free(fake_curl);
	free(src2);
	free(src1);
	free(work);
	free(bindir);
	rm_rf(root);
}

static int count_substr(const char *haystack, const char *needle)
{
	if (!haystack || !needle || needle[0] == '\0')
		return 0;
	int n = 0;
	size_t nlen = strlen(needle);
	for (const char *p = haystack; (p = strstr(p, needle)) != NULL; p += nlen)
		n++;
	return n;
}

static void test_install_dir_overwrite(void)
{
	char tmpl[] = "/tmp/rice-dir-overwrite-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *src_chrome = path_join(root, "src/chrome");
	char *src_sub = path_join(src_chrome, "sub");
	char *dst_chrome = path_join(root, "dst/chrome");
	char *dst_sub = path_join(dst_chrome, "sub");
	assert(mkdir_p(src_sub) == 0 && mkdir_p(dst_sub) == 0);

	char *s1 = path_join(src_chrome, "userChrome.css");
	char *s2 = path_join(src_sub, "extra.css");
	char *s3 = path_join(src_chrome, "newfile.css");
	write_text(s1, "new-user\n");
	write_text(s2, "new-extra\n");
	write_text(s3, "brand-new\n");

	char *d1 = path_join(dst_chrome, "userChrome.css");
	char *d2 = path_join(dst_sub, "extra.css");
	char *d3 = path_join(dst_chrome, "newfile.css");
	char *d_keep = path_join(dst_chrome, "keep.css");
	write_text(d1, "old-user\n");
	write_text(d2, "old-extra\n");
	write_text(d_keep, "keep-me\n");

	char *rice_bin = path_normalize("./rice");
	assert(rice_bin != NULL);

	char expected_prompt[1024];
	snprintf(expected_prompt, sizeof(expected_prompt), "Overwrite '%s/'? [y/N]", dst_chrome);

	/* 1. Declining directory overwrite prompts once and skips entire directory */
	char cmd[2048];
	snprintf(cmd, sizeof(cmd), "printf 'n\\n' | '%s' i '%s' '%s'",
	         rice_bin, src_chrome, dst_chrome);
	char *out = NULL, *err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_ERR_CANCEL);
	assert(err && count_substr(err, "Overwrite ") == 1);
	assert(strstr(err, expected_prompt) != NULL);
	free(out);
	free(err);

	char buf[64];
	read_text(d1, buf, sizeof(buf));
	assert(strcmp(buf, "old-user\n") == 0);
	read_text(d2, buf, sizeof(buf));
	assert(strcmp(buf, "old-extra\n") == 0);
	read_text(d_keep, buf, sizeof(buf));
	assert(strcmp(buf, "keep-me\n") == 0);
	assert(file_exists(d3) == 0);

	/* 2. Confirming directory overwrite prompts once and overwrites recursively */
	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | '%s' i '%s' '%s'",
	         rice_bin, src_chrome, dst_chrome);
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_OK);
	assert(err && count_substr(err, "Overwrite ") == 1);
	assert(strstr(err, expected_prompt) != NULL);
	free(out);
	free(err);

	read_text(d1, buf, sizeof(buf));
	assert(strcmp(buf, "new-user\n") == 0);
	read_text(d2, buf, sizeof(buf));
	assert(strcmp(buf, "new-extra\n") == 0);
	read_text(d3, buf, sizeof(buf));
	assert(strcmp(buf, "brand-new\n") == 0);
	read_text(d_keep, buf, sizeof(buf));
	assert(strcmp(buf, "keep-me\n") == 0);

	/* 3. Existing directory with no conflicts installs without prompting */
	char *dst_noconf = path_join(root, "dst_noconf");
	assert(mkdir_p(dst_noconf) == 0);
	char *nc_keep = path_join(dst_noconf, "unrelated.txt");
	write_text(nc_keep, "stay\n");
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){rice_bin, "i", src_chrome, dst_noconf, NULL}, &out, &err) == RICE_OK);
	assert(!err || count_substr(err, "Overwrite ") == 0);
	free(out);
	free(err);
	read_text(nc_keep, buf, sizeof(buf));
	assert(strcmp(buf, "stay\n") == 0);
	char *nc_d1 = path_join(dst_noconf, "userChrome.css");
	read_text(nc_d1, buf, sizeof(buf));
	assert(strcmp(buf, "new-user\n") == 0);

	/* 4. Per-file overwrite prompt still has no trailing slash */
	snprintf(cmd, sizeof(cmd), "printf 'n\\n' | '%s' i '%s' '%s'",
	         rice_bin, s1, nc_d1);
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_ERR_CANCEL);
	char expected_file_prompt[1024];
	snprintf(expected_file_prompt, sizeof(expected_file_prompt), "Overwrite '%s'? [y/N]", nc_d1);
	assert(err && count_substr(err, "Overwrite ") == 1);
	assert(strstr(err, expected_file_prompt) != NULL);
	free(out);
	free(err);

	/* 5. Confirming a file over an existing directory replaces it */
	char *td_dir = path_join(root, "type_file_over_dir");
	char *td_child = path_join(td_dir, "userChrome.css");
	char *td_old = path_join(td_child, "old.txt");
	assert(mkdir_p(td_child) == 0);
	write_text(td_old, "old-dir\n");

	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | '%s' i '%s' '%s'",
	         rice_bin, s1, td_dir);
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_OK);
	assert(err && count_substr(err, "Overwrite ") == 1);
	free(out);
	free(err);
	read_text(td_child, buf, sizeof(buf));
	assert(strcmp(buf, "new-user\n") == 0);
	assert(file_exists(td_old) == 0);

	/* 6. Confirming a directory over an existing file replaces it */
	char *td_file = path_join(root, "type_dir_over_file");
	write_text(td_file, "old-file\n");
	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | '%s' i '%s' '%s'",
	         rice_bin, src_chrome, td_file);
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_OK);
	assert(err && count_substr(err, "Overwrite ") == 1);
	free(out);
	free(err);
	struct stat td_st;
	assert(stat(td_file, &td_st) == 0 && S_ISDIR(td_st.st_mode));
	char *td_new = path_join(td_file, "userChrome.css");
	read_text(td_new, buf, sizeof(buf));
	assert(strcmp(buf, "new-user\n") == 0);

	/* 7. Confirming replacement of a nested file by a directory */
	char *td_nested = path_join(root, "type_nested");
	char *td_subfile = path_join(td_nested, "sub");
	assert(mkdir_p(td_nested) == 0);
	write_text(td_subfile, "old-sub-file\n");
	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | '%s' i '%s' '%s'",
	         rice_bin, src_chrome, td_nested);
	out = NULL;
	err = NULL;
	assert(run_process_io((char *[]){"sh", "-c", cmd, NULL}, &out, &err) == RICE_OK);
	assert(err && count_substr(err, "Overwrite ") == 1);
	free(out);
	free(err);
	assert(stat(td_subfile, &td_st) == 0 && S_ISDIR(td_st.st_mode));
	char *td_subextra = path_join(td_subfile, "extra.css");
	read_text(td_subextra, buf, sizeof(buf));
	assert(strcmp(buf, "new-extra\n") == 0);

	free(td_subextra);
	free(td_subfile);
	free(td_nested);
	free(td_new);
	free(td_file);
	free(td_old);
	free(td_child);
	free(td_dir);
	free(nc_d1);
	free(nc_keep);
	free(dst_noconf);
	free(rice_bin);
	free(d_keep);
	free(d3);
	free(d2);
	free(d1);
	free(s3);
	free(s2);
	free(s1);
	free(dst_sub);
	free(dst_chrome);
	free(src_sub);
	free(src_chrome);
	rm_rf(root);
}

int main(void)
{
	char tmpl[] = "/tmp/rice-p5-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *src_dir = path_join(root, "src");
	char *dst_dir = path_join(root, "dst");
	char *sub_dir = path_join(src_dir, "nested");
	assert(mkdir_p(sub_dir) == 0);
	assert(mkdir_p(dst_dir) == 0);

	char *f1 = path_join(src_dir, "hello.txt");
	char *f2 = path_join(sub_dir, "deep.txt");
	write_text(f1, "hello-v1\n");
	write_text(f2, "deep-v1\n");

	/* Local file install */
	char *inst_f[] = {"./rice", "i", f1, dst_dir, NULL};
	assert(run_process(inst_f) == RICE_OK);
	char *dst_f1 = path_join(dst_dir, "hello.txt");
	char buf[64];
	read_text(dst_f1, buf, sizeof(buf));
	assert(strcmp(buf, "hello-v1\n") == 0);

	/* Overwrite decline preserves existing file */
	write_text(f1, "hello-v2\n");
	char cmd_buf[2048];
	snprintf(cmd_buf, sizeof(cmd_buf), "printf 'n\\n' | ./rice install '%s' '%s'", f1, dst_dir);
	char *sh_no[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(sh_no) == RICE_ERR_CANCEL);
	read_text(dst_f1, buf, sizeof(buf));
	assert(strcmp(buf, "hello-v1\n") == 0);

	/* Overwrite accept replaces atomically */
	snprintf(cmd_buf, sizeof(cmd_buf), "printf 'y\\n' | ./rice install '%s' '%s'", f1, dst_dir);
	char *sh_yes[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(sh_yes) == RICE_OK);
	read_text(dst_f1, buf, sizeof(buf));
	assert(strcmp(buf, "hello-v2\n") == 0);

	/* Valid tar.gz and zip archives */
	char *tgz = path_join(root, "good.tar.gz");
	char *zipf = path_join(root, "good.zip");
	char *dst_arc = path_join(root, "dst_arc");
	char *dst_zip = path_join(root, "dst_zip");
	assert(mkdir_p(dst_arc) == 0 && mkdir_p(dst_zip) == 0);

	snprintf(cmd_buf, sizeof(cmd_buf), "tar -czf '%s' -C '%s' .", tgz, src_dir);
	char *mk_tgz[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(mk_tgz) == 0);

	char *inst_tgz[] = {"./rice", "install", tgz, dst_arc, NULL};
	assert(run_process(inst_tgz) == RICE_OK);
	char *arc_deep = path_join(dst_arc, "nested/deep.txt");
	read_text(arc_deep, buf, sizeof(buf));
	assert(strcmp(buf, "deep-v1\n") == 0);
	free(arc_deep);

	snprintf(cmd_buf, sizeof(cmd_buf),
	         "python3 -c \"import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'w'); z.writestr('a/b.txt','zip-ok')\" '%s'",
	         zipf);
	char *mk_zip[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(mk_zip) == 0);
	char *inst_zip[] = {"./rice", "install", zipf, dst_zip, NULL};
	assert(run_process(inst_zip) == RICE_OK);
	char *zip_b = path_join(dst_zip, "a/b.txt");
	read_text(zip_b, buf, sizeof(buf));
	assert(strcmp(buf, "zip-ok") == 0);
	free(zip_b);

	/* Unsafe archives: traversal, absolute path, escaping symlink, hardlink, duplicate */
	char *bad_tgz = path_join(root, "bad.tar.gz");
	char *ext_tmp = path_join(root, "ext_tmp");
	assert(mkdir_p(ext_tmp) == 0);

	const char *py_bad_tar =
		"import tarfile, io, sys\n"
		"mode = sys.argv[2]\n"
		"with tarfile.open(sys.argv[1], 'w:gz') as tf:\n"
		"  if mode == 'traversal':\n"
		"    ti = tarfile.TarInfo('../evil.txt'); ti.size = 1\n"
		"    tf.addfile(ti, io.BytesIO(b'x'))\n"
		"  elif mode == 'abs':\n"
		"    ti = tarfile.TarInfo('/tmp/evil.txt'); ti.size = 1\n"
		"    tf.addfile(ti, io.BytesIO(b'x'))\n"
		"  elif mode == 'symlink':\n"
		"    ti = tarfile.TarInfo('sub/lnk'); ti.type = tarfile.SYMTYPE; ti.linkname = '../../etc/passwd'\n"
		"    tf.addfile(ti)\n"
		"  elif mode == 'hardlink_missing':\n"
		"    hl = tarfile.TarInfo('b'); hl.type = tarfile.LNKTYPE; hl.linkname = 'missing'\n"
		"    tf.addfile(hl)\n"
		"  elif mode == 'hardlink_trav':\n"
		"    hl = tarfile.TarInfo('b'); hl.type = tarfile.LNKTYPE; hl.linkname = '../outside'\n"
		"    tf.addfile(hl)\n"
		"  elif mode == 'hardlink_abs':\n"
		"    hl = tarfile.TarInfo('b'); hl.type = tarfile.LNKTYPE; hl.linkname = '/etc/passwd'\n"
		"    tf.addfile(hl)\n"
		"  elif mode == 'hardlink_sym':\n"
		"    ti = tarfile.TarInfo('a'); ti.size = 1; tf.addfile(ti, io.BytesIO(b'x'))\n"
		"    sy = tarfile.TarInfo('s'); sy.type = tarfile.SYMTYPE; sy.linkname = 'a'; tf.addfile(sy)\n"
		"    hl = tarfile.TarInfo('b'); hl.type = tarfile.LNKTYPE; hl.linkname = 's'\n"
		"    tf.addfile(hl)\n"
		"  elif mode == 'dup':\n"
		"    ti = tarfile.TarInfo('a.txt'); ti.size = 1; tf.addfile(ti, io.BytesIO(b'x'))\n"
		"    ti2 = tarfile.TarInfo('a.txt'); ti2.size = 1; tf.addfile(ti2, io.BytesIO(b'y'))\n"
		"  elif mode == 'arrow':\n"
		"    ti = tarfile.TarInfo('a -> safe'); ti.type = tarfile.SYMTYPE; ti.linkname = '../../etc/passwd'\n"
		"    tf.addfile(ti)\n";

	const char *modes[] = {"traversal", "abs", "symlink", "hardlink_missing",
	                       "hardlink_trav", "hardlink_abs", "hardlink_sym", "dup", "arrow"};
	for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		snprintf(cmd_buf, sizeof(cmd_buf), "python3 -c \"%s\" '%s' '%s'", py_bad_tar, bad_tgz, modes[i]);
		char *mk_bad[] = {"sh", "-c", cmd_buf, NULL};
		assert(run_process(mk_bad) == 0);
		assert(archive_validate_and_extract(bad_tgz, ext_tmp) == RICE_ERR_SOURCE);
	}

	/* Safe tar.xz with ..folder, ..data, and intra-archive hardlink (bash-completion layout) */
	char *bc_txz = path_join(root, "bc-like.tar.xz");
	char *bc_ext = path_join(root, "bc_ext");
	assert(mkdir_p(bc_ext) == 0);
	snprintf(cmd_buf, sizeof(cmd_buf),
	         "python3 -c \"import tarfile,io,sys; tf=tarfile.open(sys.argv[1],'w:xz'); "
	         "d=tarfile.TarInfo('pkg/dotdot/..folder'); d.type=tarfile.DIRTYPE; tf.addfile(d); "
	         "f=tarfile.TarInfo('pkg/dotdot/..data'); f.size=2; tf.addfile(f,io.BytesIO(b'ok')); "
	         "h=tarfile.TarInfo('pkg/dotdot/..2016_02_01'); h.type=tarfile.LNKTYPE; h.linkname='pkg/dotdot/..data'; tf.addfile(h); "
	         "tf.close()\" '%s'",
	         bc_txz);
	assert(run_process((char *[]){"sh", "-c", cmd_buf, NULL}) == 0);
	assert(archive_validate_and_extract(bc_txz, bc_ext) == RICE_OK);
	char *hl_out = path_join(bc_ext, "pkg/dotdot/..2016_02_01");
	assert(file_exists(hl_out) == 1);
	free(hl_out);
	free(bc_ext);
	free(bc_txz);

	/* Bad zip with .. traversal and duplicate entry */
	char *bad_zip = path_join(root, "bad.zip");
	snprintf(cmd_buf, sizeof(cmd_buf),
	         "python3 -c \"import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'w'); z.writestr('../evil.txt','x')\" '%s'",
	         bad_zip);
	char *mk_bzip[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(mk_bzip) == 0);
	assert(archive_validate_and_extract(bad_zip, ext_tmp) == RICE_ERR_SOURCE);

	snprintf(cmd_buf, sizeof(cmd_buf),
	         "python3 -c \"import zipfile,sys; z=zipfile.ZipFile(sys.argv[1],'w'); z.writestr('a.txt','x'); z.writestr('a.txt','y')\" '%s'",
	         bad_zip);
	char *mk_dzip[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(mk_dzip) == 0);
	assert(archive_validate_and_extract(bad_zip, ext_tmp) == RICE_ERR_SOURCE);

	/* Stdin batch mode */
	char *batch_dst = path_join(root, "batch_dst");
	assert(mkdir_p(batch_dst) == 0);
	snprintf(cmd_buf, sizeof(cmd_buf),
	         "printf '# comment\\n\\n%s %s\\n' | ./rice install", f2, batch_dst);
	char *batch_sh[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(batch_sh) == RICE_OK);
	char *batch_f2 = path_join(batch_dst, "deep.txt");
	read_text(batch_f2, buf, sizeof(buf));
	assert(strcmp(buf, "deep-v1\n") == 0);

	/* Stdin batch overwrite without /dev/tty fails safely without consuming piped lines */
	snprintf(cmd_buf, sizeof(cmd_buf),
	         "python3 -c \"import subprocess,sys; "
	         "r=subprocess.run(['./rice','install'],input='%s %s\\n%s %s\\n',text=True,start_new_session=True); "
	         "sys.exit(0 if r.returncode != 0 else 1)\"",
	         f2, batch_dst, f1, batch_dst);
	char *batch_notty[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(batch_notty) == 0);
	char *batch_f1 = path_join(batch_dst, "hello.txt");
	assert(file_exists(batch_f1) == 1);
	unlink(batch_f1);
	free(batch_f1);

	/* Git repository subpath pointing to a symlink is rejected */
	char *sym_repo = path_join(root, "sym_repo");
	char *sym_home = path_join(root, "sym_home");
	char *sym_secret = path_join(root, "secret.txt");
	char *sym_out = path_join(root, "sym_out.txt");
	assert(mkdir_p(sym_repo) == 0 && mkdir_p(sym_home) == 0);
	write_text(sym_secret, "top-secret\n");
	snprintf(cmd_buf, sizeof(cmd_buf),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "ln -s '%s' '%s/evil' && git -C '%s' add evil && "
	         "git -C '%s' commit -m sym",
	         sym_repo, sym_repo, sym_repo, sym_secret, sym_repo, sym_repo, sym_repo);
	char *mk_sym[] = {"sh", "-c", cmd_buf, NULL};
	assert(run_process(mk_sym) == 0);

	char *gitcfg = path_join(sym_home, ".gitconfig");
	FILE *gcf = fopen(gitcfg, "w");
	assert(gcf != NULL);
	fprintf(gcf, "[url \"file://%s\"]\n\tinsteadOf = https://github.com/test/symrepo.git\n", sym_repo);
	fclose(gcf);
	assert(setenv("HOME", sym_home, 1) == 0);

	char *inst_sym[] = {"./rice", "install", "https://github.com/test/symrepo/blob/main/evil", sym_out, NULL};
	assert(run_process(inst_sym) == RICE_ERR_SOURCE);
	assert(file_exists(sym_out) == 0);
	free(gitcfg);
	free(sym_out);
	free(sym_secret);
	free(sym_home);
	free(sym_repo);

	/* Bare-repository package installation (directory, file, multiple matches, missing, partial clone) */
	char *pkg_rem = path_join(root, "pkg_rem");
	char *pkg_seed = path_join(root, "pkg_seed");
	char *pkg_home = path_join(root, "pkg_home");
	assert(mkdir_p(pkg_rem) == 0 && mkdir_p(pkg_seed) == 0 && mkdir_p(pkg_home) == 0);

	char *mk_pr[] = {"git", "init", "--bare", pkg_rem, NULL};
	assert(run_process(mk_pr) == 0);
	char *af1[] = {"git", "--git-dir", pkg_rem, "config", "uploadpack.allowFilter", "true", NULL};
	char *af2[] = {"git", "--git-dir", pkg_rem, "config", "uploadpack.allowAnySHA1InWant", "true", NULL};
	assert(run_process(af1) == 0 && run_process(af2) == 0);

	char *s_tmux = path_join(pkg_seed, ".config/tmux");
	char *s_a = path_join(pkg_seed, "a");
	char *s_b = path_join(pkg_seed, "b");
	char *s_unreq = path_join(pkg_seed, "unrequested");
	assert(mkdir_p(s_tmux) == 0 && mkdir_p(s_a) == 0 && mkdir_p(s_b) == 0 && mkdir_p(s_unreq) == 0);

	char *p_tm1 = path_join(s_tmux, "tmux.conf");
	char *p_tm2 = path_join(s_tmux, "plugins.conf");
	char *p_zsh = path_join(pkg_seed, ".zshrc");
	char *p_ta = path_join(s_a, "theme.conf");
	char *p_tb = path_join(s_b, "theme.conf");
	char *p_sec = path_join(s_unreq, "secret.txt");
	write_text(p_tm1, "set -g mouse on\n");
	write_text(p_tm2, "# plugins\n");
	write_text(p_zsh, "export EDITOR=vi\n");
	write_text(p_ta, "theme=a\n");
	write_text(p_tb, "theme=b\n");
	write_text(p_sec, "unrequested-blob\n");

	char seed_cmd[2048];
	snprintf(seed_cmd, sizeof(seed_cmd),
	         "git -C '%s' init -b main && git -C '%s' config user.name T && "
	         "git -C '%s' config user.email t@e && "
	         "git -C '%s' add . && git -C '%s' commit -m seed && "
	         "git -C '%s' push '%s' HEAD:main && "
	         "git --git-dir='%s' symbolic-ref HEAD refs/heads/main",
	         pkg_seed, pkg_seed, pkg_seed, pkg_seed, pkg_seed, pkg_seed, pkg_rem, pkg_rem);
	char *seed_sh[] = {"sh", "-c", seed_cmd, NULL};
	assert(run_process(seed_sh) == 0);

	assert(setenv("HOME", pkg_home, 1) == 0);
	char *init_pr[] = {"./rice", "init", pkg_rem, NULL};
	assert(run_process(init_pr) == RICE_OK);

	/* 1. Directory match: rice i tmux -> ~/.config/tmux/... */
	char *inst_tmux[] = {"./rice", "i", "tmux", NULL};
	assert(run_process(inst_tmux) == RICE_OK);
	char *h_tm1 = path_join(pkg_home, ".config/tmux/tmux.conf");
	char *h_tm2 = path_join(pkg_home, ".config/tmux/plugins.conf");
	read_text(h_tm1, buf, sizeof(buf));
	assert(strcmp(buf, "set -g mouse on\n") == 0);
	read_text(h_tm2, buf, sizeof(buf));
	assert(strcmp(buf, "# plugins\n") == 0);

	/* Partial clone: unrequested blob is still missing (?) */
	char *pkg_rice = path_join(pkg_home, ".rice");
	char *miss_argv[] = {"git", "--git-dir", pkg_rice, "rev-list", "--objects", "--all", "--missing=print", NULL};
	char *miss_out = NULL;
	assert(run_process_capture(miss_argv, &miss_out) == 0 && miss_out && strchr(miss_out, '?') != NULL);
	free(miss_out);
	free(pkg_rice);

	/* 2. File match with conflict: declining preserves .zshrc; confirming backs up to .bak and overwrites */
	char *h_zsh = path_join(pkg_home, ".zshrc");
	write_text(h_zsh, "local-zshrc\n");
	char *zsh_no[] = {"sh", "-c", "printf 'n\\n' | ./rice i .zshrc", NULL};
	assert(run_process(zsh_no) != RICE_OK);
	read_text(h_zsh, buf, sizeof(buf));
	assert(strcmp(buf, "local-zshrc\n") == 0);
	char *zsh_yes[] = {"sh", "-c", "printf 'y\\n' | ./rice i .zshrc", NULL};
	assert(run_process(zsh_yes) == RICE_OK);
	read_text(h_zsh, buf, sizeof(buf));
	assert(strcmp(buf, "export EDITOR=vi\n") == 0);
	char *h_zsh_bak = path_join(pkg_home, ".zshrc.bak");
	read_text(h_zsh_bak, buf, sizeof(buf));
	assert(strcmp(buf, "local-zshrc\n") == 0);
	free(h_zsh_bak);

	/* 3. Multiple matches: ambiguous, list matching filenames, install nothing, no interactive selection */
	char *multi_argv[] = {"./rice", "i", "theme.conf", NULL};
	char *multi_out = NULL, *multi_err = NULL;
	assert(run_process_io(multi_argv, &multi_out, &multi_err) != RICE_OK);
	assert(multi_err && strstr(multi_err, "ambiguous") != NULL);
	assert(strstr(multi_err, "a/theme.conf") != NULL && strstr(multi_err, "b/theme.conf") != NULL);
	free(multi_out);
	free(multi_err);
	char *h_ta = path_join(pkg_home, "a/theme.conf");
	char *h_tb = path_join(pkg_home, "b/theme.conf");
	assert(file_exists(h_ta) == 0);
	assert(file_exists(h_tb) == 0);

	/* 4. Missing name returns RICE_ERR_SOURCE */
	char *inst_miss[] = {"./rice", "i", "no-such-pkg", NULL};
	assert(run_process(inst_miss) == RICE_ERR_SOURCE);

	/* 5. External repo install (-r / --repo) without rice init */
	{
		char *ext_home = path_join(root, "ext_pkg_home");
		assert(mkdir_p(ext_home) == 0);
		assert(setenv("HOME", ext_home, 1) == 0);
		char *ext_rice = path_join(ext_home, ".rice");
		assert(file_exists(ext_rice) == 0);

		/* Invalid -r / -b invocations */
		assert(run_process((char *[]){"./rice", "i", "-r", pkg_rem, NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "-e", "tmux", "-r", pkg_rem, NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "tmux", ext_home, "-r", pkg_rem, NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-r", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-b", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-r", pkg_rem, "-b", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-r", pkg_rem, "-b", "no-such-branch", NULL}) == RICE_ERR_SOURCE);

		/* Push a secondary branch 'alt' and install tmux from it with -b */
		char alt_cmd[2048];
		snprintf(alt_cmd, sizeof(alt_cmd),
		         "git -C '%s' checkout -b alt && "
		         "printf 'set -g mouse off\\n' > '%s/.config/tmux/tmux.conf' && "
		         "git -C '%s' commit -am alt && git -C '%s' push '%s' alt",
		         pkg_seed, pkg_seed, pkg_seed, pkg_seed, pkg_rem);
		assert(run_process((char *[]){"sh", "-c", alt_cmd, NULL}) == 0);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-r", pkg_rem, "--branch", "alt", NULL}) == RICE_OK);
		char *eh_tm1_alt = path_join(ext_home, ".config/tmux/tmux.conf");
		char *eh_tm2_alt = path_join(ext_home, ".config/tmux/plugins.conf");
		read_text(eh_tm1_alt, buf, sizeof(buf));
		assert(strcmp(buf, "set -g mouse off\n") == 0);
		unlink(eh_tm1_alt);
		unlink(eh_tm2_alt);
		free(eh_tm2_alt);
		free(eh_tm1_alt);

		/* rice i tmux -b alt on initialized ~/.rice works without switching HEAD */
		assert(setenv("HOME", pkg_home, 1) == 0);
		unlink(h_tm1);
		unlink(h_tm2);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-b", "alt", NULL}) == RICE_OK);
		read_text(h_tm1, buf, sizeof(buf));
		assert(strcmp(buf, "set -g mouse off\n") == 0);
		assert(run_process((char *[]){"./rice", "i", "tmux", "-b", "no-such-branch", NULL}) == RICE_ERR_SOURCE);
		assert(setenv("HOME", ext_home, 1) == 0);

		/* Install only tmux from external repo without .rice */
		assert(run_process((char *[]){"./rice", "i", "tmux", "-r", pkg_rem, NULL}) == RICE_OK);
		assert(file_exists(ext_rice) == 0);
		char *eh_tm1 = path_join(ext_home, ".config/tmux/tmux.conf");
		char *eh_tm2 = path_join(ext_home, ".config/tmux/plugins.conf");
		char *eh_zsh = path_join(ext_home, ".zshrc");
		read_text(eh_tm1, buf, sizeof(buf));
		assert(strcmp(buf, "set -g mouse on\n") == 0);
		assert(file_exists(eh_tm2) == 1);
		assert(file_exists(eh_zsh) == 0);

		/* Overwrite prompt + backup with --repo */
		write_text(eh_zsh, "local-ext-zsh\n");
		char ext_cmd[1024];
		snprintf(ext_cmd, sizeof(ext_cmd), "printf 'y\\n' | ./rice i .zshrc --repo '%s'", pkg_rem);
		assert(run_process((char *[]){"sh", "-c", ext_cmd, NULL}) == RICE_OK);
		read_text(eh_zsh, buf, sizeof(buf));
		assert(strcmp(buf, "export EDITOR=vi\n") == 0);
		char *eh_zsh_bak = path_join(ext_home, ".zshrc.bak");
		read_text(eh_zsh_bak, buf, sizeof(buf));
		assert(strcmp(buf, "local-ext-zsh\n") == 0);
		assert(file_exists(ext_rice) == 0);

		free(eh_zsh_bak);
		free(eh_zsh);
		free(eh_tm2);
		free(eh_tm1);
		free(ext_rice);
		free(ext_home);
	}

	free(h_tb);
	free(h_ta);
	free(h_zsh);
	free(h_tm2);
	free(h_tm1);
	free(p_sec);
	free(p_tb);
	free(p_ta);
	free(p_zsh);
	free(p_tm2);
	free(p_tm1);
	free(s_unreq);
	free(s_b);
	free(s_a);
	free(s_tmux);
	free(pkg_home);
	free(pkg_seed);
	free(pkg_rem);

	free(batch_f2);
	free(batch_dst);
	free(bad_zip);
	free(ext_tmp);
	free(bad_tgz);
	free(dst_zip);
	free(dst_arc);
	free(zipf);
	free(tgz);
	free(dst_f1);
	free(f2);
	free(f1);
	free(sub_dir);
	free(dst_dir);
	free(src_dir);
	rm_rf(root);
	test_repo_filename_resolution();
	test_git_repo_install();
	test_install_fetch_strategies();
	test_zip_install_behavior();
	test_install_edit();
	test_install_download_cache();
	test_tar_archive_default_dest_and_edit_rollback();
	test_install_privileged_destinations();
	test_install_batch_eof_mode();
	test_install_dir_overwrite();
	printf("test_install: all tests passed\n");
	return 0;
}
