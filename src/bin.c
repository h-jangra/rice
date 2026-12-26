#define _XOPEN_SOURCE 700
#include "jsmn.h"
#include "rice.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

struct planned_file {
	char *src;
	char *dst;
	int is_exec;
};

struct manifest_entry {
	char type[16];
	unsigned long long size;
	char sha256[65];
	char *path;
};

static int valid_bin_name(const char *name)
{
	if (!name || name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
		return 0;
	for (const char *p = name; *p; p++) {
		if (*p == '/' || *p == '\n' || *p == '\r' || *p == '\t')
			return 0;
	}
	return 1;
}

static int compute_sha256(const char *path, char hex_out[65])
{
	if (!tool_exists("sha256sum")) {
		ui_err("'sha256sum' is required");
		return RICE_ERR_DEP;
	}
	char *argv[] = {"sha256sum", (char *)path, NULL};
	char *out = NULL;
	if (run_process_capture(argv, &out) != 0 || !out || strlen(out) < 64) {
		free(out);
		return RICE_ERR_FS;
	}
	for (int i = 0; i < 64; i++) {
		if (!isxdigit((unsigned char)out[i])) {
			free(out);
			return RICE_ERR_FS;
		}
		hex_out[i] = (char)tolower((unsigned char)out[i]);
	}
	hex_out[64] = '\0';
	free(out);
	return RICE_OK;
}

static int is_elf_file(const char *path)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return 0;
	unsigned char hdr[4] = {0};
	ssize_t n = read(fd, hdr, sizeof(hdr));
	close(fd);
	if (n < 4)
		return 0;

	return hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F';
}

static char *derive_bin_name(const char *source)
{
	const char *b = path_basename(source);
	char *name = rice_strdup(b);
	if (!name)
		return NULL;

	static const char *const exts[] = {
		".tar.gz", ".tar.xz", ".tar.zst", ".tgz", ".zip", ".AppImage", ".git", NULL
	};
	for (size_t i = 0; exts[i]; i++) {
		size_t n = strlen(name), e = strlen(exts[i]);
		if (n > e && strcmp(name + n - e, exts[i]) == 0) {
			name[n - e] = '\0';
			break;
		}
	}
	return name;
}

static int str_icase_contains(const char *hay, const char *needle)
{
	size_t nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return 1;
	}
	return 0;
}

static int score_github_asset(const char *name, const char *arch)
{
	static const char *const bad[] = {
		"darwin", "macos", "osx", "windows", "win32", "win64",
		".exe", ".msi", ".dmg", ".pkg", ".deb", ".rpm", ".apk",
		".sha256", ".sha512", ".sig", ".asc", ".txt", NULL
	};
	for (size_t i = 0; bad[i]; i++) {
		if (str_icase_contains(name, bad[i]))
			return -1;
	}

	int arch_match = 0;
	if (strcmp(arch, "x86_64") == 0) {
		arch_match = str_icase_contains(name, "x86_64") ||
		             str_icase_contains(name, "amd64") ||
		             str_icase_contains(name, "x64");
	} else if (strcmp(arch, "aarch64") == 0) {
		arch_match = str_icase_contains(name, "aarch64") ||
		             str_icase_contains(name, "arm64");
	} else {
		arch_match = str_icase_contains(name, arch);
	}
	if (!arch_match)
		return -1;

	int score = 10;
	if (str_icase_contains(name, "linux"))
		score += 20;

	enum archive_type at = archive_type_from_name(name);
	if (str_icase_contains(name, ".AppImage"))
		score += 40;
	else if (at == ARCHIVE_NONE)
		score += 35; /* Standalone binary */
	else if (at == ARCHIVE_TAR_GZ || at == ARCHIVE_TAR_XZ || at == ARCHIVE_TAR_ZST)
		score += 15;
	else if (at == ARCHIVE_ZIP)
		score += 10;

	return score;
}

static int jsoneq(const char *json, const jsmntok_t *tok, const char *s)
{
	size_t slen = strlen(s);
	return tok->type == JSMN_STRING &&
	       (size_t)(tok->end - tok->start) == slen &&
	       strncmp(json + tok->start, s, slen) == 0;
}

static char *tok_strdup(const char *json, const jsmntok_t *tok)
{
	size_t len = (size_t)(tok->end - tok->start);
	char *s = malloc(len + 1);
	if (!s)
		return NULL;
	memcpy(s, json + tok->start, len);
	s[len] = '\0';
	return s;
}

/* Skip one JSON value token and all of its nested children. */
static int skip_json_tok(const jsmntok_t *toks, int idx, int count)
{
	if (idx >= count)
		return idx;
	int next = idx + 1;
	for (int i = 0; i < toks[idx].size; i++)
		next = skip_json_tok(toks, next, count);
	return next;
}

static int parse_github_release_json(const char *json, size_t len, const char *arch,
                                     char **tag_out, char **url_out, char **name_out)
{
	jsmn_parser p;
	jsmn_init(&p);
	int count = jsmn_parse(&p, json, len, NULL, 0);
	if (count <= 0)
		return -1;

	jsmntok_t *toks = malloc((size_t)count * sizeof(*toks));
	if (!toks)
		return -1;

	jsmn_init(&p);
	int parsed = jsmn_parse(&p, json, len, toks, (unsigned int)count);
	if (parsed < 1 || toks[0].type != JSMN_OBJECT) {
		free(toks);
		return -1;
	}

	char *tag = NULL;
	int best_score = -1;
	char *best_url = NULL;
	char *best_name = NULL;

	int idx = 1;
	for (int pair = 0; pair < toks[0].size && idx < parsed; pair++) {
		int key = idx;
		int val = key + 1;
		if (val >= parsed)
			break;

		if (jsoneq(json, &toks[key], "tag_name") && toks[val].type == JSMN_STRING) {
			free(tag);
			tag = tok_strdup(json, &toks[val]);
		} else if (jsoneq(json, &toks[key], "assets") && toks[val].type == JSMN_ARRAY) {
			int a_idx = val + 1;
			for (int a = 0; a < toks[val].size && a_idx < parsed; a++) {
				if (toks[a_idx].type != JSMN_OBJECT) {
					a_idx = skip_json_tok(toks, a_idx, parsed);
					continue;
				}
				char *aname = NULL;
				char *aurl = NULL;
				int f_idx = a_idx + 1;
				for (int fp = 0; fp < toks[a_idx].size && f_idx < parsed; fp++) {
					int fkey = f_idx;
					int fval = fkey + 1;
					if (fval >= parsed)
						break;
					if (jsoneq(json, &toks[fkey], "name") && toks[fval].type == JSMN_STRING) {
						free(aname);
						aname = tok_strdup(json, &toks[fval]);
					} else if (jsoneq(json, &toks[fkey], "browser_download_url") &&
					           toks[fval].type == JSMN_STRING) {
						free(aurl);
						aurl = tok_strdup(json, &toks[fval]);
					}
					f_idx = skip_json_tok(toks, fval, parsed);
				}
				if (aname && aurl && strncmp(aurl, "https://", 8) == 0) {
					int sc = score_github_asset(aname, arch);
					if (sc > best_score) {
						best_score = sc;
						free(best_name);
						free(best_url);
						best_name = aname;
						best_url = aurl;
						aname = NULL;
						aurl = NULL;
					}
				}
				free(aname);
				free(aurl);
				a_idx = f_idx;
			}
			idx = a_idx;
			continue;
		}
		idx = skip_json_tok(toks, val, parsed);
	}

	free(toks);
	if (!best_url || !best_name) {
		free(tag);
		free(best_url);
		free(best_name);
		return -1;
	}

	*tag_out = tag;
	*url_out = best_url;
	*name_out = best_name;
	return 0;
}

