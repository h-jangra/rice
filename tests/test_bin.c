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

int main(void)
{
	char tmpl[] = "/tmp/rice-p6-XXXXXX";
	char *fake_home = mkdtemp(tmpl);
	assert(fake_home != NULL);
	assert(setenv("HOME", fake_home, 1) == 0);

	/* 1. Reject non-ELF / .deb */
	char *deb = path_join(fake_home, "pkg.deb");
	write_text(deb, "!<arch>\ndebian-binary\n");
	char *bad_bin[] = {"./rice", "bin", deb, NULL};
	assert(run_process(bad_bin) == RICE_ERR_SOURCE);
	free(deb);

	/* 2. Install real ELF (./rice itself) as 'myrice' */
	char *cancel_cmd = "printf 'n\\n' | ./rice bin ./rice --name myrice";
	char *sh_cancel[] = {"sh", "-c", cancel_cmd, NULL};
	assert(run_process(sh_cancel) == RICE_ERR_CANCEL);
	char *myrice = path_join(fake_home, ".local/bin/myrice");
	assert(file_exists(myrice) == 0);

	char *ok_cmd = "printf 'y\\n' | ./rice bin ./rice --name myrice --tag v1.0";
	char *sh_ok[] = {"sh", "-c", ok_cmd, NULL};
	assert(run_process(sh_ok) == RICE_OK);
	assert(file_exists(myrice) == 1);

	char *manifest = path_join(fake_home, ".local/share/rice/bins/myrice.manifest");
	assert(file_exists(manifest) == 1);

	/* 3. rice bin list */
	char *list_out = NULL;
	char *list_argv[] = {"./rice", "bin", "list", NULL};
	assert(run_process_capture(list_argv, &list_out) == RICE_OK);
	assert(list_out && strstr(list_out, "myrice") != NULL && strstr(list_out, "v1.0") != NULL);
	free(list_out);

	/* 4. rice bin remove myrice */
	char *rm_argv[] = {"./rice", "bin", "remove", "-f", "myrice", NULL};
	assert(run_process(rm_argv) == RICE_OK);
	assert(file_exists(myrice) == 0);
	assert(file_exists(manifest) == 0);
	free(myrice);
	free(manifest);

	/* 5. Archive layout mapping (mist/bin/mist + mist/share/mist/theme.txt) */
	char *stage = path_join(fake_home, "stage");
	char *s_bin = path_join(stage, "mist/bin");
	char *s_share = path_join(stage, "mist/share/mist");
	assert(mkdir_p(s_bin) == 0 && mkdir_p(s_share) == 0);
	char *s_exe = path_join(s_bin, "mist");
	char *s_thm = path_join(s_share, "theme.txt");
	assert(copy_file("./rice", s_exe) == 0);
	write_text(s_thm, "dark\n");

	char *tgz = path_join(fake_home, "mist-1.0-linux-x86_64.tar.gz");
	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "tar -czf '%s' -C '%s' mist", tgz, stage);
	char *mk_tgz[] = {"sh", "-c", cmd, NULL};
	assert(run_process(mk_tgz) == 0);

	snprintf(cmd, sizeof(cmd), "printf 'y\\n' | ./rice bin '%s' --name mist", tgz);
	char *inst_tgz[] = {"sh", "-c", cmd, NULL};
	assert(run_process(inst_tgz) == RICE_OK);

	char *dst_exe = path_join(fake_home, ".local/bin/mist");
	char *dst_thm = path_join(fake_home, ".local/share/mist/theme.txt");
	assert(file_exists(dst_exe) == 1);
	assert(file_exists(dst_thm) == 1);

	/* Modify dst_exe; bin remove must preserve dst_exe and remove dst_thm */
	write_text(dst_exe, "user-replaced-binary\n");
	char *rm_mist[] = {"./rice", "bin", "remove", "--force", "mist", NULL};
	assert(run_process(rm_mist) == RICE_OK);
	assert(file_exists(dst_exe) == 1);
	assert(file_exists(dst_thm) == 0);

	/* 6. Corrupted manifest with out-of-bounds path must be rejected */
	char *bins_dir = path_join(fake_home, ".local/share/rice/bins");
	assert(mkdir_p(bins_dir) == 0);
	char *bad_man = path_join(bins_dir, "evil.manifest");
	write_text(bad_man,
	           "version=1\nname=evil\nsource=x\ntag=\n"
	           "file=exec\t10\t0000000000000000000000000000000000000000000000000000000000000000\t/etc/passwd\n");
	char *rm_evil[] = {"./rice", "bin", "remove", "evil", NULL};
	assert(run_process(rm_evil) == RICE_ERR_SOURCE);
	assert(file_exists(bad_man) == 1);

	/* 7. Help, directory rejection, flag order, and GitHub release URL parsing */
	char *bh_out = NULL;
	char *bh_argv[] = {"./rice", "bin", "--help", NULL};
	assert(run_process_capture(bh_argv, &bh_out) == RICE_OK);
	assert(bh_out && strstr(bh_out, "/releases/tag/") != NULL);
	free(bh_out);

	char *dir_bin[] = {"./rice", "bin", stage, NULL};
	assert(run_process(dir_bin) == RICE_ERR_ARGS);

	char *miss_val[] = {"./rice", "bin", "./rice", "--tag", NULL};
	assert(run_process(miss_val) == RICE_ERR_ARGS);

	char *pre_cmd = "printf 'y\\n' | ./rice bin --name prename ./rice";
	char *sh_pre[] = {"sh", "-c", pre_cmd, NULL};
	assert(run_process(sh_pre) == RICE_OK);
	char *pre_path = path_join(fake_home, ".local/bin/prename");
	assert(file_exists(pre_path) == 1);
	free(pre_path);

	/* Mock curl in PATH to test GitHub /releases/tag/v2.1.0 URL & --tag precedence */
	char *mock_bin = path_join(fake_home, "mockbin");
	assert(mkdir_p(mock_bin) == 0);
	char *mock_curl = path_join(mock_bin, "curl");
	char *api_log = path_join(fake_home, "curl_urls.log");
	char curl_script[2048];
	snprintf(curl_script, sizeof(curl_script),
	         "#!/bin/sh\n"
	         "out=\"\"; url=\"\"\n"
	         "while [ $# -gt 0 ]; do\n"
	         "  case \"$1\" in\n"
	         "    -o) out=\"$2\"; shift 2;;\n"
	         "    http*) url=\"$1\"; shift;;\n"
	         "    *) shift;;\n"
	         "  esac\n"
	         "done\n"
	         "echo \"$url\" >> '%s'\n"
	         "case \"$url\" in\n"
	         "  *api.github.com*)\n"
	         "    printf '{\"tag_name\":\"v2.1.0\",\"assets\":[{\"name\":\"mytool-linux-x86_64\",\"browser_download_url\":\"https://example.com/mytool-linux-x86_64\"},{\"name\":\"mytool-linux-aarch64\",\"browser_download_url\":\"https://example.com/mytool-linux-aarch64\"}]}' > \"$out\";;\n"
	         "  *) cp ./rice \"$out\";;\n"
	         "esac\n",
	         api_log);
	write_text(mock_curl, curl_script);
	assert(chmod(mock_curl, 0755) == 0);

	const char *old_path = getenv("PATH");
	char *saved_path = old_path ? strdup(old_path) : NULL;
	size_t new_plen = strlen(mock_bin) + 1 + (saved_path ? strlen(saved_path) : 0) + 1;
	char *new_path = malloc(new_plen);
	assert(new_path != NULL);
	snprintf(new_path, new_plen, "%s:%s", mock_bin, saved_path ? saved_path : "");
	assert(setenv("PATH", new_path, 1) == 0);
	free(new_path);

	char *gh_cmd = "printf 'y\\n' | ./rice bin https://github.com/user/mytool/releases/tag/v2.1.0";
	char *sh_gh[] = {"sh", "-c", gh_cmd, NULL};
	assert(run_process(sh_gh) == RICE_OK);
	char *mytool_bin = path_join(fake_home, ".local/bin/mytool");
	assert(file_exists(mytool_bin) == 1);
	free(mytool_bin);

	/* Explicit --tag overrides URL tag and --name overrides repo name */
	char *gh2_cmd = "printf 'y\\n' | ./rice bin https://github.com/user/mytool/releases/tag/v2.1.0 --tag v3.0.0 --name customtool";
	char *sh_gh2[] = {"sh", "-c", gh2_cmd, NULL};
	assert(run_process(sh_gh2) == RICE_OK);
	char *custom_bin = path_join(fake_home, ".local/bin/customtool");
	assert(file_exists(custom_bin) == 1);
	free(custom_bin);

	FILE *lf = fopen(api_log, "r");
	assert(lf != NULL);
	char lbuf[2048] = {0};
	size_t ln = fread(lbuf, 1, sizeof(lbuf) - 1, lf);
	lbuf[ln] = '\0';
	fclose(lf);
	assert(strstr(lbuf, "https://api.github.com/repos/user/mytool/releases/tags/v2.1.0") != NULL);
	assert(strstr(lbuf, "https://api.github.com/repos/user/mytool/releases/tags/v3.0.0") != NULL);

	/* Reject invalid GitHub release asset names (path traversal) */
	char *bad_asset_curl = path_join(mock_bin, "curl");
	FILE *bmf = fopen(bad_asset_curl, "w");
	assert(bmf != NULL);
	fprintf(bmf,
	        "#!/bin/sh\n"
	        "out=''\n"
	        "while [ $# -gt 0 ]; do\n"
	        "  if [ \"$1\" = '-o' ]; then out=\"$2\"; shift 2; continue; fi\n"
	        "  shift\n"
	        "done\n"
	        "printf '{\"tag_name\":\"v1.0\",\"assets\":[{\"name\":\"../../.bashrc-linux-x86_64\",\"browser_download_url\":\"https://example.com/evil-x86_64\"},{\"name\":\"../../.bashrc-linux-aarch64\",\"browser_download_url\":\"https://example.com/evil-aarch64\"}]}' > \"$out\"\n");
	fclose(bmf);
	assert(chmod(bad_asset_curl, 0755) == 0);
	free(bad_asset_curl);

	char *bad_gh_out = NULL, *bad_gh_err = NULL;
	char *bad_gh_argv[] = {"./rice", "bin", "https://github.com/user/eviltool/releases/tag/v1.0", NULL};
	assert(run_process_io(bad_gh_argv, &bad_gh_out, &bad_gh_err) == RICE_ERR_SOURCE);
	assert(bad_gh_err && strstr(bad_gh_err, "invalid release asset name") != NULL);
	free(bad_gh_out);
	free(bad_gh_err);
	char *evil_bashrc = path_join(fake_home, ".bashrc");
	assert(file_exists(evil_bashrc) == 0);
	free(evil_bashrc);

	if (saved_path) {
		setenv("PATH", saved_path, 1);
		free(saved_path);
	}

	/* 8. Positional install name, --name precedence, and argument conflict rejection */
	char *pos_cmd = "printf 'y\\n' | ./rice bin ./rice rice1";
	char *sh_pos[] = {"sh", "-c", pos_cmd, NULL};
	assert(run_process(sh_pos) == RICE_OK);
	char *rice1_bin = path_join(fake_home, ".local/bin/rice1");
	assert(file_exists(rice1_bin) == 1);
	free(rice1_bin);

	/* Explicit --name overrides positional name; options allowed in any order */
	char *prec_cmd = "printf 'y\\n' | ./rice bin --tag v2.0 ./rice posname --name optname";
	char *sh_prec[] = {"sh", "-c", prec_cmd, NULL};
	assert(run_process(sh_prec) == RICE_OK);
	char *opt_bin = path_join(fake_home, ".local/bin/optname");
	char *pos_bin = path_join(fake_home, ".local/bin/posname");
	assert(file_exists(opt_bin) == 1);
	assert(file_exists(pos_bin) == 0);
	free(opt_bin);
	free(pos_bin);

	/* Reject multiple positional names and duplicate options */
	char *multi_pos[] = {"./rice", "bin", "./rice", "name1", "name2", NULL};
	assert(run_process(multi_pos) == RICE_ERR_ARGS);
	char *dup_name[] = {"./rice", "bin", "./rice", "--name", "a", "--name", "b", NULL};
	assert(run_process(dup_name) == RICE_ERR_ARGS);
	char *dup_tag[] = {"./rice", "bin", "./rice", "--tag", "1", "--tag", "2", NULL};
	assert(run_process(dup_tag) == RICE_ERR_ARGS);

	/* 9. Regression: malformed manifest size rejected */
	char *bad_sz_man = path_join(bins_dir, "badsize.manifest");
	char *bad_sz_file = path_join(fake_home, ".local/bin/badsize");
	write_text(bad_sz_file, "keep-me\n");
	{
		FILE *msf = fopen(bad_sz_man, "w");
		assert(msf != NULL);
		fprintf(msf, "version=1\nname=badsize\nsource=./rice\ntag=\n"
		             "file=exec\t123abc\t"
		             "0000000000000000000000000000000000000000000000000000000000000000"
		             "\t%s\n", bad_sz_file);
		fclose(msf);
	}
	assert(run_process((char *[]){"./rice", "bin", "remove", "badsize", NULL}) == RICE_ERR_SOURCE);
	assert(file_exists(bad_sz_file) == 1);
	{
		FILE *msf = fopen(bad_sz_man, "w");
		assert(msf != NULL);
		fprintf(msf, "version=1\nname=badsize\nsource=./rice\ntag=\n"
		             "file=exec\t-5\t"
		             "0000000000000000000000000000000000000000000000000000000000000000"
		             "\t%s\n", bad_sz_file);
		fclose(msf);
	}
	assert(run_process((char *[]){"./rice", "bin", "remove", "badsize", NULL}) == RICE_ERR_SOURCE);
	assert(file_exists(bad_sz_file) == 1);
	free(bad_sz_file);
	free(bad_sz_man);

	/* 10. Regression: newline-containing tag rejected */
	char *nl_cmd = "printf 'y\\n' | ./rice bin ./rice nltool --tag \"v1.0\nevil=1\"";
	assert(run_process((char *[]){"sh", "-c", nl_cmd, NULL}) == RICE_ERR_ARGS);
	char *nl_bin = path_join(fake_home, ".local/bin/nltool");
	assert(file_exists(nl_bin) == 0);
	free(nl_bin);

	/* 11. Regression: non-HTTPS / option-like release download URL rejected */
	{
		char *bad_url_curl = path_join(mock_bin, "curl");
		FILE *buf_f = fopen(bad_url_curl, "w");
		assert(buf_f != NULL);
		fprintf(buf_f,
		        "#!/bin/sh\n"
		        "out=''\n"
		        "while [ $# -gt 0 ]; do\n"
		        "  if [ \"$1\" = '-o' ]; then out=\"$2\"; shift 2; continue; fi\n"
		        "  shift\n"
		        "done\n"
		        "printf '{\"tag_name\":\"v1.0\",\"assets\":[{\"name\":\"badurl-linux-x86_64\",\"browser_download_url\":\"file:///etc/passwd\"},{\"name\":\"badurl-linux-aarch64\",\"browser_download_url\":\"-K/etc/passwd\"}]}' > \"$out\"\n");
		fclose(buf_f);
		assert(chmod(bad_url_curl, 0755) == 0);
		free(bad_url_curl);

		const char *cur_path = getenv("PATH");
		char *saved_p2 = cur_path ? strdup(cur_path) : NULL;
		size_t plen2 = strlen(mock_bin) + 1 + (saved_p2 ? strlen(saved_p2) : 0) + 1;
		char *np2 = malloc(plen2);
		assert(np2 != NULL);
		snprintf(np2, plen2, "%s:%s", mock_bin, saved_p2 ? saved_p2 : "");
		assert(setenv("PATH", np2, 1) == 0);
		free(np2);

		char *bu_argv[] = {"./rice", "bin", "https://github.com/user/badurltool/releases/tag/v1.0", NULL};
		assert(run_process(bu_argv) == RICE_ERR_SOURCE);

		/* Source-only release archive must not be selected as a binary asset */
		char *src_curl = path_join(mock_bin, "curl");
		FILE *src_f = fopen(src_curl, "w");
		assert(src_f != NULL);
		fprintf(src_f,
		        "#!/bin/sh\n"
		        "out=''\n"
		        "while [ $# -gt 0 ]; do\n"
		        "  if [ \"$1\" = '-o' ]; then out=\"$2\"; shift 2; continue; fi\n"
		        "  shift\n"
		        "done\n"
		        "printf '{\"tag_name\":\"2.19.0\",\"assets\":[{\"name\":\"bash-completion-2.19.0.tar.xz\",\"browser_download_url\":\"https://example.com/bash-completion-2.19.0.tar.xz\"}]}' > \"$out\"\n");
		fclose(src_f);
		free(src_curl);
		char *sr_argv[] = {"./rice", "bin", "scop/bash-completion", NULL};
		assert(run_process(sr_argv) == RICE_ERR_SOURCE);

		if (saved_p2) {
			setenv("PATH", saved_p2, 1);
			free(saved_p2);
		}
	}

	/* 12. Regression: failed multi-file upgrade restores previous installation and manifest */
	{
		char *u1_dir = path_join(fake_home, "u1");
		char *u1_bin = path_join(u1_dir, "bin");
		char *u1_shr = path_join(u1_dir, "share/upgtool");
		assert(mkdir_p(u1_bin) == 0 && mkdir_p(u1_shr) == 0);
		char *u1_exe = path_join(u1_bin, "upgtool");
		char *u1_dat = path_join(u1_shr, "data.txt");
		assert(copy_file("./rice", u1_exe) == 0);
		write_text(u1_dat, "v1-data\n");
		char *u1_tgz = path_join(fake_home, "upgtool-v1.tar.gz");
		assert(run_process((char *[]){"tar", "-czf", u1_tgz, "-C", u1_dir, "bin", "share", NULL}) == 0);

		char *u2_dir = path_join(fake_home, "u2");
		char *u2_bin = path_join(u2_dir, "bin");
		char *u2_shr = path_join(u2_dir, "share/upgtool");
		assert(mkdir_p(u2_bin) == 0 && mkdir_p(u2_shr) == 0);
		char *u2_exe = path_join(u2_bin, "upgtool");
		char *u2_dat = path_join(u2_shr, "data.txt");
		char *u2_ext = path_join(u2_shr, "extra.txt");
		write_text(u2_exe, "v2-binary-payload\n");
		write_text(u2_dat, "v2-data\n");
		write_text(u2_ext, "v2-extra\n");
		char *u2_tgz = path_join(fake_home, "upgtool-v2.tar.gz");
		assert(run_process((char *[]){"tar", "-czf", u2_tgz, "-C", u2_dir, "bin", "share", NULL}) == 0);

		char ucmd[2048];
		snprintf(ucmd, sizeof(ucmd), "printf 'y\\n' | ./rice bin '%s' upgtool --tag v1", u1_tgz);
		assert(run_process((char *[]){"sh", "-c", ucmd, NULL}) == RICE_OK);

		char *inst_exe = path_join(fake_home, ".local/bin/upgtool");
		char *inst_dat = path_join(fake_home, ".local/share/upgtool/data.txt");
		char *inst_ext = path_join(fake_home, ".local/share/upgtool/extra.txt");
		char *inst_man = path_join(bins_dir, "upgtool.manifest");
		assert(file_exists(inst_exe) == 1 && file_exists(inst_dat) == 1 && file_exists(inst_man) == 1);

		/* Make manifest dir read-only so write_manifest fails after staging v2 files */
		assert(chmod(bins_dir, 0555) == 0);
		snprintf(ucmd, sizeof(ucmd), "printf 'y\\n' | ./rice bin '%s' upgtool --tag v2", u2_tgz);
		assert(run_process((char *[]){"sh", "-c", ucmd, NULL}) == RICE_ERR_FS);
		assert(chmod(bins_dir, 0755) == 0);

		/* Original v1 files and manifest are preserved; new v2 extra file is removed */
		char dbuf[64];
		FILE *df = fopen(inst_dat, "r");
		assert(df != NULL);
		size_t dn = fread(dbuf, 1, sizeof(dbuf) - 1, df);
		dbuf[dn] = '\0';
		fclose(df);
		assert(strcmp(dbuf, "v1-data\n") == 0);
		assert(file_exists(inst_ext) == 0);

		char mbuf[1024];
		FILE *mf = fopen(inst_man, "r");
		assert(mf != NULL);
		size_t mn = fread(mbuf, 1, sizeof(mbuf) - 1, mf);
		mbuf[mn] = '\0';
		fclose(mf);
		assert(strstr(mbuf, "tag=v1\n") != NULL);

		/* Original v1 checksums still verify cleanly on remove */
		assert(run_process((char *[]){"./rice", "bin", "remove", "-f", "upgtool", NULL}) == RICE_OK);
		assert(file_exists(inst_exe) == 0 && file_exists(inst_dat) == 0 && file_exists(inst_man) == 0);

		free(inst_man);
		free(inst_ext);
		free(inst_dat);
		free(inst_exe);
		free(u2_tgz);
		free(u2_ext);
		free(u2_dat);
		free(u2_exe);
		free(u2_shr);
		free(u2_bin);
		free(u2_dir);
		free(u1_tgz);
		free(u1_dat);
		free(u1_exe);
		free(u1_shr);
		free(u1_bin);
		free(u1_dir);
	}

	/* Flat release archive with top-level ELF, manpage, and completions */
	{
		char *fl_stage = path_join(fake_home, "flat_stage");
		char *fl_pkg = path_join(fl_stage, "fltool-v1.0.0-x86_64-linux");
		char *fl_man = path_join(fl_pkg, "man");
		char *fl_comp = path_join(fl_pkg, "completions");
		assert(mkdir_p(fl_man) == 0 && mkdir_p(fl_comp) == 0);

		char *fl_exe = path_join(fl_pkg, "fltool");
		char *fl_m1 = path_join(fl_man, "fltool.1");
		char *fl_cb = path_join(fl_comp, "fltool.bash");
		char *fl_cz = path_join(fl_comp, "_fltool");
		char *fl_cf = path_join(fl_comp, "fltool.fish");
		assert(copy_file("./rice", fl_exe) == 0);
		write_text(fl_m1, ".TH FLTOOL 1\n");
		write_text(fl_cb, "# bash\n");
		write_text(fl_cz, "# zsh\n");
		write_text(fl_cf, "# fish\n");

		char *fl_tgz = path_join(fake_home, "fltool-x86_64-linux.tar.gz");
		assert(run_process((char *[]){"tar", "-czf", fl_tgz, "-C", fl_stage,
		                              "fltool-v1.0.0-x86_64-linux", NULL}) == 0);

		char fcmd[1024];
		snprintf(fcmd, sizeof(fcmd), "printf 'y\\n' | ./rice bin '%s'", fl_tgz);
		assert(run_process((char *[]){"sh", "-c", fcmd, NULL}) == RICE_OK);

		char *i_exe = path_join(fake_home, ".local/bin/fltool");
		char *i_m1 = path_join(fake_home, ".local/share/man/man1/fltool.1");
		char *i_cb = path_join(fake_home, ".local/share/bash-completion/completions/fltool");
		char *i_cz = path_join(fake_home, ".local/share/zsh/site-functions/_fltool");
		char *i_cf = path_join(fake_home, ".local/share/fish/vendor_completions.d/fltool.fish");
		assert(file_exists(i_exe) == 1);
		assert(file_exists(i_m1) == 1);
		assert(file_exists(i_cb) == 1);
		assert(file_exists(i_cz) == 1);
		assert(file_exists(i_cf) == 1);

		assert(run_process((char *[]){"./rice", "bin", "remove", "-f", "fltool", NULL}) == RICE_OK);
		assert(file_exists(i_exe) == 0);
		assert(file_exists(i_m1) == 0);
		assert(file_exists(i_cb) == 0);
		assert(file_exists(i_cz) == 0);
		assert(file_exists(i_cf) == 0);

		free(i_cf); free(i_cz); free(i_cb); free(i_m1); free(i_exe);
		free(fl_tgz); free(fl_cf); free(fl_cz); free(fl_cb); free(fl_m1); free(fl_exe);
		free(fl_comp); free(fl_man); free(fl_pkg); free(fl_stage);
	}

	free(api_log);
	free(mock_curl);
	free(mock_bin);

	free(bad_man);
	free(bins_dir);
	free(dst_thm);
	free(dst_exe);
	free(tgz);
	free(s_thm);
	free(s_exe);
	free(s_share);
	free(s_bin);
	free(stage);
	/* 14. Multi-binary remove, confirmation, shell-expanded args, and pre-delete validation */
	{
		char *ex1 = path_join(fake_home, "rice1_src");
		char *ex2 = path_join(fake_home, "rice2_src");
		assert(copy_file("./rice", ex1) == 0 && chmod(ex1, 0755) == 0);
		assert(copy_file("./rice", ex2) == 0 && chmod(ex2, 0755) == 0);

		char mcmd[2048];
		snprintf(mcmd, sizeof(mcmd), "printf 'y\\n' | ./rice bin '%s' ricea --tag v1.0", ex1);
		assert(run_process((char *[]){"sh", "-c", mcmd, NULL}) == RICE_OK);
		snprintf(mcmd, sizeof(mcmd), "printf 'y\\n' | ./rice bin '%s' riceb --tag v2.0", ex2);
		assert(run_process((char *[]){"sh", "-c", mcmd, NULL}) == RICE_OK);

		/* rice bin list shows both with name, version, and source */
		char *bl_out = NULL;
		assert(run_process_capture((char *[]){"./rice", "bin", "list", NULL}, &bl_out) == RICE_OK);
		assert(bl_out && strstr(bl_out, "ricea") && strstr(bl_out, "v1.0") &&
		       strstr(bl_out, "riceb") && strstr(bl_out, "v2.0"));
		free(bl_out);

		/* Unmanaged binary in ~/.local/bin is never removed */
		char *unmanaged = path_join(fake_home, ".local/bin/unmanaged");
		FILE *uf = fopen(unmanaged, "w");
		assert(uf != NULL);
		fputs("keep\n", uf);
		fclose(uf);
		assert(run_process((char *[]){"./rice", "bin", "remove", "-f", "unmanaged", NULL}) == RICE_ERR_SOURCE);
		assert(file_exists(unmanaged) == 1);

		/* Partial invalid name aborts before deleting any valid binary */
		assert(run_process((char *[]){"./rice", "bin", "remove", "-f", "ricea", "no_such_bin", NULL}) == RICE_ERR_SOURCE);
		char *bin_a = path_join(fake_home, ".local/bin/ricea");
		char *bin_b = path_join(fake_home, ".local/bin/riceb");
		assert(file_exists(bin_a) == 1 && file_exists(bin_b) == 1);

		/* Declined confirmation and EOF preserve both */
		snprintf(mcmd, sizeof(mcmd), "printf 'n\\n' | ./rice bin remove ricea riceb");
		assert(run_process((char *[]){"sh", "-c", mcmd, NULL}) == RICE_ERR_CANCEL);
		assert(run_process((char *[]){"sh", "-c", "./rice bin remove ricea < /dev/null", NULL}) == RICE_ERR_CANCEL);
		assert(file_exists(bin_a) == 1 && file_exists(bin_b) == 1);

		/* Accepted confirmation removes multiple binaries (simulating shell-expanded rice*) */
		snprintf(mcmd, sizeof(mcmd), "printf 'y\\n' | ./rice bin remove ricea riceb");
		assert(run_process((char *[]){"sh", "-c", mcmd, NULL}) == RICE_OK);
		assert(file_exists(bin_a) == 0 && file_exists(bin_b) == 0);

		unlink(unmanaged);
		free(unmanaged);
		free(bin_b);
		free(bin_a);
		free(ex2);
		free(ex1);
	}

	/* 15. rice bin ls and rice bin rm aliases */
	{
		char alias_cmd[256];
		snprintf(alias_cmd, sizeof(alias_cmd), "printf 'y\\n' | ./rice bin ./rice aliasbin --tag v1.0");
		assert(run_process((char *[]){"sh", "-c", alias_cmd, NULL}) == RICE_OK);

		char *ls_out = NULL;
		assert(run_process_capture((char *[]){"./rice", "bin", "ls", NULL}, &ls_out) == RICE_OK);
		assert(ls_out && strstr(ls_out, "aliasbin") != NULL);
		free(ls_out);

		assert(run_process((char *[]){"./rice", "bin", "ls", "extra", NULL}) == RICE_ERR_ARGS);

		char *alias_path = path_join(fake_home, ".local/bin/aliasbin");
		assert(file_exists(alias_path) == 1);
		assert(run_process((char *[]){"./rice", "bin", "rm", "-f", "aliasbin", NULL}) == RICE_OK);
		assert(file_exists(alias_path) == 0);
		free(alias_path);
	}

	/* 16. Trailing-slash URL or shorthand rejects empty derived name before downloading */
	{
		char pre_tmpl[] = "/tmp/rice-bin-pre-XXXXXX";
		char *pre_dir = mkdtemp(pre_tmpl);
		assert(pre_dir != NULL);
		char *fake_curl = path_join(pre_dir, "curl");
		char *curl_log = path_join(pre_dir, "curl.log");
		char script[512];
		snprintf(script, sizeof(script), "#!/bin/sh\necho \"$*\" >> '%s'\nexit 1\n", curl_log);
		FILE *cf = fopen(fake_curl, "w");
		assert(cf != NULL);
		fputs(script, cf);
		fclose(cf);
		assert(chmod(fake_curl, 0755) == 0);

		const char *old_path = getenv("PATH");
		char *saved_path = old_path ? strdup(old_path) : NULL;
		char new_path[2200];
		snprintf(new_path, sizeof(new_path), "%s:%s", pre_dir, old_path ? old_path : "");
		assert(setenv("PATH", new_path, 1) == 0);

		assert(run_process((char *[]){"./rice", "bin", "https://example.com/tool/", NULL}) == RICE_ERR_ARGS);
		assert(run_process((char *[]){"./rice", "bin", "owner/repo/", NULL}) == RICE_ERR_ARGS);
		assert(file_exists(curl_log) == 0);

		if (saved_path) {
			setenv("PATH", saved_path, 1);
			free(saved_path);
		}
		free(curl_log);
		free(fake_curl);
		rm_rf(pre_dir);
	}

	rm_rf(fake_home);
	printf("test_bin: all tests passed\n");
	return 0;
}
