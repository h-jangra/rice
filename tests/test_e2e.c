#define _XOPEN_SOURCE 700
#include "rice.h"

#include <assert.h>
#include <dirent.h>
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

static int count_entries(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d)
		return -1;
	int n = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0)
			n++;
	}
	closedir(d);
	return n;
}

int main(void)
{
	char tmpl[] = "/tmp/rice-p7-XXXXXX";
	char *root = mkdtemp(tmpl);
	assert(root != NULL);

	char *fake_home = path_join(root, "home");
	char *tmpdir = path_join(root, "tmp");
	assert(mkdir_p(fake_home) == 0 && mkdir_p(tmpdir) == 0);
	assert(setenv("HOME", fake_home, 1) == 0);
	assert(setenv("TMPDIR", tmpdir, 1) == 0);

	/* 1. Combined dotfiles + binary + restore isolation */
	char *init_argv[] = {"./rice", "init", NULL};
	assert(run_process(init_argv) == RICE_OK);

	char *rice_dir = path_join(fake_home, ".rice");
	char *cfg_n[] = {"git", "--git-dir", rice_dir, "config", "user.name", "T", NULL};
	char *cfg_e[] = {"git", "--git-dir", rice_dir, "config", "user.email", "t@e", NULL};
	assert(run_process(cfg_n) == 0 && run_process(cfg_e) == 0);

	char *dot = path_join(fake_home, ".vimrc");
	write_text(dot, "set number\n");
	char *add_argv[] = {"./rice", "add", dot, NULL};
	assert(run_process(add_argv) == RICE_OK);
	char *ci_argv[] = {"git", "--git-dir", rice_dir, "--work-tree", fake_home, "commit", "-m", "init", NULL};
	assert(run_process(ci_argv) == 0);

	/* Install a binary via rice bin */
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | ./rice bin ./rice --name tool1");
	char *inst_bin[] = {"sh", "-c", cmd, NULL};
	assert(run_process(inst_bin) == RICE_OK);

	/* Restore dotfiles; must not remove tool1 */
	char *rs_argv[] = {"./rice", "restore", NULL};
	assert(run_process(rs_argv) == RICE_OK);
	char *tool1 = path_join(fake_home, ".local/bin/tool1");
	assert(file_exists(tool1) == 1);

	/* 2. Cancellation leaves TMPDIR completely clean */
	snprintf(cmd, sizeof(cmd), "printf 'n\\n' | ./rice bin ./rice --name tool2");
	char *cancel_bin[] = {"sh", "-c", cmd, NULL};
	assert(run_process(cancel_bin) == RICE_ERR_CANCEL);
	assert(count_entries(tmpdir) == 0);

	/* 3. .tar.zst extraction + install via rice install */
	char *zst_src = path_join(root, "zst_src");
	char *zst_dst = path_join(root, "zst_dst");
	assert(mkdir_p(zst_src) == 0 && mkdir_p(zst_dst) == 0);
	char *zf = path_join(zst_src, "z.txt");
	write_text(zf, "zstd-ok\n");
	char *zst_arc = path_join(root, "test.tar.zst");
	snprintf(cmd, sizeof(cmd), "tar --zstd -cf '%s' -C '%s' .", zst_arc, zst_src);
	char *mk_zst[] = {"sh", "-c", cmd, NULL};
	assert(run_process(mk_zst) == 0);

	char *inst_zst[] = {"./rice", "install", zst_arc, zst_dst, NULL};
	assert(run_process(inst_zst) == RICE_OK);
	char *z_out = path_join(zst_dst, "z.txt");
	assert(file_exists(z_out) == 1);
	assert(count_entries(tmpdir) == 0);

	/* 4. Missing dependency returns RICE_ERR_DEP (3) */
	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	assert(setenv("PATH", "/nonexistent", 1) == 0);
	assert(archive_validate_and_extract(zst_arc, zst_dst) == RICE_ERR_DEP);
	assert(download_file("https://example.com/a", z_out) == RICE_ERR_DEP);
	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}

	free(z_out);
	free(zst_arc);
	free(zf);
	free(zst_dst);
	free(zst_src);
	free(tool1);
	free(dot);
	free(rice_dir);
	free(tmpdir);
	free(fake_home);
	rm_rf(root);
	printf("test_e2e: all tests passed\n");
	return 0;
}