static int add_plan(struct planned_file **plan, size_t *n, size_t *cap,
                    const char *src, const char *dst, int is_exec)
{
	if (*n == *cap) {
		*cap = (*cap == 0) ? 16 : (*cap * 2);
		struct planned_file *grown = realloc(*plan, *cap * sizeof(**plan));
		if (!grown)
			return -1;
		*plan = grown;
	}
	(*plan)[*n].src = rice_strdup(src);
	(*plan)[*n].dst = rice_strdup(dst);
	(*plan)[*n].is_exec = is_exec;
	if (!(*plan)[*n].src || !(*plan)[*n].dst)
		return -1;
	(*n)++;
	return 0;
}

static void free_plan(struct planned_file *plan, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		free(plan[i].src);
		free(plan[i].dst);
	}
	free(plan);
}

static int collect_dir_files(const char *src_dir, const char *dst_dir, int is_exec,
                             struct planned_file **plan, size_t *n, size_t *cap)
{
	DIR *d = opendir(src_dir);
	if (!d)
		return -1;

	int rc = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *sc = path_join(src_dir, ent->d_name);
		char *dc = path_join(dst_dir, ent->d_name);
		if (!sc || !dc) {
			free(sc);
			free(dc);
			rc = -1;
			break;
		}
		struct stat st;
		if (lstat(sc, &st) == 0) {
			if (S_ISDIR(st.st_mode))
				rc = collect_dir_files(sc, dc, is_exec, plan, n, cap);
			else if (S_ISREG(st.st_mode))
				rc = add_plan(plan, n, cap, sc, dc, is_exec);
		}
		free(sc);
		free(dc);
		if (rc != 0)
			break;
	}
	closedir(d);
	return rc;
}

static int find_single_elf_recursive(const char *dir, char **found_out, int *count)
{
	DIR *d = opendir(dir);
	if (!d)
		return -1;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *child = path_join(dir, ent->d_name);
		if (!child) {
			closedir(d);
			return -1;
		}
		struct stat st;
		if (lstat(child, &st) == 0) {
			if (S_ISDIR(st.st_mode)) {
				find_single_elf_recursive(child, found_out, count);
			} else if (S_ISREG(st.st_mode) && is_elf_file(child)) {
				(*count)++;
				if (*count == 1)
					*found_out = rice_strdup(child);
			}
		}
		free(child);
	}
	closedir(d);
	return 0;
}

static int ends_with(const char *s, const char *suffix)
{
	size_t slen = strlen(s), suflen = strlen(suffix);
	return slen >= suflen && strcmp(s + slen - suflen, suffix) == 0;
}

static char *plan_extra_dest(const char *local_dir, const char *rel_dir, const char *name,
                             const char *bin_name, const char *full_path)
{
	size_t len = strlen(name);
	if (len == 0)
		return NULL;

	/* Manpages: <stem>.<1-8> or <stem>.<1-8>.gz (skip shared libs like .so.1) */
	char sec = '\0';
	size_t stem_len = 0;
	if (len > 5 && strcmp(name + len - 3, ".gz") == 0 &&
	    name[len - 5] == '.' && name[len - 4] >= '1' && name[len - 4] <= '8') {
		sec = name[len - 4];
		stem_len = len - 5;
	} else if (len > 2 && name[len - 2] == '.' && name[len - 1] >= '1' && name[len - 1] <= '8') {
		sec = name[len - 1];
		stem_len = len - 2;
	}
	if (sec && stem_len > 0 && strstr(name, ".so.") == NULL && !is_elf_file(full_path)) {
		char *sub = malloc(sizeof("share/man/manX/") + len);
		if (!sub)
			return NULL;
		snprintf(sub, sizeof("share/man/manX/") + len, "share/man/man%c/%s", sec, name);
		char *dst = path_join(local_dir, sub);
		free(sub);
		return dst;
	}

	int in_comp_dir = str_icase_contains(rel_dir, "completion") ||
	                  str_icase_contains(rel_dir, "autocomplete");

	if (ends_with(name, ".bash") && len > 5) {
		size_t slen = len - 5;
		size_t dlen = strlen("share/bash-completion/completions/") + slen + 1;
		char *dst_rel = malloc(dlen);
		if (!dst_rel)
			return NULL;
		snprintf(dst_rel, dlen, "share/bash-completion/completions/%.*s", (int)slen, name);
		char *dst = path_join(local_dir, dst_rel);
		free(dst_rel);
		return dst;
	}

	if (ends_with(name, ".fish") && len > 5) {
		size_t dlen = strlen("share/fish/vendor_completions.d/") + len + 1;
		char *dst_rel = malloc(dlen);
		if (!dst_rel)
			return NULL;
		snprintf(dst_rel, dlen, "share/fish/vendor_completions.d/%s", name);
		char *dst = path_join(local_dir, dst_rel);
		free(dst_rel);
		return dst;
	}

	if (name[0] == '_' && len > 1 &&
	    (in_comp_dir || (bin_name && strcmp(name + 1, bin_name) == 0))) {
		size_t dlen = strlen("share/zsh/site-functions/") + len + 1;
		char *dst_rel = malloc(dlen);
		if (!dst_rel)
			return NULL;
		snprintf(dst_rel, dlen, "share/zsh/site-functions/%s", name);
		char *dst = path_join(local_dir, dst_rel);
		free(dst_rel);
		return dst;
	}

	if (ends_with(name, ".zsh") && len > 4 && in_comp_dir) {
		size_t slen = len - 4;
		size_t dlen = strlen("share/zsh/site-functions/_") + slen + 1;
		char *dst_rel = malloc(dlen);
		if (!dst_rel)
			return NULL;
		snprintf(dst_rel, dlen, "share/zsh/site-functions/_%.*s", (int)slen, name);
		char *dst = path_join(local_dir, dst_rel);
		free(dst_rel);
		return dst;
	}

	return NULL;
}

static int collect_flat_extras(const char *dir, const char *rel_dir, const char *local_dir,
                               const char *bin_name, const char *elf_path,
                               struct planned_file **plan, size_t *n, size_t *cap)
{
	DIR *d = opendir(dir);
	if (!d)
		return 0;

	int rc = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *child = path_join(dir, ent->d_name);
		char *sub_rel = rel_dir[0] ? path_join(rel_dir, ent->d_name) : rice_strdup(ent->d_name);
		if (!child || !sub_rel) {
			free(child);
			free(sub_rel);
			rc = -1;
			break;
		}
		struct stat st;
		if (lstat(child, &st) == 0) {
			if (S_ISDIR(st.st_mode)) {
				rc = collect_flat_extras(child, sub_rel, local_dir, bin_name,
				                         elf_path, plan, n, cap);
			} else if (S_ISREG(st.st_mode) && strcmp(child, elf_path) != 0) {
				char *dst = plan_extra_dest(local_dir, rel_dir, ent->d_name,
				                            bin_name, child);
				if (dst) {
					rc = add_plan(plan, n, cap, child, dst, 0);
					free(dst);
				}
			}
		}
		free(child);
		free(sub_rel);
		if (rc != 0)
			break;
	}
	closedir(d);
	return rc;
}

/* Strip one enclosing directory if extract_dir contains a single directory and no files. */
static char *unwrap_single_dir(const char *extract_dir)
{
	DIR *d = opendir(extract_dir);
	if (!d)
		return rice_strdup(extract_dir);

	char *only = NULL;
	int entries = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		entries++;
		if (entries == 1)
			only = path_join(extract_dir, ent->d_name);
		else
			break;
	}
	closedir(d);

	if (entries == 1 && only) {
		struct stat st;
		if (lstat(only, &st) == 0 && S_ISDIR(st.st_mode))
			return only;
		free(only);
	}
	return rice_strdup(extract_dir);
}

static int plan_archive_layout(const char *extract_dir, const char *local_dir,
                               char **bin_name_inout, int explicit_name,
                               struct planned_file **plan, size_t *n_plan, size_t *cap_plan)
{
	char *root = unwrap_single_dir(extract_dir);
	if (!root)
		return RICE_ERR_GENERAL;

	static const struct {
		const char *sub;
		int is_exec;
	} dirs[] = {
		{"bin", 1}, {"lib", 0}, {"libexec", 1}, {"include", 0}, {"share", 0}, {NULL, 0}
	};

	int matched_layout = 0;
	for (size_t i = 0; dirs[i].sub; i++) {
		char *src_sub = path_join(root, dirs[i].sub);
		char *dst_sub = path_join(local_dir, dirs[i].sub);
		struct stat st;
		if (src_sub && dst_sub && lstat(src_sub, &st) == 0 && S_ISDIR(st.st_mode)) {
			matched_layout = 1;
			if (collect_dir_files(src_sub, dst_sub, dirs[i].is_exec, plan, n_plan, cap_plan) != 0) {
				free(src_sub);
				free(dst_sub);
				free(root);
				return RICE_ERR_FS;
			}
		}
		free(src_sub);
		free(dst_sub);
	}

	if (!matched_layout) {
		char *elf = NULL;
		int elf_count = 0;
		find_single_elf_recursive(root, &elf, &elf_count);
		if (elf_count == 1 && elf) {
			if (!explicit_name) {
				const char *eb = path_basename(elf);
				if (valid_bin_name(eb)) {
					char *nb = rice_strdup(eb);
					if (nb) {
						free(*bin_name_inout);
						*bin_name_inout = nb;
					}
				}
			}
			char *bin_dir = path_join(local_dir, "bin");
			char *dst = bin_dir ? path_join(bin_dir, *bin_name_inout) : NULL;
			int ok = (dst && add_plan(plan, n_plan, cap_plan, elf, dst, 1) == 0);
			if (ok && collect_flat_extras(root, "", local_dir, *bin_name_inout, elf,
			                              plan, n_plan, cap_plan) != 0)
				ok = 0;
			free(bin_dir);
			free(dst);
			free(elf);
			free(root);
			return ok ? RICE_OK : RICE_ERR_GENERAL;
		}
		free(elf);
		ui_err("unrecognized archive layout and no single ELF executable found");
		free(root);
		return RICE_ERR_SOURCE;
	}

	free(root);
	return (*n_plan > 0) ? RICE_OK : RICE_ERR_SOURCE;
}

static int bin_paths(char **home_out, char **local_out, char **bins_out)
{
	char *raw_home = get_home();
	if (!raw_home) {
		ui_err("HOME is not set");
		return RICE_ERR_FS;
	}
	char *home = path_normalize(raw_home);
	free(raw_home);
	if (!home)
		return RICE_ERR_FS;

	char *local_raw = path_join(home, ".local");
	char *local = local_raw ? path_normalize(local_raw) : NULL;
	free(local_raw);

	char *bins_raw = path_join(home, ".local/share/rice/bins");
	char *bins = bins_raw ? path_normalize(bins_raw) : NULL;
	free(bins_raw);

	if (!local || !bins) {
		free(home);
		free(local);
		free(bins);
		return RICE_ERR_GENERAL;
	}
	*home_out = home;
	*local_out = local;
	*bins_out = bins;
	return RICE_OK;
}

static int write_manifest(const char *bins_dir, const char *name, const char *source,
                          const char *tag, const struct planned_file *plan, size_t n_plan)
{
	if (strpbrk(source, "\r\n") != NULL || (tag && strpbrk(tag, "\r\n") != NULL)) {
		ui_err("invalid newline in manifest metadata");
		return RICE_ERR_ARGS;
	}
	if (mkdir_p(bins_dir) != 0)
		return RICE_ERR_FS;

	size_t fn_len = strlen(name) + strlen(".manifest") + 1;
	char *fn = malloc(fn_len);
	if (!fn)
		return RICE_ERR_GENERAL;
	snprintf(fn, fn_len, "%s.manifest", name);
	char *mpath = path_join(bins_dir, fn);
	free(fn);
	if (!mpath)
		return RICE_ERR_GENERAL;

	size_t tmp_len = strlen(mpath) + 8;
	char *tmp = malloc(tmp_len);
	if (!tmp) {
		free(mpath);
		return RICE_ERR_GENERAL;
	}
	snprintf(tmp, tmp_len, "%s.XXXXXX", mpath);
	int fd = mkstemp(tmp);
	if (fd < 0) {
		free(tmp);
		free(mpath);
		return RICE_ERR_FS;
	}

	FILE *f = fdopen(fd, "w");
	if (!f) {
		close(fd);
		unlink(tmp);
		free(tmp);
		free(mpath);
		return RICE_ERR_FS;
	}

	fprintf(f, "version=1\nname=%s\nsource=%s\ntag=%s\n",
	        name, source, tag ? tag : "");

	int rc = RICE_OK;
	for (size_t i = 0; i < n_plan; i++) {
		struct stat st;
		if (lstat(plan[i].dst, &st) != 0) {
			rc = RICE_ERR_FS;
			break;
		}
		char hex[65];
		rc = compute_sha256(plan[i].dst, hex);
		if (rc != RICE_OK)
			break;
		fprintf(f, "file=%s\t%llu\t%s\t%s\n",
		        plan[i].is_exec ? "exec" : "file",
		        (unsigned long long)st.st_size, hex, plan[i].dst);
	}

	if (fclose(f) != 0 || rc != RICE_OK || rename(tmp, mpath) != 0) {
		unlink(tmp);
		if (rc == RICE_OK)
			rc = RICE_ERR_FS;
	}

	free(tmp);
	free(mpath);
	return rc;
}

static int cmd_bin_list(void)
{
	char *home = NULL, *local = NULL, *bins = NULL;
	int rc = bin_paths(&home, &local, &bins);
	if (rc != RICE_OK)
		return rc;

	DIR *d = opendir(bins);
	if (!d) {
		ui_info("No binaries installed.");
		free(home);
		free(local);
		free(bins);
		return RICE_OK;
	}

	size_t nrows = 0, cap = 8;
	char **cells = malloc(cap * 3 * sizeof(*cells));
	if (!cells) {
		closedir(d);
		free(home);
		free(local);
		free(bins);
		return RICE_ERR_GENERAL;
	}

	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		size_t n = strlen(ent->d_name);
		if (n <= 9 || strcmp(ent->d_name + n - 9, ".manifest") != 0)
			continue;
		char *mpath = path_join(bins, ent->d_name);
		FILE *f = mpath ? fopen(mpath, "r") : NULL;
		if (f) {
			char name[256] = "", tag[256] = "", source[512] = "";
			char line[1024];
			while (fgets(line, sizeof(line), f)) {
				line[strcspn(line, "\r\n")] = '\0';
				if (strncmp(line, "name=", 5) == 0)
					snprintf(name, sizeof(name), "%s", line + 5);
				else if (strncmp(line, "tag=", 4) == 0)
					snprintf(tag, sizeof(tag), "%s", line + 4);
				else if (strncmp(line, "source=", 7) == 0)
					snprintf(source, sizeof(source), "%s", line + 7);
			}
			fclose(f);
			if (nrows == cap) {
				cap *= 2;
				char **grown = realloc(cells, cap * 3 * sizeof(*cells));
				if (!grown) {
					free(mpath);
					break;
				}
				cells = grown;
			}
			cells[nrows * 3 + 0] = rice_strdup(name);
			cells[nrows * 3 + 1] = rice_strdup(tag[0] ? tag : "-");
			cells[nrows * 3 + 2] = rice_strdup(source);
			nrows++;
		}
		free(mpath);
	}
	closedir(d);

	if (nrows == 0) {
		ui_info("No binaries installed.");
	} else {
		const char *headers[] = {"NAME", "VERSION", "SOURCE"};
		ui_table(stdout, 3, headers, nrows, (const char *const *)cells);
		ui_summary("%zu installed binary(ies)", nrows);
	}

	for (size_t i = 0; i < nrows * 3; i++)
		free(cells[i]);
	free(cells);
	free(home);
	free(local);
	free(bins);
	return RICE_OK;
}

static void prune_empty_parents(const char *file_path, const char *local_root)
{
	char *cur = rice_strdup(file_path);
	if (!cur)
		return;
	for (;;) {
		char *slash = strrchr(cur, '/');
		if (!slash || slash == cur)
			break;
		*slash = '\0';
		if (strcmp(cur, local_root) == 0 || !path_is_within(cur, local_root))
			break;
		/* Stop at top-level ~/.local/{bin,lib,libexec,include,share} */
		const char *rel = cur + strlen(local_root);
		if (rel[0] == '/' && strchr(rel + 1, '/') == NULL)
			break;
		if (rmdir(cur) != 0)
			break;
	}
	free(cur);
}

struct bin_remove_target {
	const char *name;
	char *mpath;
	struct manifest_entry *entries;
	size_t n_entries;
};

static int load_bin_manifest(const char *bins, const char *local, const char *name,
                             char **mpath_out, struct manifest_entry **entries_out,
                             size_t *n_entries_out)
{
	*mpath_out = NULL;
	*entries_out = NULL;
	*n_entries_out = 0;

	if (!valid_bin_name(name)) {
		ui_err("invalid binary name '%s'", name ? name : "");
		return RICE_ERR_ARGS;
	}

	size_t fn_len = strlen(name) + strlen(".manifest") + 1;
	char *fn = malloc(fn_len);
	if (!fn)
		return RICE_ERR_GENERAL;
	snprintf(fn, fn_len, "%s.manifest", name);
	char *mpath = path_join(bins, fn);
	free(fn);
	if (!mpath || !file_exists(mpath)) {
		ui_err("no manifest found for '%s'", name);
		free(mpath);
		return RICE_ERR_SOURCE;
	}

	FILE *f = fopen(mpath, "r");
	if (!f) {
		free(mpath);
		return RICE_ERR_FS;
	}

	int version_ok = 0, name_ok = 0;
	struct manifest_entry *entries = NULL;
	size_t n_entries = 0, cap_entries = 0;
	char line[2048];
	int parse_err = 0;

	while (fgets(line, sizeof(line), f)) {
		line[strcspn(line, "\r\n")] = '\0';
		if (line[0] == '\0')
			continue;
		if (strcmp(line, "version=1") == 0) {
			version_ok = 1;
		} else if (strncmp(line, "name=", 5) == 0) {
			if (strcmp(line + 5, name) != 0) {
				parse_err = 1;
				break;
			}
			name_ok = 1;
		} else if (strncmp(line, "source=", 7) == 0 || strncmp(line, "tag=", 4) == 0) {
			continue;
		} else if (strncmp(line, "file=", 5) == 0) {
			char *p = line + 5;
			char *t1 = strchr(p, '\t');
			char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
			char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
			if (!t1 || !t2 || !t3) {
				parse_err = 1;
				break;
			}
			*t1++ = '\0';
			*t2++ = '\0';
			*t3++ = '\0';
			if ((strcmp(p, "exec") != 0 && strcmp(p, "file") != 0) || strlen(t2) != 64) {
				parse_err = 1;
				break;
			}

			char *norm = path_normalize(t3);
			if (!norm || !path_is_within(norm, local) || strcmp(norm, local) == 0) {
				free(norm);
				parse_err = 1;
				break;
			}

			if (n_entries == cap_entries) {
				cap_entries = cap_entries ? cap_entries * 2 : 16;
				struct manifest_entry *grown = realloc(entries, cap_entries * sizeof(*entries));
				if (!grown) {
					free(norm);
					parse_err = 1;
					break;
				}
				entries = grown;
			}
			struct manifest_entry *e = &entries[n_entries++];
			snprintf(e->type, sizeof(e->type), "%s", p);
			char *size_end = NULL;
			errno = 0;
			unsigned long long parsed_size = strtoull(t1, &size_end, 10);
			if (t1[0] == '\0' || !isdigit((unsigned char)t1[0]) ||
			    errno != 0 || !size_end || *size_end != '\0') {
				n_entries--;
				free(norm);
				parse_err = 1;
				break;
			}
			e->size = parsed_size;
			memcpy(e->sha256, t2, 65);
			e->path = norm;
		} else {
			parse_err = 1;
			break;
		}
	}
	fclose(f);

	if (parse_err || !version_ok || !name_ok) {
		ui_err("invalid or corrupted manifest '%s'", mpath);
		for (size_t i = 0; i < n_entries; i++)
			free(entries[i].path);
		free(entries);
		free(mpath);
		return RICE_ERR_SOURCE;
	}

	*mpath_out = mpath;
	*entries_out = entries;
	*n_entries_out = n_entries;
	return RICE_OK;
}

static void remove_desktop_entry(const char *home, const char *name)
{
	char *apps = path_join(home, ".local/share/applications");
	if (apps) {
		size_t n = strlen(apps) + 1 + strlen(name) + 9;
		char *p = malloc(n);
		if (p) {
			snprintf(p, n, "%s/%s.desktop", apps, name);
			unlink(p);
			free(p);
		}
		free(apps);
	}
	char *icons = path_join(home, ".local/share/icons");
	if (icons) {
		const char *exts[] = {"png", "svg", "xpm", "ico", "jpg", "jpeg"};
		for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
			size_t n = strlen(icons) + 1 + strlen(name) + 1 + strlen(exts[i]) + 1;
			char *p = malloc(n);
			if (!p)
				break;
			snprintf(p, n, "%s/%s.%s", icons, name, exts[i]);
			unlink(p);
			free(p);
		}
		free(icons);
	}
}

static int cmd_bin_remove(int argc, char **argv)
{
	int force = 0;
	const char **names = calloc((size_t)(argc > 0 ? argc : 1), sizeof(*names));
	if (!names)
		return RICE_ERR_GENERAL;

	size_t n_names = 0;
	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--force") == 0) {
			force = 1;
		} else if (argv[i][0] == '-') {
			ui_err("unknown option '%s'", argv[i]);
			free(names);
			return RICE_ERR_ARGS;
		} else {
			int dup = 0;
			for (size_t j = 0; j < n_names; j++) {
				if (strcmp(names[j], argv[i]) == 0) {
					dup = 1;
					break;
				}
			}
			if (!dup)
				names[n_names++] = argv[i];
		}
	}

	if (n_names == 0) {
		free(names);
		return ui_err_usage("rice bin remove [-f] <name...>");
	}

	char *home = NULL, *local = NULL, *bins = NULL;
	int rc = bin_paths(&home, &local, &bins);
	if (rc != RICE_OK) {
		free(names);
		return rc;
	}

	struct bin_remove_target *targets = calloc(n_names, sizeof(*targets));
	if (!targets) {
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	/* Validate all requested binaries and manifests before deleting anything */
	size_t n_targets = 0;
	for (size_t i = 0; i < n_names; i++) {
		targets[i].name = names[i];
		rc = load_bin_manifest(bins, local, names[i],
		                       &targets[i].mpath, &targets[i].entries, &targets[i].n_entries);
		if (rc != RICE_OK)
			goto free_targets;
		n_targets++;
	}

	ui_info("Binaries to remove:");
	for (size_t i = 0; i < n_targets; i++)
		printf("  %s\n", targets[i].name);

	if (!force && !ui_confirm("Remove these binaries?")) {
		rc = RICE_ERR_CANCEL;
		goto free_targets;
	}

	for (size_t t = 0; t < n_targets; t++) {
		for (size_t i = 0; i < targets[t].n_entries; i++) {
			const char *p = targets[t].entries[i].path;
			struct stat st;
			if (lstat(p, &st) != 0) {
				if (errno != ENOENT)
					ui_warn("cannot stat '%s'", p);
				continue;
			}
			if (!S_ISREG(st.st_mode)) {
				ui_warn("preserving non-regular file '%s'", p);
				continue;
			}
			if ((unsigned long long)st.st_size != targets[t].entries[i].size) {
				ui_warn("preserving modified file '%s' (size changed)", p);
				continue;
			}
			char hex[65];
			if (compute_sha256(p, hex) != RICE_OK || strcmp(hex, targets[t].entries[i].sha256) != 0) {
				ui_warn("preserving modified file '%s' (checksum changed)", p);
				continue;
			}
			if (unlink(p) != 0) {
				ui_err("failed to remove '%s': %s", p, strerror(errno));
				rc = RICE_ERR_FS;
				goto free_targets;
			}
			prune_empty_parents(p, local);
		}

		if (unlink(targets[t].mpath) != 0) {
			rc = RICE_ERR_FS;
			goto free_targets;
		}
		remove_desktop_entry(home, targets[t].name);
		ui_ok("Removed %s", targets[t].name);
	}

free_targets:
	for (size_t t = 0; t < n_targets; t++) {
		for (size_t i = 0; i < targets[t].n_entries; i++)
			free(targets[t].entries[i].path);
		free(targets[t].entries);
		free(targets[t].mpath);
	}
	free(targets);
out:
	free(names);
	free(home);
	free(local);
	free(bins);
	return rc;
}

/* Move an existing file aside in its own directory so rollback rename() is atomic. */
static int backup_existing_file(const char *dst, char **bak_out)
{
	*bak_out = NULL;
	struct stat st;
	if (lstat(dst, &st) != 0)
		return (errno == ENOENT) ? 0 : -1;

	const char *slash = strrchr(dst, '/');
	if (!slash)
		return -1;
	size_t dlen = (size_t)(slash - dst);
	if (dlen == 0)
		dlen = 1;

	size_t blen = dlen + strlen("/.rice-bak-XXXXXX") + 1;
	char *bak = malloc(blen);
	if (!bak)
		return -1;
	snprintf(bak, blen, "%.*s/.rice-bak-XXXXXX", (int)dlen, dst);

	int fd = mkstemp(bak);
	if (fd < 0) {
		free(bak);
		return -1;
	}
	close(fd);

	if (rename(dst, bak) != 0) {
		unlink(bak);
		free(bak);
		return -1;
	}
	*bak_out = bak;
	return 0;
}

static void rollback_plan_files(const struct planned_file *plan, char **backups, size_t count)
{
	for (size_t j = 0; j < count; j++) {
		unlink(plan[j].dst);
		if (backups[j]) {
			rename(backups[j], plan[j].dst);
			free(backups[j]);
			backups[j] = NULL;
		}
	}
}

static const char *main_exec_path(const struct planned_file *plan, size_t n, const char *bin_name)
{
	const char *fallback = NULL;
	for (size_t i = 0; i < n; i++) {
		if (!plan[i].is_exec)
			continue;
		if (!fallback)
			fallback = plan[i].dst;
		const char *b = path_basename(plan[i].dst);
		if (b && strcmp(b, bin_name) == 0)
			return plan[i].dst;
	}
	return fallback;
}

static void maybe_create_desktop_entry(const char *home, const char *bin_name,
                                       const struct planned_file *plan, size_t n_plan,
                                       const char *icon_url)
{
	if (!ui_confirm("Create a .desktop launcher entry?"))
		return;

	const char *exec_path = main_exec_path(plan, n_plan, bin_name);
	if (!exec_path) {
		ui_warn("no executable found for desktop entry");
		return;
	}

	char *icon_path = NULL;
	if (icon_url) {
		char *icons_dir = path_join(home, ".local/share/icons");
		if (icons_dir && mkdir_p(icons_dir) == 0) {
			size_t nlen = strlen(bin_name) + sizeof(".png");
			char *icon_name = malloc(nlen);
			if (icon_name) {
				snprintf(icon_name, nlen, "%s.png", bin_name);
				icon_path = path_join(icons_dir, icon_name);
				if (icon_path && download_file(icon_url, icon_path) != RICE_OK) {
					ui_warn("failed to download icon, creating entry without icon");
					unlink(icon_path);
					free(icon_path);
					icon_path = NULL;
				}
				free(icon_name);
			}
		} else {
			ui_warn("failed to create icons directory, creating entry without icon");
		}
		free(icons_dir);
	}

	char *apps_dir = path_join(home, ".local/share/applications");
	char *desk_name = NULL;
	char *desk_path = NULL;
	if (!apps_dir || mkdir_p(apps_dir) != 0) {
		ui_warn("failed to create applications directory");
		goto desk_done;
	}
	size_t dlen = strlen(bin_name) + 9;
	desk_name = malloc(dlen);
	if (!desk_name)
		goto desk_done;
	snprintf(desk_name, dlen, "%s.desktop", bin_name);
	desk_path = path_join(apps_dir, desk_name);
	if (!desk_path)
		goto desk_done;
	FILE *f = fopen(desk_path, "w");
	if (!f) {
		ui_warn("failed to write '%s'", desk_path);
		goto desk_done;
	}
	fprintf(f, "[Desktop Entry]\nType=Application\nName=%s\nExec=%s\n", bin_name, exec_path);
	if (icon_path)
		fprintf(f, "Icon=%s\n", icon_path);
	fprintf(f, "Categories=Utility;\n");
	fclose(f);
	ui_ok("Created desktop entry '%s'", desk_path);

desk_done:
	free(desk_path);
	free(desk_name);
	free(apps_dir);
	free(icon_path);
}

static int install_bin_source(const char *source, const char *tag_opt, const char *name_opt)
{
	char *home = NULL, *local = NULL, *bins = NULL;
	int rc = bin_paths(&home, &local, &bins);
	if (rc != RICE_OK)
		return rc;

	char *tmpdir = make_private_tmpdir("rice-bin");
	if (!tmpdir) {
		rc = RICE_ERR_FS;
		goto out_paths;
	}

	char *local_file = NULL;
	char *resolved_tag = tag_opt ? rice_strdup(tag_opt) : NULL;
	char *bin_name = name_opt ? rice_strdup(name_opt) : NULL;
	char *icon_url = NULL;

	/* Parse GitHub release URLs (e.g. https://github.com/owner/repo[/releases/tag/v1.0]) */
	char *gh_repo = NULL;
	char *url_tag = NULL;
	if (strncmp(source, "https://github.com/", 19) == 0 ||
	    strncmp(source, "http://github.com/", 18) == 0) {
		const char *rest = strstr(source, "github.com/") + 11;
		char *copy = rice_strdup(rest);
		if (copy) {
			char *owner = copy;
			char *s1 = strchr(owner, '/');
			if (s1) {
				*s1++ = '\0';
				char *repo = s1;
				char *s2 = strchr(repo, '/');
				char *tail = NULL;
				if (s2) {
					*s2++ = '\0';
					tail = s2;
				}
				size_t rlen = strlen(repo);
				if (rlen > 4 && strcmp(repo + rlen - 4, ".git") == 0)
					repo[rlen - 4] = '\0';

				/* /releases/download/... is a direct asset URL, not a release API lookup */
				if (owner[0] != '\0' && repo[0] != '\0') {
					if (!bin_name)
						bin_name = rice_strdup(repo);
					if (!tail || strncmp(tail, "releases/download/", 18) != 0) {
						size_t grlen = strlen(owner) + 1 + strlen(repo) + 1;
						gh_repo = malloc(grlen);
						if (gh_repo)
							snprintf(gh_repo, grlen, "%s/%s", owner, repo);
						if (tail && strncmp(tail, "releases/tag/", 13) == 0 && tail[13] != '\0') {
							url_tag = rice_strdup(tail + 13);
							char *q = strpbrk(url_tag, "/?#");
							if (q)
								*q = '\0';
						}
					} else if (!resolved_tag && tail[18] != '\0') {
						const char *tstart = tail + 18;
						const char *tslash = strchr(tstart, '/');
						if (tslash && tslash > tstart) {
							size_t tlen = (size_t)(tslash - tstart);
							resolved_tag = malloc(tlen + 1);
							if (resolved_tag) {
								memcpy(resolved_tag, tstart, tlen);
								resolved_tag[tlen] = '\0';
							}
						}
					}
				}
			}
			free(copy);
		}
	} else if (strchr(source, '/') != NULL && source[0] != '/' &&
	           strncmp(source, "http://", 7) != 0 &&
	           strncmp(source, "https://", 8) != 0 &&
	           !file_exists(source)) {
		gh_repo = rice_strdup(source);
	}

	/* Best-effort launcher icon: favicon of the source host */
	const char *host = NULL;
	if (strncmp(source, "https://", 8) == 0)
		host = source + 8;
	else if (strncmp(source, "http://", 7) == 0)
		host = source + 7;
	else if (gh_repo)
		host = "github.com";
	if (host) {
		size_t hlen = strcspn(host, "/:?#");
		if (hlen > 0) {
			size_t ilen = strlen("https://www.google.com/s2/favicons?domain=&sz=128") + hlen + 1;
			icon_url = malloc(ilen);
			if (icon_url)
				snprintf(icon_url, ilen,
				         "https://www.google.com/s2/favicons?domain=%.*s&sz=128",
				         (int)hlen, host);
		}
	}

	if (strpbrk(source, "\r\n") != NULL || (resolved_tag && strpbrk(resolved_tag, "\r\n") != NULL)) {
		ui_err("invalid newline in source or tag");
		free(gh_repo);
		free(url_tag);
		rc = RICE_ERR_ARGS;
		goto cleanup;
	}

	if (file_exists(source)) {
		struct stat st;
		if (lstat(source, &st) != 0) {
			rc = RICE_ERR_FS;
		} else if (S_ISDIR(st.st_mode)) {
			ui_err("'%s' is a directory; expected a binary file or archive", source);
			rc = RICE_ERR_ARGS;
		} else {
			if (!bin_name)
				bin_name = derive_bin_name(source);
			if (!valid_bin_name(bin_name)) {
				ui_err("invalid binary name");
				rc = RICE_ERR_ARGS;
			} else {
				local_file = path_normalize(source);
				if (!local_file)
					rc = RICE_ERR_FS;
			}
		}
	} else if (gh_repo || strncmp(source, "http://", 7) == 0 || strncmp(source, "https://", 8) == 0) {
		if (!bin_name)
			bin_name = derive_bin_name(source);
		if (!valid_bin_name(bin_name)) {
			ui_err("invalid binary name");
			free(gh_repo);
			free(url_tag);
			rc = RICE_ERR_ARGS;
			goto cleanup;
		}
		if (gh_repo) {
		struct utsname uts;
		const char *arch = (uname(&uts) == 0) ? uts.machine : "x86_64";
		const char *effective_tag = resolved_tag ? resolved_tag : url_tag;

		size_t api_len = strlen("https://api.github.com/repos/") + strlen(gh_repo) + 64 +
		                 (effective_tag ? strlen(effective_tag) : 0);
		char *api_url = malloc(api_len);
		char *json_path = path_join(tmpdir, "release.json");
		if (!api_url || !json_path) {
			free(api_url);
			free(json_path);
			free(gh_repo);
			free(url_tag);
			rc = RICE_ERR_GENERAL;
			goto cleanup;
		}
		if (effective_tag)
			snprintf(api_url, api_len, "https://api.github.com/repos/%s/releases/tags/%s",
			         gh_repo, effective_tag);
		else
			snprintf(api_url, api_len, "https://api.github.com/repos/%s/releases/latest", gh_repo);

		rc = download_file(api_url, json_path);
		free(api_url);
		if (rc == RICE_OK) {
			FILE *jf = fopen(json_path, "r");
			if (!jf) {
				rc = RICE_ERR_FS;
			} else {
				fseek(jf, 0, SEEK_END);
				long jsz = ftell(jf);
				fseek(jf, 0, SEEK_SET);
				char *jbuf = (jsz > 0 && jsz < (8L << 20)) ? malloc((size_t)jsz + 1) : NULL;
				if (!jbuf || fread(jbuf, 1, (size_t)jsz, jf) != (size_t)jsz) {
					free(jbuf);
					fclose(jf);
					rc = RICE_ERR_SOURCE;
				} else {
					jbuf[jsz] = '\0';
					fclose(jf);
					char *rtag = NULL, *aurl = NULL, *aname = NULL;
					if (parse_github_release_json(jbuf, (size_t)jsz, arch, &rtag, &aurl, &aname) != 0) {
						ui_err("no compatible Linux '%s' release asset found for '%s'",
						       arch, gh_repo);
						rc = RICE_ERR_SOURCE;
					} else if (!valid_bin_name(aname)) {
						ui_err("invalid release asset name '%s'", aname);
						free(rtag);
						free(aurl);
						free(aname);
						rc = RICE_ERR_SOURCE;
					} else {
						if (!resolved_tag && rtag) {
							resolved_tag = rtag;
							rtag = NULL;
						}
						free(rtag);
						local_file = path_join(tmpdir, aname);
						rc = local_file ? download_file(aurl, local_file) : RICE_ERR_GENERAL;
						free(aurl);
						free(aname);
					}
					free(jbuf);
				}
			}
		}
		free(json_path);
		} else {
			const char *b = path_basename(source);
			local_file = path_join(tmpdir, (b && b[0]) ? b : "download");
			rc = local_file ? download_file(source, local_file) : RICE_ERR_GENERAL;
		}
	} else {
		ui_err("invalid binary source '%s'", source);
		rc = RICE_ERR_SOURCE;
	}
	free(gh_repo);
	free(url_tag);

	if (rc != RICE_OK || !local_file)
		goto cleanup;

	struct planned_file *plan = NULL;
	size_t n_plan = 0, cap_plan = 0;

	enum archive_type at = archive_type_from_name(local_file);
	if (at != ARCHIVE_NONE) {
		char *extract_dir = path_join(tmpdir, "extract");
		if (!extract_dir || mkdir_p(extract_dir) != 0) {
			rc = RICE_ERR_FS;
		} else {
			rc = archive_validate_and_extract(local_file, extract_dir);
			if (rc == RICE_OK)
				rc = plan_archive_layout(extract_dir, local, &bin_name,
				                         name_opt != NULL, &plan, &n_plan, &cap_plan);
		}
		free(extract_dir);
	} else {
		if (!is_elf_file(local_file)) {
			ui_err("'%s' is not a Linux ELF executable, AppImage, or supported archive",
			       local_file);
			rc = RICE_ERR_SOURCE;
		} else {
			char *bin_dir = path_join(local, "bin");
			char *dst = bin_dir ? path_join(bin_dir, bin_name) : NULL;
			if (!dst || add_plan(&plan, &n_plan, &cap_plan, local_file, dst, 1) != 0)
				rc = RICE_ERR_GENERAL;
			free(bin_dir);
			free(dst);
		}
	}

	if (rc != RICE_OK || n_plan == 0) {
		free_plan(plan, n_plan);
		goto cleanup;
	}

	ui_info("Planned installation for '%s':", bin_name);
	for (size_t i = 0; i < n_plan; i++)
		printf("  %s%s\n", plan[i].dst, file_exists(plan[i].dst) ? " (overwrite)" : "");

	if (!ui_confirm("Proceed with binary installation?")) {
		free_plan(plan, n_plan);
		rc = RICE_ERR_CANCEL;
		goto cleanup;
	}

	char **backups = calloc(n_plan, sizeof(*backups));
	if (!backups) {
		rc = RICE_ERR_GENERAL;
		free_plan(plan, n_plan);
		goto cleanup;
	}

	size_t installed_count = 0;
	for (size_t i = 0; i < n_plan; i++) {
		if (backup_existing_file(plan[i].dst, &backups[i]) != 0) {
			ui_err("failed to back up '%s'", plan[i].dst);
			rollback_plan_files(plan, backups, i);
			free(backups);
			rc = RICE_ERR_FS;
			free_plan(plan, n_plan);
			goto cleanup;
		}
		if (stage_copy_atomic(plan[i].src, plan[i].dst) != 0 ||
		    (plan[i].is_exec && chmod(plan[i].dst, 0755) != 0)) {
			ui_err("failed to install '%s'", plan[i].dst);
			rollback_plan_files(plan, backups, i + 1);
			free(backups);
			rc = RICE_ERR_FS;
			free_plan(plan, n_plan);
			goto cleanup;
		}
		installed_count++;
	}

	rc = write_manifest(bins, bin_name, source, resolved_tag, plan, n_plan);
	if (rc != RICE_OK) {
		rollback_plan_files(plan, backups, installed_count);
	} else {
		for (size_t j = 0; j < n_plan; j++) {
			if (backups[j]) {
				unlink(backups[j]);
				free(backups[j]);
			}
		}
		ui_ok("Installed %s (%zu file(s))", bin_name, installed_count);
		maybe_create_desktop_entry(home, bin_name, plan, n_plan, icon_url);
	}
	free(backups);
	free_plan(plan, n_plan);

cleanup:
	free(icon_url);
	free(bin_name);
	free(resolved_tag);
	free(local_file);
	rm_rf(tmpdir);
	free(tmpdir);
out_paths:
	free(home);
	free(local);
	free(bins);
	return rc;
}

int cmd_bin(int argc, char **argv)
{
	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0)
			return ui_print_cmd_help("bin");
	}

	if (argc < 1)
		return ui_err_usage("rice bin <source|list|remove> ...");

	if (strcmp(argv[0], "list") == 0 || strcmp(argv[0], "ls") == 0) {
		if (argc != 1)
			return ui_err_usage("rice bin list");
		return cmd_bin_list();
	}
	if (strcmp(argv[0], "remove") == 0 || strcmp(argv[0], "rm") == 0)
		return cmd_bin_remove(argc - 1, argv + 1);

	const char *source = NULL;
	const char *pos_name = NULL;
	const char *opt_name = NULL;
	const char *tag = NULL;

	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--tag") == 0) {
			if (i + 1 >= argc) {
				ui_err("'--tag' requires a value");
				return RICE_ERR_ARGS;
			}
			if (tag) {
				ui_err("duplicate '--tag' option");
				return RICE_ERR_ARGS;
			}
			tag = argv[++i];
		} else if (strcmp(argv[i], "--name") == 0) {
			if (i + 1 >= argc) {
				ui_err("'--name' requires a value");
				return RICE_ERR_ARGS;
			}
			if (opt_name) {
				ui_err("duplicate '--name' option");
				return RICE_ERR_ARGS;
			}
			opt_name = argv[++i];
		} else if (argv[i][0] == '-') {
			ui_err("unknown option '%s'", argv[i]);
			return RICE_ERR_ARGS;
		} else if (!source) {
			source = argv[i];
		} else if (!pos_name) {
			pos_name = argv[i];
		} else {
			return ui_err_usage("rice bin <source> [name] [--tag <version>] [--name <name>]");
		}
	}

	if (!source)
		return ui_err_usage("rice bin <source> [name] [--tag <version>] [--name <name>]");

	const char *name = opt_name ? opt_name : pos_name;
	return install_bin_source(source, tag, name);
}
