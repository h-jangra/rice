#include "rice.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int repo_paths(char **home_out, char **repo_out)
{
	char *raw_home = get_home();
	if (!raw_home) {
		ui_err("HOME is not set");
		return RICE_ERR_FS;
	}
	char *home = path_normalize(raw_home);
	free(raw_home);
	if (!home) {
		ui_err("failed to resolve HOME");
		return RICE_ERR_FS;
	}
	char *repo = path_join(home, ".rice");
	if (!repo) {
		free(home);
		return RICE_ERR_GENERAL;
	}
	*home_out = home;
	*repo_out = repo;
	return RICE_OK;
}

/* Run git with --git-dir and --work-tree prepended (mode: 0=tty, 1=capture, 2=quiet). */
static int run_git_exec(const char *repo, const char *home, int mode, char **out,
                        const char *spinner_label, const char *target,
                        int extra_argc, char **extra_argv)
{
	char stack_gd[512], stack_wt[512];
	char *stack_argv[32];

	size_t gd_len = strlen("--git-dir=") + strlen(repo) + 1;
	size_t wt_len = strlen("--work-tree=") + strlen(home) + 1;
	char *gd = (gd_len <= sizeof(stack_gd)) ? stack_gd : malloc(gd_len);
	char *wt = (wt_len <= sizeof(stack_wt)) ? stack_wt : malloc(wt_len);
	int total = 6 + extra_argc;
	char **argv = (total <= 32) ? stack_argv : malloc((size_t)total * sizeof(*argv));
	if (!gd || !wt || !argv) {
		if (gd != stack_gd) free(gd);
		if (wt != stack_wt) free(wt);
		if (argv != stack_argv) free(argv);
		return -1;
	}
	snprintf(gd, gd_len, "--git-dir=%s", repo);
	snprintf(wt, wt_len, "--work-tree=%s", home);

	argv[0] = "git";
	argv[1] = "-C";
	argv[2] = (char *)home;
	argv[3] = gd;
	argv[4] = wt;
	for (int i = 0; i < extra_argc; i++)
		argv[5 + i] = extra_argv[i];
	argv[5 + extra_argc] = NULL;

	int rc;
	if (mode == 1)
		rc = run_process_capture(argv, out);
	else if (mode == 2)
		rc = run_process_spinner(argv, NULL, out, spinner_label, target);
	else
		rc = run_process(argv);

	if (gd != stack_gd) free(gd);
	if (wt != stack_wt) free(wt);
	if (argv != stack_argv) free(argv);
	return rc;
}

static int run_git_argv(const char *repo, const char *home, int capture, char **out,
                        int extra_argc, char **extra_argv)
{
	return run_git_exec(repo, home, capture ? 1 : 0, out, NULL, NULL, extra_argc, extra_argv);
}

static char *git_read_line(const char *repo, const char *home, int extra_argc, char **extra_argv)
{
	char *out = NULL;
	if (run_git_exec(repo, home, 1, &out, NULL, NULL, extra_argc, extra_argv) != 0 || !out) {
		free(out);
		return NULL;
	}
	out[strcspn(out, "\r\n")] = '\0';
	return out;
}

static int run_git_quiet_target(const char *repo, const char *home, const char *spinner_label,
                                const char *target, const char *fail_msg,
                                int extra_argc, char **extra_argv)
{
	char *err_out = NULL;
	int rc = run_git_exec(repo, home, 2, &err_out, spinner_label, target, extra_argc, extra_argv);
	if (rc != 0 && fail_msg) {
		ui_err("%s", fail_msg);
		ui_diag(err_out);
	}
	free(err_out);
	return rc;
}

static int run_git_quiet(const char *repo, const char *home, const char *spinner_label,
                         const char *fail_msg, int extra_argc, char **extra_argv)
{
	return run_git_quiet_target(repo, home, spinner_label, NULL, fail_msg, extra_argc, extra_argv);
}

static void unquote_git_path(char *s)
{
	size_t len = strlen(s);
	if (len < 2 || s[0] != '"' || s[len - 1] != '"')
		return;

	char *w = s;
	const char *r = s + 1;
	const char *end = s + len - 1;
	while (r < end) {
		if (*r == '\\' && r + 1 < end) {
			r++;
			if (*r >= '0' && *r <= '7') {
				unsigned int val = 0;
				for (int k = 0; k < 3 && r < end && *r >= '0' && *r <= '7'; k++, r++)
					val = (val << 3) | (unsigned int)(*r - '0');
				*w++ = (char)val;
			} else {
				switch (*r) {
				case 'a': *w++ = '\a'; break;
				case 'b': *w++ = '\b'; break;
				case 'f': *w++ = '\f'; break;
				case 'n': *w++ = '\n'; break;
				case 'r': *w++ = '\r'; break;
				case 't': *w++ = '\t'; break;
				case 'v': *w++ = '\v'; break;
				default:  *w++ = *r; break;
				}
				r++;
			}
		} else {
			*w++ = *r++;
		}
	}
	*w = '\0';
}

static int split_lines(char *text, char ***out_lines, size_t *out_n)
{
	size_t cap = 16, n = 0;
	char **lines = malloc(cap * sizeof(*lines));
	if (!lines)
		return -1;

	char *saveptr = NULL;
	for (char *tok = strtok_r(text, "\n", &saveptr); tok; tok = strtok_r(NULL, "\n", &saveptr)) {
		if (tok[0] == '\0')
			continue;
		if (n == cap) {
			cap *= 2;
			char **grown = realloc(lines, cap * sizeof(*lines));
			if (!grown) {
				free(lines);
				return -1;
			}
			lines = grown;
		}
		unquote_git_path(tok);
		lines[n++] = tok;
	}
	*out_lines = lines;
	*out_n = n;
	return 0;
}

static void free_str_list(char **list, size_t n)
{
	if (!list)
		return;
	for (size_t i = 0; i < n; i++)
		free(list[i]);
	free(list);
}

static int cmp_str_p(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;
	return strcmp(sa, sb);
}

static int str_list_contains(char *const *sorted, size_t n, const char *key)
{
	if (n == 0 || !sorted)
		return 0;
	return bsearch(&key, sorted, n, sizeof(*sorted), cmp_str_p) != NULL;
}

static int index_update_skip_worktree(const char *repo, const char *home,
                                      char *const *paths, size_t n_paths, int enable)
{
	for (size_t off = 0; off < n_paths; off += 64) {
		size_t chunk = (n_paths - off > 64) ? 64 : (n_paths - off);
		char *u_args[67];
		u_args[0] = "update-index";
		u_args[1] = enable ? "--skip-worktree" : "--no-skip-worktree";
		u_args[2] = "--";
		for (size_t k = 0; k < chunk; k++)
			u_args[3 + k] = paths[off + k];
		if (run_git_quiet(repo, home, NULL, NULL, (int)(3 + chunk), u_args) != 0)
			return -1;
	}
	return 0;
}

static int index_get_paths(const char *repo, const char *home, int want_adopted,
                           char ***out_paths, size_t *out_n)
{
	*out_paths = NULL;
	*out_n = 0;

	char *ls_args[] = {"-c", "core.quotePath=false", "ls-files", "--full-name", "-v"};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 5, ls_args) != 0 || !out) {
		free(out);
		return -1;
	}

	size_t cap = 16, n = 0;
	char **list = malloc(cap * sizeof(*list));
	if (!list) {
		free(out);
		return -1;
	}

	char *saveptr = NULL;
	for (char *line = strtok_r(out, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		if (strlen(line) < 3 || line[1] != ' ')
			continue;
		int is_skip = (line[0] == 'S' || line[0] == 's');
		if ((want_adopted && is_skip) || (!want_adopted && !is_skip))
			continue;
		if (n == cap) {
			cap *= 2;
			char **grown = realloc(list, cap * sizeof(*list));
			if (!grown) {
				free_str_list(list, n);
				free(out);
				return -1;
			}
			list = grown;
		}
		list[n] = rice_strdup(line + 2);
		if (!list[n]) {
			free_str_list(list, n);
			free(out);
			return -1;
		}
		unquote_git_path(list[n]);
		n++;
	}
	free(out);

	if (n > 1)
		qsort(list, n, sizeof(*list), cmp_str_p);
	*out_paths = list;
	*out_n = n;
	return 0;
}

static int apply_adopted_set(const char *repo, const char *home,
                             char *const *adopted_sorted, size_t n_adopted)
{
	char *ls_args[] = {"-c", "core.quotePath=false", "ls-files", "--full-name"};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 4, ls_args) != 0 || !out) {
		free(out);
		return -1;
	}

	char **all = NULL;
	size_t n_all = 0;
	if (split_lines(out, &all, &n_all) != 0) {
		free(out);
		return -1;
	}

	size_t n_skip = 0;
	char **to_skip = malloc((n_all ? n_all : 1) * sizeof(*to_skip));
	if (!to_skip) {
		free(all);
		free(out);
		return -1;
	}
	for (size_t i = 0; i < n_all; i++) {
		if (!str_list_contains(adopted_sorted, n_adopted, all[i]))
			to_skip[n_skip++] = all[i];
	}

	int rc = index_update_skip_worktree(repo, home, to_skip, n_skip, 1);
	free(to_skip);
	free(all);
	free(out);
	return rc;
}

static char *skip_ws_tokens(char *s, int n_tokens)
{
	for (int i = 0; i < n_tokens; i++) {
		while (*s && *s != ' ')
			s++;
		while (*s == ' ')
			s++;
		if (*s == '\0')
			return NULL;
	}
	return s;
}

static int ensure_adoption_migrated(const char *repo, const char *home)
{
	char *chk_args[] = {"config", "--get", "rice.adoptionVersion"};
	char *ver = NULL;
	int ver_rc = run_git_argv(repo, home, 1, &ver, 3, chk_args);
	if (ver_rc == 0 && ver) {
		ver[strcspn(ver, "\r\n")] = '\0';
		if (strcmp(ver, "2") == 0) {
			free(ver);
			return RICE_OK;
		}
		if (strcmp(ver, "1") == 0) {
			char **skipped = NULL;
			size_t n_skipped = 0;
			int got = index_get_paths(repo, home, 0, &skipped, &n_skipped);
			free_str_list(skipped, n_skipped);
			if (got == 0 && n_skipped > 0) {
				free(ver);
				char *bump[] = {"config", "rice.adoptionVersion", "2"};
				run_git_quiet(repo, home, NULL, NULL, 3, bump);
				return RICE_OK;
			}
		}
	}
	free(ver);

	/* Preserve genuinely staged changes in the index; mark all other index entries skip-worktree */
	char *st_args[] = {"-c", "core.quotePath=false", "-c", "status.relativePaths=false",
	                   "status", "--porcelain=v2", "--untracked-files=no"};
	char *st_out = NULL;
	if (run_git_argv(repo, home, 1, &st_out, 7, st_args) != 0 || !st_out) {
		free(st_out);
		return RICE_ERR_GENERAL;
	}

	size_t n_staged = 0, cap_staged = 16;
	char **staged = malloc(cap_staged * sizeof(*staged));
	if (!staged) {
		free(st_out);
		return RICE_ERR_GENERAL;
	}

	char *saveptr = NULL;
	for (char *line = strtok_r(st_out, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		if (strlen(line) < 5 || line[2] == '.')
			continue;
		char *path = NULL;
		if (line[0] == '1' && line[1] == ' ') {
			path = skip_ws_tokens(line, 8);
		} else if (line[0] == '2' && line[1] == ' ') {
			path = skip_ws_tokens(line, 9);
			if (path) {
				char *tab = strchr(path, '\t');
				if (tab)
					*tab = '\0';
			}
		} else if (line[0] == 'u' && line[1] == ' ') {
			path = skip_ws_tokens(line, 10);
		}
		if (!path)
			continue;
		if (n_staged == cap_staged) {
			cap_staged *= 2;
			char **g = realloc(staged, cap_staged * sizeof(*staged));
			if (!g) {
				free_str_list(staged, n_staged);
				free(st_out);
				return RICE_ERR_GENERAL;
			}
			staged = g;
		}
		staged[n_staged] = rice_strdup(path);
		if (!staged[n_staged]) {
			free_str_list(staged, n_staged);
			free(st_out);
			return RICE_ERR_GENERAL;
		}
		n_staged++;
	}
	free(st_out);

	if (n_staged > 1)
		qsort(staged, n_staged, sizeof(*staged), cmp_str_p);

	if (apply_adopted_set(repo, home, staged, n_staged) != 0) {
		free_str_list(staged, n_staged);
		return RICE_ERR_GENERAL;
	}
	free_str_list(staged, n_staged);

	char *set_args[] = {"config", "rice.adoptionVersion", "2"};
	if (run_git_quiet(repo, home, NULL, "failed to record adoption version", 3, set_args) != 0)
		return RICE_ERR_GENERAL;

	ui_info("Migrated repository to per-machine adoption (use 'rice add <path>' to adopt files)");
	return RICE_OK;
}

static int ensure_repo_exists(const char *repo, const char *home)
{
	if (!file_exists(repo)) {
		ui_err("repository not initialized (run 'rice init')");
		return RICE_ERR_SOURCE;
	}
	char *check[] = {"rev-parse", "--is-inside-work-tree"};
	char *out = NULL;
	int rc = run_git_argv(repo, home, 1, &out, 2, check);
	free(out);
	if (rc != 0) {
		ui_err("invalid repository at %s", repo);
		return RICE_ERR_SOURCE;
	}
	return ensure_adoption_migrated(repo, home);
}

static int open_repo(char **home_out, char **repo_out)
{
	int rc = repo_paths(home_out, repo_out);
	if (rc != RICE_OK)
		return rc;
	rc = ensure_repo_exists(*repo_out, *home_out);
	if (rc != RICE_OK) {
		free(*home_out);
		free(*repo_out);
		*home_out = NULL;
		*repo_out = NULL;
	}
	return rc;
}

static int resolve_home_path(const char *input, const char *home, const char *repo,
                             int reject_home_and_repo, int follow_leaf, char **norm_out)
{
	if (!input || input[0] == '\0') {
		ui_err("empty path");
		return RICE_ERR_ARGS;
	}

	char *joined = NULL;
	if (!follow_leaf && path_is_symlink(input)) {
		const char *slash = strrchr(input, '/');
		if (slash && slash != input) {
			size_t plen = (size_t)(slash - input);
			char *parent = malloc(plen + 1);
			if (parent) {
				memcpy(parent, input, plen);
				parent[plen] = '\0';
				char *norm_parent = path_normalize(parent);
				free(parent);
				if (norm_parent) {
					joined = path_join(norm_parent, slash + 1);
					free(norm_parent);
				}
			}
		} else {
			char *norm_parent = path_normalize(slash ? "/" : ".");
			if (norm_parent) {
				joined = path_join(norm_parent, slash ? slash + 1 : input);
				free(norm_parent);
			}
		}
	} else {
		joined = path_normalize(input);
	}
	if (!joined) {
		ui_err("invalid path '%s'", input);
		return RICE_ERR_FS;
	}

	if (!path_is_within(joined, home)) {
		ui_err("path '%s' is outside HOME", input);
		free(joined);
		return RICE_ERR_ARGS;
	}

	if (reject_home_and_repo) {
		if (strcmp(joined, home) == 0) {
			ui_err("cannot add HOME directory itself");
			free(joined);
			return RICE_ERR_ARGS;
		}
		if (path_is_within(joined, repo)) {
			ui_err("cannot add repository directory '%s'", repo);
			free(joined);
			return RICE_ERR_ARGS;
		}
	}

	*norm_out = joined;
	return RICE_OK;
}

static int looks_like_secret(const char *path)
{
	const char *base = strrchr(path, '/');
	base = base ? base + 1 : path;

	if (strcmp(base, ".env") == 0 || strncmp(base, ".env.", 5) == 0)
		return 1;
	if (strcmp(base, "id_rsa") == 0 || strcmp(base, "id_ed25519") == 0 ||
	    strcmp(base, "id_ecdsa") == 0 || strcmp(base, "id_dsa") == 0)
		return 1;
	if (strcmp(base, ".netrc") == 0 || strcmp(base, ".npmrc") == 0)
		return 1;

	size_t len = strlen(base);
	if ((len > 4 && strcmp(base + len - 4, ".pem") == 0) ||
	    (len > 4 && strcmp(base + len - 4, ".key") == 0))
		return 1;

	if (strstr(path, "/.aws/credentials") || strstr(path, "/.config/gcloud/"))
		return 1;

	return 0;
}

static char *normalize_remote_url(const char *input)
{
	if (!input || input[0] == '\0')
		return NULL;

	if (strncmp(input, "http://", 7) == 0 || strncmp(input, "https://", 8) == 0 ||
	    strncmp(input, "ssh://", 6) == 0 || strncmp(input, "git://", 6) == 0 ||
	    strncmp(input, "file://", 7) == 0 || strncmp(input, "git@", 4) == 0 ||
	    input[0] == '/' || input[0] == '.' || file_exists(input)) {
		size_t n = strlen(input) + 1;
		char *copy = malloc(n);
		if (copy)
			memcpy(copy, input, n);
		return copy;
	}

	size_t len = strlen(input);
	while (len > 0 && input[len - 1] == '/')
		len--;

	int has_dot_git = (len > 4 && strncmp(input + len - 4, ".git", 4) == 0);
	const char *suffix = has_dot_git ? "" : ".git";

	if (strncmp(input, "github.com/", 11) == 0 ||
	    strncmp(input, "gitlab.com/", 11) == 0 ||
	    strncmp(input, "codeberg.org/", 13) == 0) {
		size_t out_len = strlen("https://") + len + strlen(suffix) + 1;
		char *out = malloc(out_len);
		if (out)
			snprintf(out, out_len, "https://%.*s%s", (int)len, input, suffix);
		return out;
	}

	if (strchr(input, '/') != NULL && strchr(input, ':') == NULL) {
		size_t out_len = strlen("https://github.com/") + len + strlen(suffix) + 1;
		char *out = malloc(out_len);
		if (out)
			snprintf(out, out_len, "https://github.com/%.*s%s", (int)len, input, suffix);
		return out;
	}

	size_t n = strlen(input) + 1;
	char *copy = malloc(n);
	if (copy)
		memcpy(copy, input, n);
	return copy;
}

static char *detect_remote_default_branch(const char *repo, const char *home)
{
	char *ls_args[] = {"ls-remote", "--symref", "origin", "HEAD"};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 4, ls_args) == 0 && out) {
		const char *prefix = "ref: refs/heads/";
		char *line = strstr(out, prefix);
		if (line) {
			line += strlen(prefix);
			size_t blen = strcspn(line, "\t\r\n");
			if (blen > 0) {
				char *branch = malloc(blen + 1);
				if (branch) {
					memcpy(branch, line, blen);
					branch[blen] = '\0';
				}
				free(out);
				return branch;
			}
		}
	}
	free(out);

	/* No show-ref fallback: callers detect the branch on a fresh repo, where
	 * remote-tracking refs cannot exist before the first fetch. */
	return NULL;
}

static int git_fetch_filtered(const char *repo, const char *home, const char *label,
                              const char *target, const char *remote_name,
                              const char *remote_disp, const char *refspec,
                              int allow_fallback)
{
	const char *rem = remote_name ? remote_name : "origin";
	char *f_args[] = {"fetch", "--filter=blob:none", "--no-tags", (char *)rem, (char *)refspec};
	char *err_out = NULL;
	int rc = run_git_exec(repo, home, 2, &err_out, label, target, 5, f_args);
	int unsupported = (err_out && strstr(err_out, "filtering not recognized") != NULL);

	if (unsupported && allow_fallback) {
		free(err_out);
		err_out = NULL;
		char *fb_args[] = {"fetch", "--no-tags", (char *)rem, (char *)refspec};
		rc = run_git_exec(repo, home, 2, &err_out, label, target, 4, fb_args);
		unsupported = 0;
	}

	if (rc != 0 || unsupported) {
		if (unsupported) {
			ui_err("remote '%s' does not support partial-clone filtering",
			       remote_disp ? remote_disp : "origin");
		} else {
			ui_err("failed to fetch from remote '%s'",
			       remote_disp ? remote_disp : "origin");
			ui_diag(err_out);
		}
		free(err_out);
		return -1;
	}
	free(err_out);
	return 0;
}

/* Append constant-valued config keys directly: one file write instead of one
 * git-config fork per key. Variable values still go through git config. */
static int append_config(const char *repo, const char *text)
{
	char *path = path_join(repo, "config");
	if (!path)
		return -1;
	FILE *f = fopen(path, "a");
	free(path);
	if (!f)
		return -1;
	int ok = fputs(text, f) >= 0;
	if (fclose(f) != 0)
		ok = 0;
	return ok ? 0 : -1;
}

static int init_repo_at(const char *repo, const char *home, const char *remote,
                        const char *branch)
{
	char *init_args[] = {"git", "init", "--bare", (char *)repo, NULL};
	char *init_out = NULL;
	if (run_process_spinner(init_args, NULL, &init_out, "Initializing", repo) != 0) {
		ui_err("failed to initialize bare repository");
		ui_diag(init_out);
		free(init_out);
		return RICE_ERR_GENERAL;
	}
	free(init_out);

	char *cfg_wt[] = {"config", "core.worktree", (char *)home};
	if (run_git_quiet(repo, home, NULL, "failed to configure repository", 3, cfg_wt) != 0) {
		rm_rf(repo);
		return RICE_ERR_GENERAL;
	}
	if (append_config(repo, "\n[status]\n\tshowUntrackedFiles = no\n"
	                        "[push]\n\tautoSetupRemote = true\n"
	                        "[rice]\n\tadoptionVersion = 2\n") != 0) {
		ui_err("failed to configure repository");
		rm_rf(repo);
		return RICE_ERR_GENERAL;
	}

	if (remote) {
		char *norm_remote = normalize_remote_url(remote);
		if (!norm_remote) {
			rm_rf(repo);
			return RICE_ERR_GENERAL;
		}

		char *add_rem[] = {"remote", "add", "origin", norm_remote};
		if (run_git_quiet(repo, home, NULL, "failed to configure remote", 4, add_rem) != 0) {
			free(norm_remote);
			rm_rf(repo);
			return RICE_ERR_GENERAL;
		}
		if (append_config(repo, "\n[remote \"origin\"]\n\tpromisor = true\n"
		                        "\tpartialclonefilter = blob:none\n") != 0) {
			ui_err("failed to configure remote");
			free(norm_remote);
			rm_rf(repo);
			return RICE_ERR_GENERAL;
		}

		/* Detect default branch before fetching unless a branch was explicitly requested */
		char *def_branch = branch ? rice_strdup(branch) : detect_remote_default_branch(repo, home);
		if (branch && !def_branch) {
			free(norm_remote);
			rm_rf(repo);
			return RICE_ERR_GENERAL;
		}
		if (def_branch) {
			char refspec[512];
			snprintf(refspec, sizeof(refspec), "+refs/heads/%s:refs/remotes/origin/%s",
			         def_branch, def_branch);

			char *cfg_fetch[] = {"config", "remote.origin.fetch", refspec};
			if (run_git_quiet(repo, home, NULL, "failed to configure fetch refspec", 3, cfg_fetch) != 0) {
				free(norm_remote);
				free(def_branch);
				rm_rf(repo);
				return RICE_ERR_GENERAL;
			}

			if (git_fetch_filtered(repo, home, "Fetching metadata", norm_remote,
			                       "origin", remote, refspec, 0) != 0) {
				free(norm_remote);
				free(def_branch);
				rm_rf(repo);
				return RICE_ERR_SOURCE;
			}

			char remote_ref[256], head_ref[256];
			snprintf(remote_ref, sizeof(remote_ref), "refs/remotes/origin/%s", def_branch);
			snprintf(head_ref, sizeof(head_ref), "refs/heads/%s", def_branch);

			/* --track also writes branch.<b>.remote/merge, replacing two git-config calls */
			char *br_args[] = {"branch", "--track", "-f", def_branch, remote_ref};
			char *sym_args[] = {"symbolic-ref", "HEAD", head_ref};
			/* Populate index from HEAD trees (no blobs downloaded) so status doesn't show staged deletions */
			char *rt_args[] = {"read-tree", "HEAD"};

			run_git_quiet(repo, home, NULL, NULL, 5, br_args);
			run_git_quiet(repo, home, NULL, NULL, 3, sym_args);
			run_git_quiet(repo, home, NULL, NULL, 2, rt_args);
			/* Mark inherited remote files inactive until explicitly adopted with rice add */
			apply_adopted_set(repo, home, NULL, 0);
			free(def_branch);
		}
		/* No def_branch: remote add already wrote the wildcard fetch refspec. */
		free(norm_remote);
	}

	/* Every step above was checked as it ran and adoptionVersion was just set,
	 * so re-validating the fresh repo would only fork git twice more. */
	return RICE_OK;
}

static int open_repo_or_external(const char *ext_repo, const char *ext_branch,
                                 char **home_out, char **repo_out)
{
	if (!ext_repo)
		return open_repo(home_out, repo_out);

	char *home = NULL, *unused_repo = NULL;
	int rc = repo_paths(&home, &unused_repo);
	free(unused_repo);
	if (rc != RICE_OK)
		return rc;

	char *tmp_repo = make_private_tmpdir("rice-ext");
	if (!tmp_repo) {
		free(home);
		return RICE_ERR_FS;
	}

	rc = init_repo_at(tmp_repo, home, ext_repo, ext_branch);
	if (rc != RICE_OK) {
		rm_rf(tmp_repo);
		free(tmp_repo);
		free(home);
		return rc;
	}

	*home_out = home;
	*repo_out = tmp_repo;
	return RICE_OK;
}

static char *make_backup_path(const char *home, const char *prefix)
{
	char *backups = path_join(home, ".local/share/rice/backups");
	if (!backups || mkdir_p(backups) != 0) {
		free(backups);
		return NULL;
	}

	time_t now = time(NULL);
	struct tm tm_now;
	localtime_r(&now, &tm_now);
	char ts[32];
	strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm_now);

	for (int seq = 0; seq < 1000; seq++) {
		char name[80];
		if (seq == 0)
			snprintf(name, sizeof(name), "%s%s", prefix, ts);
		else
			snprintf(name, sizeof(name), "%s%s-%d", prefix, ts, seq);
		char *cand = path_join(backups, name);
		if (!cand)
			break;
		if (!file_exists(cand)) {
			free(backups);
			return cand;
		}
		free(cand);
	}
	free(backups);
	return NULL;
}

static int reinit_repo_with_backup(const char *home, const char *repo,
                                   const char *remote, int force)
{
	if (!force) {
		if (!isatty(STDIN_FILENO)) {
			ui_err("repository already exists at %s (use --force to reinitialize)", repo);
			return RICE_ERR_GENERAL;
		}
		if (!ui_confirm("Reinitialize repository?"))
			return RICE_ERR_CANCEL;
	}

	char *staging = path_join(home, ".rice-tmp-XXXXXX");
	if (!staging || !mkdtemp(staging)) {
		free(staging);
		ui_err("failed to create staging directory");
		return RICE_ERR_FS;
	}
	rmdir(staging);

	int rc = init_repo_at(staging, home, remote, NULL);
	if (rc != RICE_OK) {
		rm_rf(staging);
		free(staging);
		return rc;
	}

	char *backup_path = make_backup_path(home, "repo-");
	if (!backup_path) {
		rm_rf(staging);
		free(staging);
		ui_err("failed to prepare backup directory");
		return RICE_ERR_FS;
	}

	if (rename(repo, backup_path) != 0) {
		ui_err("failed to back up existing repository: %s", strerror(errno));
		rm_rf(staging);
		free(staging);
		free(backup_path);
		return RICE_ERR_FS;
	}

	if (rename(staging, repo) != 0) {
		ui_err("failed to activate new repository: %s", strerror(errno));
		if (rename(backup_path, repo) != 0)
			ui_err("failed to restore backup from %s", backup_path);
		rm_rf(staging);
		free(staging);
		free(backup_path);
		return RICE_ERR_FS;
	}

	ui_info("Backed up previous repository to %s", backup_path);
	ui_ok("Initialized repository at %s", repo);
	free(staging);
	free(backup_path);
	return RICE_OK;
}

int cmd_init(int argc, char **argv)
{
	const char *remote = NULL;
	int force = 0;
	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "--force") == 0 || strcmp(argv[i], "-f") == 0) {
			force = 1;
		} else if (argv[i][0] == '-') {
			ui_err("unknown option '%s'", argv[i]);
			return RICE_ERR_ARGS;
		} else if (!remote) {
			remote = argv[i];
		} else {
			return ui_err_usage("rice init [remote] [--force]");
		}
	}

	char *home = NULL, *repo = NULL;
	int rc = repo_paths(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	if (file_exists(repo)) {
		rc = reinit_repo_with_backup(home, repo, remote, force);
	} else {
		rc = init_repo_at(repo, home, remote, NULL);
		if (rc == RICE_OK)
			ui_ok("Initialized repository at %s", repo);
	}

	free(home);
	free(repo);
	return rc;
}

struct collected_file {
	char *abs_path;
	int is_exec;
};

/* Recursively collect regular non-git files (skipping .git* entries) under abs_dir. */
static int collect_non_git_files(const char *abs_dir, struct collected_file **out_files,
                                 size_t *out_n, size_t *out_cap)
{
	DIR *d = opendir(abs_dir);
	if (!d)
		return -1;

	struct dirent *de;
	int rc = 0;
	while ((de = readdir(d)) != NULL) {
		const char *name = de->d_name;
		if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
		    strncmp(name, ".git", 4) == 0)
			continue;

		char *child_abs = path_join(abs_dir, name);
		if (!child_abs) {
			rc = -1;
			break;
		}

		struct stat st;
		if (lstat(child_abs, &st) != 0) {
			free(child_abs);
			continue;
		}

		if (S_ISDIR(st.st_mode)) {
			rc = collect_non_git_files(child_abs, out_files, out_n, out_cap);
			free(child_abs);
			if (rc != 0)
				break;
		} else if (S_ISREG(st.st_mode)) {
			if (*out_n == *out_cap) {
				size_t next = (*out_cap) ? (*out_cap * 2) : 32;
				struct collected_file *grown = realloc(*out_files, next * sizeof(**out_files));
				if (!grown) {
					free(child_abs);
					rc = -1;
					break;
				}
				*out_files = grown;
				*out_cap = next;
			}
			(*out_files)[*out_n].abs_path = child_abs;
			(*out_files)[*out_n].is_exec = ((st.st_mode & 0111) != 0);
			(*out_n)++;
		} else {
			free(child_abs);
		}
	}

	closedir(d);
	return rc;
}

static void free_collected_files(struct collected_file *files, size_t n)
{
	if (!files)
		return;
	for (size_t i = 0; i < n; i++)
		free(files[i].abs_path);
	free(files);
}

static int stage_collected_files(const char *repo, const char *home,
                                 const struct collected_file *files, size_t n_files)
{
	size_t hlen = strlen(home);
	size_t rel_off = (hlen == 1 && home[0] == '/') ? 1 : (hlen + 1);

	for (size_t off = 0; off < n_files; off += 64) {
		size_t chunk = (n_files - off > 64) ? 64 : (n_files - off);
		char *ho_args[67];
		ho_args[0] = "hash-object";
		ho_args[1] = "-w";
		ho_args[2] = "--";
		for (size_t k = 0; k < chunk; k++)
			ho_args[3 + k] = files[off + k].abs_path;

		char *ho_out = NULL;
		if (run_git_argv(repo, home, 1, &ho_out, (int)(3 + chunk), ho_args) != 0 || !ho_out) {
			free(ho_out);
			return -1;
		}

		char **oids = NULL;
		size_t n_oids = 0;
		if (split_lines(ho_out, &oids, &n_oids) != 0 || n_oids != chunk) {
			free(oids);
			free(ho_out);
			return -1;
		}

		char *ui_args[2 + 64 * 2];
		char *specs[64];
		memset(specs, 0, sizeof(specs));
		ui_args[0] = "update-index";
		ui_args[1] = "--add";
		int argc = 2;
		int alloc_err = 0;
		for (size_t k = 0; k < chunk; k++) {
			const char *mode = files[off + k].is_exec ? "100755" : "100644";
			const char *rel = files[off + k].abs_path + rel_off;
			size_t slen = strlen(mode) + 1 + strlen(oids[k]) + 1 + strlen(rel) + 1;
			specs[k] = malloc(slen);
			if (!specs[k]) {
				alloc_err = 1;
				break;
			}
			snprintf(specs[k], slen, "%s,%s,%s", mode, oids[k], rel);
			ui_args[argc++] = "--cacheinfo";
			ui_args[argc++] = specs[k];
		}

		int rc = alloc_err ? -1 : run_git_quiet(repo, home, NULL, "failed to stage path", argc, ui_args);
		for (size_t k = 0; k < chunk; k++)
			free(specs[k]);
		free(oids);
		free(ho_out);
		if (rc != 0)
			return -1;
	}
	return 0;
}

int cmd_add(int argc, char **argv)
{
	if (argc < 1)
		return ui_err_usage("rice add <path...>");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	for (int i = 0; i < argc; i++) {
		char *norm = NULL;
		rc = resolve_home_path(argv[i], home, repo, 1, 1, &norm);
		if (rc != RICE_OK)
			goto out;

		if (!file_exists(norm)) {
			ui_err("path does not exist: %s", norm);
			free(norm);
			rc = RICE_ERR_FS;
			goto out;
		}
		if (looks_like_secret(norm))
			ui_warn("'%s' may contain sensitive secrets", norm);

		char *ls_args[] = {"-c", "core.quotePath=false", "ls-files", "--full-name", "--", norm};
		char *ls_out = NULL;
		size_t keep = 0;
		if (run_git_argv(repo, home, 1, &ls_out, 6, ls_args) == 0 && ls_out && ls_out[0] != '\0') {
			char **unskip = NULL;
			size_t n_unskip = 0;
			if (split_lines(ls_out, &unskip, &n_unskip) == 0 && n_unskip > 0) {
				/* Only adopt entries that exist on disk; keep absent inherited files skip-worktree */
				for (size_t j = 0; j < n_unskip; j++) {
					char *disk = path_join(home, unskip[j]);
					if (disk && file_exists(disk))
						unskip[keep++] = unskip[j];
					free(disk);
				}
				if (keep > 0)
					index_update_skip_worktree(repo, home, unskip, keep, 0);
			}
			free(unskip);
		}
		free(ls_out);

		int git_rc = 0;
		struct stat st;
		if (lstat(norm, &st) == 0 && S_ISDIR(st.st_mode)) {
			/* Remove any existing 160000 gitlink entry for norm so files inside can be staged */
			char *stg_args[] = {"-c", "core.quotePath=false", "ls-files", "--stage", "--", norm};
			char *stg_out = NULL;
			if (run_git_argv(repo, home, 1, &stg_out, 6, stg_args) == 0 &&
			    stg_out && strncmp(stg_out, "160000 ", 7) == 0) {
				char *rm_gl[] = {"rm", "--cached", "-f", "--sparse", "-q", "--", norm};
				if (run_git_quiet(repo, home, NULL, "failed to clear submodule entry", 7, rm_gl) != 0)
					git_rc = 1;
				keep = 0;
			}
			free(stg_out);

			if (git_rc == 0 && keep > 0) {
				char *u_args[] = {"add", "-u", "--sparse", "--", norm};
				if (run_git_quiet(repo, home, NULL, "failed to stage path", 5, u_args) != 0)
					git_rc = 1;
			}
			if (git_rc == 0) {
				struct collected_file *files = NULL;
				size_t n_files = 0, cap_files = 0;
				if (collect_non_git_files(norm, &files, &n_files, &cap_files) != 0) {
					ui_err("failed to scan directory: %s", norm);
					git_rc = 1;
				} else if (n_files > 0 && stage_collected_files(repo, home, files, n_files) != 0) {
					git_rc = 1;
				}
				free_collected_files(files, n_files);
			}
		} else {
			char *add_args[] = {"add", "--", norm};
			git_rc = run_git_quiet(repo, home, NULL, "failed to stage path", 3, add_args);
		}
		free(norm);
		if (git_rc != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}
	}
	ui_ok("Added %d path(s)", argc);

out:
	free(home);
	free(repo);
	return rc;
}


int cmd_remove(int argc, char **argv)
{
	if (argc != 1)
		return ui_err_usage("rice remove <path>");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *norm = NULL;
	rc = resolve_home_path(argv[0], home, repo, 1, 0, &norm);
	if (rc != RICE_OK)
		goto out;

	char *rm_args[] = {"rm", "--cached", "-f", "-r", "--sparse", "--", norm};
	int git_rc = run_git_quiet(repo, home, NULL, "failed to untrack path", 7, rm_args);
	free(norm);
	if (git_rc == 0)
		ui_ok("Untracked %s", argv[0]);
	rc = (git_rc == 0) ? RICE_OK : RICE_ERR_GENERAL;

out:
	free(home);
	free(repo);
	return rc;
}

int cmd_discard(int argc, char **argv)
{
	if (argc < 1)
		return ui_err_usage("rice discard <path...>");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *chk[] = {"rev-parse", "--verify", "--quiet", "HEAD"};
	char *chk_out = NULL;
	int has_head = (run_git_argv(repo, home, 1, &chk_out, 4, chk) == 0);
	free(chk_out);

	for (int i = 0; i < argc; i++) {
		char *norm = NULL;
		rc = resolve_home_path(argv[i], home, repo, 1, 0, &norm);
		if (rc != RICE_OK)
			goto out;

		char *idx_args[] = {"-c", "core.quotePath=false", "ls-files", "--full-name", "--", norm};
		char *idx_out = NULL;
		int in_index = (run_git_argv(repo, home, 1, &idx_out, 6, idx_args) == 0 &&
		                idx_out && idx_out[0] != '\0');
		free(idx_out);

		int in_head = 0;
		if (!in_index && has_head) {
			char *hd_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree",
			                   "-r", "--name-only", "HEAD", "--", norm};
			char *hd_out = NULL;
			in_head = (run_git_argv(repo, home, 1, &hd_out, 9, hd_args) == 0 &&
			           hd_out && hd_out[0] != '\0');
			free(hd_out);
		}

		if (!in_index && !in_head) {
			ui_err("path is not tracked: %s", argv[i]);
			free(norm);
			rc = RICE_ERR_SOURCE;
			goto out;
		}

		if (has_head) {
			char *rst_args[] = {"reset", "-q", "HEAD", "--", norm};
			if (run_git_quiet(repo, home, NULL, "failed to discard changes", 5, rst_args) != 0) {
				free(norm);
				rc = RICE_ERR_GENERAL;
				goto out;
			}
			char *post_out = NULL;
			if (run_git_argv(repo, home, 1, &post_out, 6, idx_args) == 0 &&
			    post_out && post_out[0] != '\0') {
				char **paths = NULL;
				size_t n_paths = 0;
				if (split_lines(post_out, &paths, &n_paths) == 0 && n_paths > 0) {
					if (index_update_skip_worktree(repo, home, paths, n_paths, 1) != 0) {
						free(paths);
						free(post_out);
						free(norm);
						rc = RICE_ERR_GENERAL;
						goto out;
					}
				}
				free(paths);
			}
			free(post_out);
		} else {
			char *rm_args[] = {"rm", "--cached", "-f", "-r", "--sparse", "-q", "--", norm};
			if (run_git_quiet(repo, home, NULL, "failed to discard changes", 8, rm_args) != 0) {
				free(norm);
				rc = RICE_ERR_GENERAL;
				goto out;
			}
		}
		free(norm);
	}
	ui_ok("Discarded %d path(s)", argc);

out:
	free(home);
	free(repo);
	return rc;
}


struct tree_node {
	char *name;
	int is_dir;
	struct tree_node **kids;
	size_t n, cap;
};

static void tree_free(struct tree_node *node)
{
	for (size_t i = 0; i < node->n; i++)
		tree_free(node->kids[i]);
	free(node->kids);
	free(node->name);
	free(node);
}

static struct tree_node *tree_node_new(const char *name, int is_dir)
{
	struct tree_node *node = calloc(1, sizeof(*node));
	if (!node)
		return NULL;
	node->name = rice_strdup(name);
	node->is_dir = is_dir;
	if (!node->name) {
		free(node);
		return NULL;
	}
	return node;
}

static struct tree_node *tree_child(struct tree_node *parent, const char *name, int is_dir)
{
	for (size_t i = 0; i < parent->n; i++) {
		if (strcmp(parent->kids[i]->name, name) == 0) {
			parent->kids[i]->is_dir |= is_dir;
			return parent->kids[i];
		}
	}
	struct tree_node *child = tree_node_new(name, is_dir);
	if (!child)
		return NULL;
	if (parent->n == parent->cap) {
		size_t cap = parent->cap ? parent->cap * 2 : 8;
		struct tree_node **grown = realloc(parent->kids, cap * sizeof(*grown));
		if (!grown) {
			tree_free(child);
			return NULL;
		}
		parent->kids = grown;
		parent->cap = cap;
	}
	parent->kids[parent->n++] = child;
	return child;
}

/* Insert a repo-relative path, mutating `path` on component boundaries. */
static int tree_insert(struct tree_node *root, char *path)
{
	char *saveptr = NULL;
	char *part = strtok_r(path, "/", &saveptr);
	struct tree_node *node = root;
	while (part) {
		char *next = strtok_r(NULL, "/", &saveptr);
		node = tree_child(node, part, next != NULL);
		if (!node)
			return -1;
		part = next;
	}
	return 0;
}

static int cmp_tree_child(const void *a, const void *b)
{
	const struct tree_node *na = *(const struct tree_node *const *)a;
	const struct tree_node *nb = *(const struct tree_node *const *)b;
	if (na->is_dir != nb->is_dir)
		return na->is_dir ? -1 : 1;
	return strcmp(na->name, nb->name);
}

static void print_tree_children(FILE *out, const struct tree_node *node, const char *prefix)
{
	if (node->n > 1)
		qsort(node->kids, node->n, sizeof(*node->kids), cmp_tree_child);
	for (size_t i = 0; i < node->n; i++) {
		const struct tree_node *kid = node->kids[i];
		int last = (i + 1 == node->n);
		const char *connector = last ? "└── " : "├── ";
		const char *branch = last ? "    " : "│   ";

		fprintf(out, "%s%s%s\n", prefix, connector, kid->name);
		if (kid->is_dir) {
			size_t plen = strlen(prefix);
			size_t elen = strlen(branch);
			char *next = malloc(plen + elen + 1);
			if (!next)
				return;
			memcpy(next, prefix, plen);
			memcpy(next + plen, branch, elen + 1);
			print_tree_children(out, kid, next);
			free(next);
		}
	}
}

/* Compact tree of repo-relative paths rooted at '~/', directories first. */
static void print_listed_paths(const char *out)
{
	char *copy = rice_strdup(out);
	if (!copy)
		return;
	char **paths = NULL;
	size_t n = 0;
	if (split_lines(copy, &paths, &n) != 0) {
		free(copy);
		return;
	}

	struct tree_node *root = tree_node_new("~/", 1);
	char *buf = NULL;
	size_t buflen = 0;
	FILE *mem = root ? open_memstream(&buf, &buflen) : NULL;
	if (!root || !mem) {
		free(mem);
		free(root);
		free(paths);
		free(copy);
		return;
	}

	for (size_t i = 0; i < n; i++) {
		if (tree_insert(root, paths[i]) != 0) {
			fclose(mem);
			free(buf);
			tree_free(root);
			free(paths);
			free(copy);
			return;
		}
	}

	fprintf(mem, "%s\n", root->name);
	print_tree_children(mem, root, "");
	fclose(mem);
	ui_print_paged(stdout, buf ? buf : "");
	free(buf);
	tree_free(root);
	free(paths);
	free(copy);
}

int cmd_list(int argc, char **argv)
{
	(void)argv;
	if (argc != 0)
		return ui_err_usage("rice list");

	char *home = NULL, *repo = NULL;
	int rc = repo_paths(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	rc = ensure_repo_exists(repo, home);
	if (rc == RICE_OK) {
		char *ls_args[] = {"-c", "core.quotePath=false", "ls-files", "--", ":/"};
		char *out = NULL;
		if (run_git_argv(repo, home, 1, &out, 5, ls_args) != 0) {
			ui_err("failed to list tracked dotfiles");
			rc = RICE_ERR_GENERAL;
		} else if (out && out[0] != '\0') {
			print_listed_paths(out);
		} else {
			free(out);
			out = NULL;
			char *chk[] = {"rev-parse", "--verify", "--quiet", "HEAD"};
			char *chk_out = NULL;
			int has_head = (run_git_argv(repo, home, 1, &chk_out, 4, chk) == 0);
			free(chk_out);
			if (has_head) {
				char *tree_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "--name-only", "HEAD"};
				if (run_git_argv(repo, home, 1, &out, 7, tree_args) != 0) {
					ui_err("failed to list tracked dotfiles");
					rc = RICE_ERR_GENERAL;
				} else if (out && out[0] != '\0') {
					print_listed_paths(out);
				} else {
					ui_info("No tracked dotfiles.");
				}
			} else {
				ui_info("No tracked dotfiles.");
			}
		}
		free(out);
	}

	free(home);
	free(repo);
	return rc;
}

struct str_vec {
	const char **items;
	size_t n;
	size_t cap;
};

static int str_vec_push(struct str_vec *v, const char *s)
{
	if (v->n == v->cap) {
		size_t next = v->cap ? v->cap * 2 : 16;
		const char **g = realloc(v->items, next * sizeof(*g));
		if (!g)
			return -1;
		v->items = g;
		v->cap = next;
	}
	v->items[v->n++] = s;
	return 0;
}

static void print_status_section(FILE *out, const char *title, const char *clr,
                                 const char *rst, const struct str_vec *v)
{
	if (v->n == 0)
		return;
	fprintf(out, "\n%s%s (%zu)%s\n", clr, title, v->n, rst);
	for (size_t i = 0; i < v->n; i++)
		fprintf(out, "  %s\n", v->items[i]);
}

int cmd_status(int argc, char **argv)
{
	(void)argv;
	if (argc != 0)
		return ui_err_usage("rice status");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *st_args[] = {
		"-c", "core.quotePath=false", "-c", "status.relativePaths=false",
		"status", "--porcelain=v2", "--branch", "--untracked-files=no"
	};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 8, st_args) != 0 || !out) {
		ui_err("failed to get repository status");
		free(out);
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	const char *branch = "(unknown)";
	int has_ab = 0, ahead = 0, behind = 0;
	struct str_vec added = {0}, modified = {0}, deleted = {0}, renamed = {0};

	char *saveptr = NULL;
	for (char *line = strtok_r(out, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		if (strncmp(line, "# branch.head ", 14) == 0) {
			branch = line + 14;
		} else if (strncmp(line, "# branch.ab ", 12) == 0) {
			if (sscanf(line + 12, "+%d -%d", &ahead, &behind) == 2)
				has_ab = 1;
		} else if (line[0] == '1' && line[1] == ' ' && strlen(line) >= 5) {
			char x = line[2], y = line[3];
			char *path = skip_ws_tokens(line, 8);
			if (!path)
				continue;
			int is_del = (x == 'D' || y == 'D');
			int is_add = (!is_del && x == 'A');
			int is_mod = (!is_del && !is_add &&
			              (x == 'M' || y == 'M' || x == 'T' || y == 'T'));
			if (is_del && str_vec_push(&deleted, path) != 0) {
				rc = RICE_ERR_GENERAL;
				break;
			}
			if (is_add && str_vec_push(&added, path) != 0) {
				rc = RICE_ERR_GENERAL;
				break;
			}
			if (is_mod && str_vec_push(&modified, path) != 0) {
				rc = RICE_ERR_GENERAL;
				break;
			}
		} else if (line[0] == '2' && line[1] == ' ' && strlen(line) >= 5) {
			char *rc_tok = skip_ws_tokens(line, 8);
			char *path = skip_ws_tokens(line, 9);
			if (!rc_tok || !path)
				continue;
			char *tab = strchr(path, '\t');
			if (tab)
				*tab = '\0';
			if (str_vec_push(&renamed, path) != 0) {
				rc = RICE_ERR_GENERAL;
				break;
			}
		} else if (line[0] == 'u' && line[1] == ' ') {
			char *path = skip_ws_tokens(line, 10);
			if (!path)
				continue;
			if (str_vec_push(&modified, path) != 0) {
				rc = RICE_ERR_GENERAL;
				break;
			}
		}
	}

	if (rc == RICE_OK) {
		const char *h = ui_color(stdout, UI_CLR_HEAD);
		const char *ok = ui_color(stdout, UI_CLR_OK);
		const char *warn = ui_color(stdout, UI_CLR_WARN);
		const char *err = ui_color(stdout, UI_CLR_ERR);
		const char *dim = ui_color(stdout, UI_CLR_DIM);
		const char *rst = ui_color(stdout, UI_CLR_RESET);

		char *buf = NULL;
		size_t buflen = 0;
		FILE *mem = open_memstream(&buf, &buflen);
		FILE *dest = mem ? mem : stdout;

		fprintf(dest, "Branch: %s%s%s", h, branch, rst);
		if (has_ab) {
			if (ahead == 0 && behind == 0)
				fprintf(dest, " %s(up to date)%s", dim, rst);
			else if (ahead > 0 && behind > 0)
				fprintf(dest, " %s(%d ahead, %d behind)%s", warn, ahead, behind, rst);
			else if (ahead > 0)
				fprintf(dest, " %s(%d ahead)%s", warn, ahead, rst);
			else
				fprintf(dest, " %s(%d behind)%s", warn, behind, rst);
		}
		fputc('\n', dest);

		size_t total_tracked = added.n + modified.n + deleted.n + renamed.n;
		if (total_tracked == 0) {
			fprintf(dest, "%s✓%s Clean working tree\n", ok, rst);
		} else {
			print_status_section(dest, "Added", ok, rst, &added);
			print_status_section(dest, "Modified", warn, rst, &modified);
			print_status_section(dest, "Deleted", err, rst, &deleted);
			print_status_section(dest, "Renamed", warn, rst, &renamed);
		}

		if (mem) {
			fclose(mem);
			ui_print_paged(stdout, buf ? buf : "");
			free(buf);
		}
	}

	free(added.items);
	free(modified.items);
	free(deleted.items);
	free(renamed.items);
	free(out);
out:
	free(home);
	free(repo);
	return rc;
}

static void print_diff_output(const char *diff_text)
{
	if (!diff_text || diff_text[0] == '\0') {
		ui_info("No changes.");
		return;
	}
	const char *h = ui_color(stdout, UI_CLR_HEAD);
	const char *ok = ui_color(stdout, UI_CLR_OK);
	const char *err = ui_color(stdout, UI_CLR_ERR);
	const char *r = ui_color(stdout, UI_CLR_RESET);

	const char *p = diff_text;
	while (*p) {
		const char *nl = strchr(p, '\n');
		size_t len = nl ? (size_t)(nl - p) : strlen(p);
		const char *clr = "";
		if (strncmp(p, "diff ", 5) == 0 || strncmp(p, "@@", 2) == 0)
			clr = h;
		else if (p[0] == '+' && strncmp(p, "+++", 3) != 0)
			clr = ok;
		else if (p[0] == '-' && strncmp(p, "---", 3) != 0)
			clr = err;

		if (clr[0] != '\0')
			printf("%s%.*s%s\n", clr, (int)len, p, r);
		else
			printf("%.*s\n", (int)len, p);

		if (!nl)
			break;
		p = nl + 1;
	}
}

int cmd_diff(int argc, char **argv)
{
	if (argc > 1)
		return ui_err_usage("rice diff [path]");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *norm = NULL;
	if (argc == 1) {
		rc = resolve_home_path(argv[0], home, repo, 1, 1, &norm);
		if (rc != RICE_OK)
			goto out;
	}

	char *out = NULL;
	char *diff_args[] = {"diff", "--no-color", "--", norm};
	int git_rc = run_git_argv(repo, home, 1, &out, norm ? 4 : 2, diff_args);
	free(norm);
	if (git_rc != 0) {
		ui_err("failed to compute diff");
		rc = RICE_ERR_GENERAL;
	} else {
		print_diff_output(out);
	}
	free(out);

out:
	free(home);
	free(repo);
	return rc;
}

static int has_staged_changes(const char *repo, const char *home, int *out_staged);

#define PUSH_MSG_MAX 72

static size_t common_dir_len(const struct str_vec *v)
{
	const char *slash = strrchr(v->items[0], '/');
	if (!slash)
		return 0;
	size_t len = (size_t)(slash - v->items[0]);
	for (size_t i = 1; i < v->n && len > 0; i++) {
		while (len > 0) {
			if (strncmp(v->items[i], v->items[0], len) == 0 &&
			    v->items[i][len] == '/')
				break;
			while (len > 0 && v->items[0][len - 1] != '/')
				len--;
			if (len > 0)
				len--;
		}
	}
	return len;
}

static void append_commit_group(FILE *mem, int *first, const char *verb,
                                const struct str_vec *v)
{
	if (v->n == 0)
		return;
	if (!*first)
		fputs(", ", mem);
	*first = 0;

	if (v->n == 1) {
		fprintf(mem, "%s %s", verb, v->items[0]);
		return;
	}
	size_t dir_len = common_dir_len(v);
	if (dir_len > 0) {
		fprintf(mem, "%s %.*s dir", verb, (int)dir_len, v->items[0]);
		return;
	}
	fprintf(mem, "%s %s", verb, v->items[0]);
	for (size_t i = 1; i < v->n; i++)
		fprintf(mem, ", %s", v->items[i]);
}

static char *build_push_commit_msg(const char *repo, const char *home)
{
	char *st_args[] = {
		"-c", "core.quotePath=false", "-c", "status.relativePaths=false",
		"status", "--porcelain=v2", "--untracked-files=no"
	};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 7, st_args) != 0 || !out) {
		free(out);
		return rice_strdup("rice: update dotfiles");
	}

	struct str_vec added = {0}, modified = {0}, deleted = {0}, renamed = {0};
	char *saveptr = NULL;
	for (char *line = strtok_r(out, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		if (line[0] == '1' && line[1] == ' ' && strlen(line) >= 5 && line[2] != '.') {
			char x = line[2];
			char *path = skip_ws_tokens(line, 8);
			if (!path)
				continue;
			if (x == 'A')
				str_vec_push(&added, path);
			else if (x == 'D')
				str_vec_push(&deleted, path);
			else if (x == 'M' || x == 'T')
				str_vec_push(&modified, path);
		} else if (line[0] == '2' && line[1] == ' ' && strlen(line) >= 5 && line[2] != '.') {
			char *path = skip_ws_tokens(line, 9);
			if (!path)
				continue;
			char *tab = strchr(path, '\t');
			if (tab)
				*tab = '\0';
			str_vec_push(&renamed, path);
		} else if (line[0] == 'u' && line[1] == ' ') {
			char *path = skip_ws_tokens(line, 10);
			if (path)
				str_vec_push(&modified, path);
		}
	}

	char *msg = NULL;
	size_t msglen = 0;
	int first = 1;
	if (added.n + modified.n + deleted.n + renamed.n > 0) {
		FILE *mem = open_memstream(&msg, &msglen);
		if (mem) {
			fputs("rice: ", mem);
			append_commit_group(mem, &first, "add", &added);
			append_commit_group(mem, &first, "update", &modified);
			append_commit_group(mem, &first, "remove", &deleted);
			append_commit_group(mem, &first, "rename", &renamed);
			fclose(mem);
		}
	}

	free(added.items);
	free(modified.items);
	free(deleted.items);
	free(renamed.items);
	free(out);

	if (!msg || first) {
		free(msg);
		return rice_strdup("rice: update dotfiles");
	}
	if (strlen(msg) > PUSH_MSG_MAX)
		strcpy(msg + PUSH_MSG_MAX - 3, "...");
	return msg;
}

int cmd_push(int argc, char **argv)
{
	(void)argv;
	if (argc != 0)
		return ui_err_usage("rice push");

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *add_u[] = {"add", "-u"};
	if (run_git_quiet(repo, home, NULL, "failed to stage tracked changes", 2, add_u) != 0) {
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	int staged = 0;
	if (has_staged_changes(repo, home, &staged) != 0) {
		ui_err("failed to check repository status");
		rc = RICE_ERR_GENERAL;
		goto out;
	}
	if (staged) {
		char *msg = build_push_commit_msg(repo, home);
		if (!msg) {
			ui_err("out of memory");
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		char *ci[] = {"commit", "-m", msg};
		int ci_rc = run_git_quiet(repo, home, NULL, "commit failed", 3, ci);
		free(msg);
		if (ci_rc != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		ui_ok("Committed changes");
	}

	char *push_args[] = {"push"};
	if (run_git_quiet_target(repo, home, "Pushing", "origin",
	                         "push failed (check remote and upstream branch)",
	                         1, push_args) != 0)
		rc = RICE_ERR_GENERAL;
	else
		ui_ok("Pushed to remote");

out:
	free(home);
	free(repo);
	return rc;
}

static int is_ancestor(const char *repo, const char *home, const char *anc, const char *desc)
{
	char *args[] = {"merge-base", "--is-ancestor", (char *)anc, (char *)desc};
	char *out = NULL;
	int rc = run_git_argv(repo, home, 1, &out, 4, args);
	free(out);
	return rc == 0;
}

static int switch_index_to_tree(const char *repo, const char *home, const char *branch)
{
	char *index_path = path_join(repo, "index");
	char *index_bak = path_join(repo, "index.rice-bak");
	int had_index = (index_path && file_exists(index_path));
	if (had_index && (!index_bak || copy_file(index_path, index_bak) != 0)) {
		ui_err("failed to back up repository index");
		free(index_path);
		free(index_bak);
		return RICE_ERR_FS;
	}

	char **adopted = NULL;
	size_t n_adopted = 0;
	if (had_index && index_get_paths(repo, home, 1, &adopted, &n_adopted) != 0) {
		if (index_bak)
			unlink(index_bak);
		free(index_path);
		free(index_bak);
		return RICE_ERR_GENERAL;
	}

	char *rt_args[] = {"read-tree", (char *)branch};
	int rc = RICE_OK;
	if (run_git_quiet(repo, home, NULL, "failed to update repository index", 2, rt_args) != 0 ||
	    apply_adopted_set(repo, home, adopted, n_adopted) != 0) {
		if (had_index && index_bak && index_path)
			rename(index_bak, index_path);
		else if (!had_index && index_path)
			unlink(index_path);
		rc = RICE_ERR_GENERAL;
	} else if (had_index && index_bak) {
		unlink(index_bak);
	}

	free_str_list(adopted, n_adopted);
	free(index_path);
	free(index_bak);
	return rc;
}

static int restore_file_list(const char *home, const char *repo, const char *tree_ref,
                             char **files, size_t n_files, int prompt_overwrite,
                             size_t *n_restored_out);
static int checkout_adopted_files(const char *repo, const char *home, const char *ref, const char *old_ref)
{
	char **active = NULL;
	size_t n_active = 0;
	if (index_get_paths(repo, home, 1, &active, &n_active) != 0)
		return RICE_ERR_GENERAL;
	if (n_active == 0) {
		free_str_list(active, n_active);
		return RICE_OK;
	}

	char *ls_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "--name-only", (char *)ref};
	char *tree_out = NULL;
	if (run_git_argv(repo, home, 1, &tree_out, 7, ls_args) != 0 || !tree_out) {
		free(tree_out);
		free_str_list(active, n_active);
		return RICE_ERR_SOURCE;
	}
	char **tree_files = NULL;
	size_t n_tree = 0;
	if (split_lines(tree_out, &tree_files, &n_tree) != 0) {
		free(tree_out);
		free_str_list(active, n_active);
		return RICE_ERR_GENERAL;
	}

	char **to_restore = malloc(n_active * sizeof(*to_restore));
	if (!to_restore) {
		free(tree_files);
		free(tree_out);
		free_str_list(active, n_active);
		return RICE_ERR_GENERAL;
	}
	size_t n_restore = 0;
	for (size_t i = 0; i < n_active; i++) {
		if (!str_list_contains(tree_files, n_tree, active[i]))
			continue;
		char *dst = path_join(home, active[i]);
		if (!dst) continue;
		struct stat st;
		if (lstat(dst, &st) != 0) {
			free(dst);
			to_restore[n_restore++] = active[i];
			continue;
		}
		if (!S_ISREG(st.st_mode)) {
			free(dst);
			to_restore[n_restore++] = active[i]; /* let restore_file_list handle conflict */
			continue;
		}
		/* skip if local already matches target */
		char *ha[] = {"hash-object", "--", dst};
		char *local_oid = NULL;
		if (run_git_argv(repo, home, 1, &local_oid, 3, ha) != 0 || !local_oid) { free(local_oid); free(dst); free(to_restore); free(tree_files); free(tree_out); free_str_list(active,n_active); return RICE_ERR_GENERAL; }
		local_oid[strcspn(local_oid, "\r\n")] = '\0';
		char spec_new[1024]; snprintf(spec_new, sizeof(spec_new), "%s:%s", ref, active[i]);
		char *new_oid = NULL;
		char *ra[] = {"rev-parse", "--verify", spec_new};
		if (run_git_argv(repo, home, 1, &new_oid, 3, ra) != 0 || !new_oid) { free(local_oid); free(new_oid); free(dst); to_restore[n_restore++] = active[i]; continue; }
		new_oid[strcspn(new_oid, "\r\n")] = '\0';
		if (strcmp(local_oid, new_oid) == 0) { free(local_oid); free(new_oid); free(dst); continue; }
		/* local differs from target: safe to overwrite only if local matches old ref */
		int safe = 0;
		if (old_ref && old_ref[0]) {
			char spec_old[1024]; snprintf(spec_old, sizeof(spec_old), "%s:%s", old_ref, active[i]);
			char *old_oid = NULL;
			char *ro[] = {"rev-parse", "--verify", spec_old};
			if (run_git_argv(repo, home, 1, &old_oid, 3, ro) == 0 && old_oid) {
				old_oid[strcspn(old_oid, "\r\n")] = '\0';
				if (strcmp(local_oid, old_oid) == 0) safe = 1;
			}
			free(old_oid);
		}
		free(local_oid);
		free(new_oid);
		free(dst);
		if (safe) to_restore[n_restore++] = active[i];
		/* else: local change/conflict - leave it untouched */
	}

	int rc = RICE_OK;
	if (n_restore > 0) {
		char **co_args = calloc(3 + n_restore, sizeof(*co_args));
		if (!co_args) { rc = RICE_ERR_GENERAL; }
		else {
			co_args[0] = "checkout"; co_args[1] = (char *)ref; co_args[2] = "--";
			for (size_t i = 0; i < n_restore; i++) {
				co_args[3+i] = path_join(home, to_restore[i]);
				if (!co_args[3+i]) { rc = RICE_ERR_GENERAL; break; }
			}
			if (rc == RICE_OK) {
				char *tmp_idx_dir = make_private_tmpdir("rice-idx");
				char *tmp_idx = tmp_idx_dir ? path_join(tmp_idx_dir, "index") : NULL;
				const char *old_idx = getenv("GIT_INDEX_FILE");
				char *saved_idx_env = old_idx ? rice_strdup(old_idx) : NULL;
				if (tmp_idx) setenv("GIT_INDEX_FILE", tmp_idx, 1);
				if (run_git_quiet_target(repo, home, "Restoring", "dotfiles", "restore failed", (int)(3+n_restore), co_args) != 0)
					rc = RICE_ERR_GENERAL;
				if (saved_idx_env) { setenv("GIT_INDEX_FILE", saved_idx_env, 1); free(saved_idx_env); }
				else unsetenv("GIT_INDEX_FILE");
				free(tmp_idx);
				rm_rf(tmp_idx_dir);
				free(tmp_idx_dir);
			}
			for (size_t i = 0; i < n_restore; i++) free(co_args[3+i]);
			free(co_args);
		}
	}

	free(to_restore);
	free(tree_files);
	free(tree_out);
	free_str_list(active, n_active);
	return rc;
}

static int apply_tree_to_index(const char *repo, const char *home,
                               const char *local_ref, const char *branch,
                               const char *new_oid, const char *prev_oid)
{
	if (new_oid) {
		char *upd[] = {"update-ref", (char *)local_ref, (char *)new_oid};
		if (run_git_quiet(repo, home, NULL, "failed to update branch", 3, upd) != 0)
			return RICE_ERR_GENERAL;
	}

	int rc = switch_index_to_tree(repo, home, branch);
	if (rc == RICE_OK)
		rc = checkout_adopted_files(repo, home, branch, prev_oid);
	if (rc != RICE_OK) {
		if (new_oid && prev_oid) {
			char *rb[] = {"update-ref", (char *)local_ref, (char *)prev_oid};
			run_git_quiet(repo, home, NULL, NULL, 3, rb);
			switch_index_to_tree(repo, home, prev_oid);
		} else {
			/* no ref change to roll back; keep index consistent with HEAD */
			switch_index_to_tree(repo, home, "HEAD");
		}
	}
	return rc;
}

static int backup_conflict_path(const char *src, char *bak_out, size_t bak_cap);

static void restore_clean_local_and_unmerge(const char *repo, const char *home,
                                            const char *stash_oid, const char *rel)
{
	char *dst = path_join(home, rel);
	struct stat st;
	int is_dir = (dst && lstat(dst, &st) == 0 && S_ISDIR(st.st_mode));
	free(dst);

	if (!is_dir) {
		char spec[1024];
		snprintf(spec, sizeof(spec), "%s:%s", stash_oid, rel);
		char *chk[] = {"cat-file", "-e", spec};
		if (run_git_quiet(repo, home, NULL, NULL, 3, chk) == 0) {
			char *co[] = {"-c", "core.bare=false", "checkout", (char *)stash_oid, "--", (char *)rel};
			run_git_quiet(repo, home, NULL, NULL, 6, co);
		}
	}
	char *rst[] = {"-c", "core.bare=false", "reset", "-q", "HEAD", "--", (char *)rel};
	run_git_quiet(repo, home, NULL, NULL, 7, rst);
}

static void next_backup_rel(const char *home, const char *rel, char *out, size_t cap)
{
	char *base = path_join(home, rel);
	if (!base) {
		snprintf(out, cap, "%s.bak", rel);
		return;
	}
	size_t blen = strlen(base);
	char *cand = malloc(blen + 16);
	if (!cand) {
		free(base);
		snprintf(out, cap, "%s.bak", rel);
		return;
	}
	for (int idx = 0; idx < 1000; idx++) {
		if (idx == 0)
			snprintf(cand, blen + 16, "%s.bak", base);
		else
			snprintf(cand, blen + 16, "%s.bak.%d", base, idx);
		struct stat st;
		if (lstat(cand, &st) != 0 && errno == ENOENT) {
			if (idx == 0)
				snprintf(out, cap, "%s.bak", rel);
			else
				snprintf(out, cap, "%s.bak.%d", rel, idx);
			free(cand);
			free(base);
			return;
		}
	}
	free(cand);
	free(base);
	snprintf(out, cap, "%s.bak", rel);
}

static int resolve_stash_conflicts(const char *repo, const char *home, const char *stash_oid)
{
	char *diff_args[] = {"-c", "core.bare=false", "-c", "core.quotePath=false",
	                     "diff", "--name-only", "--diff-filter=U"};
	char *diff_out = NULL;
	char **conflicts = NULL;
	size_t n_conflicts = 0;

	if (run_git_argv(repo, home, 1, &diff_out, 7, diff_args) == 0 && diff_out && diff_out[0] != '\0') {
		if (split_lines(diff_out, &conflicts, &n_conflicts) != 0) {
			free(diff_out);
			return RICE_ERR_GENERAL;
		}
	}
	if (n_conflicts == 0) {
		free(conflicts);
		free(diff_out);
		conflicts = NULL;
		diff_out = NULL;
		char base_ref[128];
		snprintf(base_ref, sizeof(base_ref), "%s^1", stash_oid);
		char *st_diff[] = {"-c", "core.bare=false", "-c", "core.quotePath=false",
		                   "diff", "--name-only", base_ref, (char *)stash_oid};
		if (run_git_argv(repo, home, 1, &diff_out, 8, st_diff) != 0 || !diff_out ||
		    split_lines(diff_out, &conflicts, &n_conflicts) != 0 || n_conflicts == 0) {
			free(conflicts);
			free(diff_out);
			ui_err("stash apply failed; stash preserved (%s)", stash_oid);
			ui_info("Recover manually with: git --git-dir=%s --work-tree=%s -c core.bare=false stash apply %s",
			        repo, home, stash_oid);
			return RICE_ERR_GENERAL;
		}
	}

	int rc = RICE_OK;
	for (size_t i = 0; i < n_conflicts; i++) {
		const char *rel = conflicts[i];
		char *dst = path_join(home, rel);
		if (!dst) {
			rc = RICE_ERR_GENERAL;
			break;
		}

		char bak_rel[512];
		next_backup_rel(home, rel, bak_rel, sizeof(bak_rel));
		fprintf(stderr, "%s⚠%s Conflict detected: %s\n",
		        ui_color(stderr, UI_CLR_WARN), ui_color(stderr, UI_CLR_RESET), rel);

		char prompt[640];
		snprintf(prompt, sizeof(prompt),
		         "Replace with remote version? Existing local version will be backed up to %s",
		         bak_rel);

		if (!ui_confirm(prompt)) {
			free(dst);
			for (size_t j = i; j < n_conflicts; j++)
				restore_clean_local_and_unmerge(repo, home, stash_oid, conflicts[j]);
			ui_info("Local version and stash preserved (%s). Run 'git --git-dir=%s --work-tree=%s -c core.bare=false stash apply %s' to resolve later.",
			        stash_oid, repo, home, stash_oid);
			rc = RICE_ERR_GENERAL;
			break;
		}

		struct stat st;
		if (!(lstat(dst, &st) == 0 && S_ISDIR(st.st_mode))) {
			char spec[1024];
			snprintf(spec, sizeof(spec), "%s:%s", stash_oid, rel);
			char *chk[] = {"cat-file", "-e", spec};
			if (run_git_quiet(repo, home, NULL, NULL, 3, chk) == 0) {
				char *co_local[] = {"-c", "core.bare=false", "checkout", (char *)stash_oid, "--", (char *)rel};
				if (run_git_quiet(repo, home, NULL, NULL, 6, co_local) != 0) {
					ui_err("failed to read local version of '%s' from stash", rel);
					free(dst);
					rc = RICE_ERR_GENERAL;
					break;
				}
			}
		}

		char bak_path[4096];
		if (backup_conflict_path(dst, bak_path, sizeof(bak_path)) != 0) {
			ui_err("failed to back up '%s': %s", rel, strerror(errno));
			free(dst);
			rc = RICE_ERR_FS;
			break;
		}

		char *co_rem[] = {"-c", "core.bare=false", "checkout", "HEAD", "--", (char *)rel};
		if (run_git_quiet(repo, home, NULL, NULL, 6, co_rem) != 0) {
			ui_err("failed to restore remote version of '%s'", rel);
			free(dst);
			rc = RICE_ERR_GENERAL;
			break;
		}

		if (lstat(bak_path, &st) != 0 || lstat(dst, &st) != 0) {
			ui_err("verification failed after replacing '%s'", rel);
			free(dst);
			rc = RICE_ERR_FS;
			break;
		}

		ui_ok("Backed up %s to %s and restored remote version", rel, bak_rel);
		free(dst);
	}

	free(conflicts);
	free(diff_out);
	return rc;
}

static char *stash_find_ref_by_oid(const char *repo, const char *home, const char *oid)
{
	char *args[] = {"-c", "core.bare=false", "stash", "list", "--format=%H\t%gd"};
	char *out = NULL;
	if (run_git_argv(repo, home, 1, &out, 6, args) != 0 || !out) {
		free(out);
		return NULL;
	}
	char *save = NULL;
	char *found = NULL;
	for (char *line = strtok_r(out, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
		char *tab = strchr(line, '\t');
		if (!tab)
			continue;
		*tab++ = '\0';
		tab[strcspn(tab, "\r")] = '\0';
		if (strcmp(line, oid) == 0 && tab[0] != '\0') {
			found = rice_strdup(tab);
			break;
		}
	}
	free(out);
	return found;
}

int cmd_pull(int argc, char **argv)
{
	int force = 0;
	if (argc == 1 && strcmp(argv[0], "-f") == 0) {
		force = 1;
	} else if (argc != 0) {
		return ui_err_usage("rice pull [-f]");
	}

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	char *st_args[] = {"status", "--porcelain=v2", "--untracked-files=no"};
	char *st_out = NULL;
	if (run_git_argv(repo, home, 1, &st_out, 3, st_args) != 0) {
		free(st_out);
		ui_err("failed to check repository status");
		rc = RICE_ERR_GENERAL;
		goto out;
	}
	int has_changes = (st_out && st_out[0] != '\0');
	free(st_out);

	char *stash_oid = NULL;
	if (has_changes && !force) {
		char *prev_stash = git_read_line(repo, home, 4,
		                                 (char *[]){"rev-parse", "-q", "--verify", "refs/stash"});
		char *stash_err = NULL;
		char *push_args[] = {"-c", "core.bare=false", "stash", "push", "-m", "rice-pull-autostash"};
		if (run_git_exec(repo, home, 1, &stash_err, NULL, NULL, 6, push_args) != 0) {
			ui_err("failed to stash local changes");
			ui_diag(stash_err);
			free(stash_err);
			free(prev_stash);
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		free(stash_err);

		stash_oid = git_read_line(repo, home, 4,
		                          (char *[]){"rev-parse", "-q", "--verify", "refs/stash"});
		if (!stash_oid || stash_oid[0] == '\0' ||
		    (prev_stash && strcmp(stash_oid, prev_stash) == 0)) {
			ui_err("failed to verify created stash");
			free(prev_stash);
			free(stash_oid);
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		free(prev_stash);
	}

	char *br_args[] = {"symbolic-ref", "--short", "HEAD"};
	char *branch = git_read_line(repo, home, 3, br_args);
	if (!branch || branch[0] == '\0') {
		ui_err("cannot pull on detached or unborn HEAD");
		free(branch);
		rc = RICE_ERR_SOURCE;
		goto stash_finish;
	}

	char *up_args[] = {"rev-parse", "--abbrev-ref", "--symbolic-full-name", "@{upstream}"};
	char *upstream = git_read_line(repo, home, 4, up_args);
	if (!upstream || upstream[0] == '\0') {
		ui_err("no upstream branch configured for '%s'", branch);
		free(branch);
		free(upstream);
		rc = RICE_ERR_SOURCE;
		goto stash_finish;
	}

	char rem_key[512];
	snprintf(rem_key, sizeof(rem_key), "branch.%s.remote", branch);
	char *remote = git_read_line(repo, home, 3, (char *[]){"config", "--get", rem_key});
	if (!remote || remote[0] == '\0') {
		free(remote);
		const char *slash = strchr(upstream, '/');
		if (slash && slash > upstream) {
			size_t rlen = (size_t)(slash - upstream);
			remote = malloc(rlen + 1);
			if (remote) {
				memcpy(remote, upstream, rlen);
				remote[rlen] = '\0';
			}
		} else {
			remote = rice_strdup("origin");
		}
	}
	if (!remote) {
		free(branch);
		free(upstream);
		rc = RICE_ERR_GENERAL;
		goto stash_finish;
	}

	if (strcmp(remote, ".") != 0) {
		size_t rslen = strlen("+refs/heads/*:refs/remotes/") + strlen(remote) + 3;
		char *refspec = malloc(rslen);
		if (!refspec) {
			free(remote);
			free(branch);
			free(upstream);
			rc = RICE_ERR_GENERAL;
			goto stash_finish;
		}
		snprintf(refspec, rslen, "+refs/heads/*:refs/remotes/%s/*", remote);
		int fetch_rc = git_fetch_filtered(repo, home, "Pulling", remote, remote, remote, refspec, 1);
		free(refspec);
		if (fetch_rc != 0) {
			free(remote);
			free(branch);
			free(upstream);
			rc = RICE_ERR_SOURCE;
			goto stash_finish;
		}
	}
	free(remote);

	if (is_ancestor(repo, home, upstream, "HEAD")) {
		ui_ok("Already up to date");
		free(branch);
		free(upstream);
		goto stash_finish;
	}

	char local_ref[512];
	snprintf(local_ref, sizeof(local_ref), "refs/heads/%s", branch);
	char *prev_oid = git_read_line(repo, home, 2, (char *[]){"rev-parse", "HEAD"});
	char *up_oid = git_read_line(repo, home, 2, (char *[]){"rev-parse", upstream});

	if (!prev_oid || !up_oid) {
		ui_err("failed to resolve branch revisions");
		rc = RICE_ERR_GENERAL;
	} else if (is_ancestor(repo, home, "HEAD", upstream)) {
		rc = apply_tree_to_index(repo, home, local_ref, branch, up_oid, prev_oid);
		if (rc == RICE_OK)
			ui_ok("Updated from remote");
	} else {
		/* Diverged branches: merge in-memory without modifying $HOME */
		char *mt_args[] = {"merge-tree", "--write-tree", "HEAD", upstream};
		char *mt_out = NULL;
		if (run_git_argv(repo, home, 1, &mt_out, 4, mt_args) != 0 || !mt_out || mt_out[0] == '\0') {
			ui_err("merge conflict integrating '%s' into '%s'", upstream, branch);
			ui_diag(mt_out);
			rc = RICE_ERR_GENERAL;
		} else {
			mt_out[strcspn(mt_out, "\r\n")] = '\0';
			char msg[512];
			snprintf(msg, sizeof(msg), "Merge remote updates into %s", branch);
			char *ct_args[] = {"commit-tree", mt_out, "-p", prev_oid, "-p", up_oid, "-m", msg};
			char *merge_oid = git_read_line(repo, home, 8, ct_args);
			if (!merge_oid || merge_oid[0] == '\0') {
				ui_err("failed to create merge commit");
				rc = RICE_ERR_GENERAL;
			} else {
				rc = apply_tree_to_index(repo, home, local_ref, branch, merge_oid, prev_oid);
				if (rc == RICE_OK)
					ui_ok("Merged updates from remote");
			}
			free(merge_oid);
		}
		free(mt_out);
	}

	free(prev_oid);
	free(up_oid);
	free(branch);
	free(upstream);

stash_finish:
	if (stash_oid) {
		if (rc != RICE_OK) {
			ui_warn("local changes preserved in git stash (%s)", stash_oid);
		} else {
			char *apply_err = NULL;
			char *apply_args[] = {"-c", "core.bare=false", "stash", "apply", stash_oid};
			if (run_git_exec(repo, home, 1, &apply_err, NULL, NULL, 5, apply_args) != 0) {
				free(apply_err);
				rc = resolve_stash_conflicts(repo, home, stash_oid);
				if (rc == RICE_OK) {
					char *stash_ref = stash_find_ref_by_oid(repo, home, stash_oid);
					if (stash_ref) {
						char *drop_args[] = {"-c", "core.bare=false", "stash", "drop", stash_ref};
						run_git_quiet(repo, home, NULL, NULL, 5, drop_args);
						free(stash_ref);
					}
				}
			} else {
				free(apply_err);
				char *stash_ref = stash_find_ref_by_oid(repo, home, stash_oid);
				if (stash_ref) {
					char *drop_args[] = {"-c", "core.bare=false", "stash", "drop", stash_ref};
					run_git_quiet(repo, home, NULL, NULL, 5, drop_args);
					free(stash_ref);
				}
				ui_ok("Reapplied stashed local changes");
			}
		}
		free(stash_oid);
	}
out:
	free(home);
	free(repo);
	return rc;
}

static int ref_exists(const char *repo, const char *home, const char *ref)
{
	char *chk[] = {"show-ref", "--verify", "--quiet", (char *)ref};
	char *out = NULL;
	int rc = run_git_argv(repo, home, 1, &out, 4, chk);
	free(out);
	return rc == 0;
}

static int fetch_all_remote_refs(const char *repo, const char *home)
{
	char *rem_chk[] = {"remote", "get-url", "origin"};
	char *rem_out = NULL;
	int has_origin = (run_git_argv(repo, home, 1, &rem_out, 3, rem_chk) == 0);
	free(rem_out);
	if (!has_origin)
		return 0;

	static const char *const refspec = "+refs/heads/*:refs/remotes/origin/*";
	char *cfg_fetch[] = {"config", "remote.origin.fetch", (char *)refspec};
	run_git_quiet(repo, home, NULL, NULL, 3, cfg_fetch);

	return git_fetch_filtered(repo, home, "Fetching branches", "origin", "origin", "origin", refspec, 1);
}

static int has_staged_changes(const char *repo, const char *home, int *out_staged)
{
	*out_staged = 0;
	char *st_args[] = {"status", "--porcelain=v2", "--untracked-files=no"};
	char *st_out = NULL;
	if (run_git_argv(repo, home, 1, &st_out, 3, st_args) != 0 || !st_out) {
		free(st_out);
		return -1;
	}
	char *saveptr = NULL;
	for (char *line = strtok_r(st_out, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		if ((line[0] == '1' || line[0] == '2' || line[0] == 'u') &&
		    strlen(line) >= 4 && line[2] != '.') {
			*out_staged = 1;
			break;
		}
	}
	free(st_out);
	return 0;
}

int cmd_switch(int argc, char **argv)
{
	int create = 0;
	const char *branch = NULL;
	if (argc == 1) {
		branch = argv[0];
	} else if (argc == 2 && strcmp(argv[0], "-c") == 0) {
		create = 1;
		branch = argv[1];
	} else {
		return ui_err_usage("rice switch [-c] <branch>");
	}

	char *home = NULL, *repo = NULL;
	int rc = open_repo(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	if (!create) {
		int has_staged = 0;
		if (has_staged_changes(repo, home, &has_staged) != 0) {
			ui_err("failed to check repository status");
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		if (has_staged) {
			ui_err("staged changes exist; commit or discard before switching branches");
			rc = RICE_ERR_GENERAL;
			goto out;
		}
	}

	char local_ref[512];
	snprintf(local_ref, sizeof(local_ref), "refs/heads/%s", branch);

	if (create) {
		char *br_args[] = {"branch", (char *)branch};
		if (run_git_quiet(repo, home, NULL, "failed to create branch", 2, br_args) != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		char *sym_args[] = {"symbolic-ref", "HEAD", local_ref};
		if (run_git_quiet(repo, home, NULL, "failed to update HEAD", 3, sym_args) != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		ui_ok("Switched to %s", branch);
		goto out;
	}

	int created_from_remote = 0;
	if (!ref_exists(repo, home, local_ref)) {
		if (fetch_all_remote_refs(repo, home) != 0) {
			rc = RICE_ERR_SOURCE;
			goto out;
		}
		char remote_ref[512], remote_short[512];
		snprintf(remote_ref, sizeof(remote_ref), "refs/remotes/origin/%s", branch);
		snprintf(remote_short, sizeof(remote_short), "origin/%s", branch);
		if (!ref_exists(repo, home, remote_ref)) {
			ui_err("branch '%s' not found locally or on origin", branch);
			rc = RICE_ERR_SOURCE;
			goto out;
		}
		char *tr_args[] = {"branch", "--track", (char *)branch, remote_short};
		if (run_git_quiet(repo, home, NULL, "failed to create tracking branch", 4, tr_args) != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}
		created_from_remote = 1;
	}

	/* Save previous HEAD and index so we can roll back safely on failure */
	char *prev_head = NULL;
	int prev_is_sym = 1;
	char *sym_get[] = {"symbolic-ref", "HEAD"};
	if (run_git_argv(repo, home, 1, &prev_head, 2, sym_get) != 0 || !prev_head || prev_head[0] == '\0') {
		free(prev_head);
		prev_head = NULL;
		prev_is_sym = 0;
		char *rev_get[] = {"rev-parse", "HEAD"};
		if (run_git_argv(repo, home, 1, &prev_head, 2, rev_get) == 0 && prev_head)
			prev_head[strcspn(prev_head, "\r\n")] = '\0';
	} else {
		prev_head[strcspn(prev_head, "\r\n")] = '\0';
	}

	char *sym_set[] = {"symbolic-ref", "HEAD", local_ref};
	if (run_git_quiet(repo, home, NULL, "failed to update HEAD", 3, sym_set) != 0) {
		if (created_from_remote) {
			char *del_br[] = {"branch", "-D", (char *)branch};
			run_git_quiet(repo, home, NULL, NULL, 3, del_br);
		}
		free(prev_head);
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	rc = switch_index_to_tree(repo, home, branch);
	if (rc == RICE_OK)
		rc = checkout_adopted_files(repo, home, branch, prev_head);
	if (rc != RICE_OK) {
		/* Roll back HEAD and any newly created tracking branch */
		if (prev_head && prev_head[0] != '\0') {
			if (prev_is_sym) {
				char *rb_sym[] = {"symbolic-ref", "HEAD", prev_head};
				run_git_quiet(repo, home, NULL, NULL, 3, rb_sym);
			} else {
				char *rb_oid[] = {"update-ref", "--no-deref", "HEAD", prev_head};
				run_git_quiet(repo, home, NULL, NULL, 4, rb_oid);
			}
			switch_index_to_tree(repo, home, prev_head);
		}
		if (created_from_remote) {
			char *del_br[] = {"branch", "-D", (char *)branch};
			run_git_quiet(repo, home, NULL, NULL, 3, del_br);
		}
	} else {
		ui_ok("Switched to %s", branch);
	}

	free(prev_head);
out:
	free(home);
	free(repo);
	return rc;
}

int cmd_branches(int argc, char **argv)
{
	int all = 0;
	if (argc == 1 && (strcmp(argv[0], "-a") == 0 || strcmp(argv[0], "--all") == 0)) {
		all = 1;
	} else if (argc != 0) {
		return ui_err_usage("rice branches [-a|--all]");
	}

	char *home = NULL, *repo = NULL;
	int rc = repo_paths(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	rc = ensure_repo_exists(repo, home);
	if (rc == RICE_OK) {
		if (all && fetch_all_remote_refs(repo, home) != 0) {
			rc = RICE_ERR_GENERAL;
			goto out;
		}

		char *fmt = "--format=%(HEAD)\t%(refname)\t%(refname:short)\t%(upstream:short)\t%(symref)";
		char *out = NULL;
		int git_rc;
		if (all) {
			char *br_args[] = {"for-each-ref", fmt, "refs/heads", "refs/remotes/origin"};
			git_rc = run_git_argv(repo, home, 1, &out, 4, br_args);
		} else {
			char *br_args[] = {"for-each-ref", fmt, "refs/heads"};
			git_rc = run_git_argv(repo, home, 1, &out, 3, br_args);
		}
		if (git_rc != 0 || !out) {
			ui_err("failed to list branches");
			rc = RICE_ERR_GENERAL;
		} else {
			size_t nrows = 0, cap = 16;
			const char **cells = malloc(cap * 3 * sizeof(*cells));
			if (!cells) {
				rc = RICE_ERR_GENERAL;
			} else {
				char *saveptr = NULL;
				for (char *line = strtok_r(out, "\n", &saveptr); line;
				     line = strtok_r(NULL, "\n", &saveptr)) {
					char *t1 = strchr(line, '\t');
					char *t2 = t1 ? strchr(t1 + 1, '\t') : NULL;
					char *t3 = t2 ? strchr(t2 + 1, '\t') : NULL;
					char *t4 = t3 ? strchr(t3 + 1, '\t') : NULL;
					if (!t1 || !t2 || !t3 || !t4)
						continue;
					*t1++ = '\0';
					*t2++ = '\0';
					*t3++ = '\0';
					*t4++ = '\0';

					/* Skip symbolic refs (origin/HEAD) and bare remote name 'origin' */
					if (t4[0] != '\0' || strcmp(t2, "origin") == 0 ||
					    strcmp(t2, "origin/HEAD") == 0)
						continue;

					/* Deduplicate by branch name */
					int dup = 0;
					for (size_t i = 0; i < nrows; i++) {
						if (strcmp(cells[i * 3 + 1], t2) == 0) {
							dup = 1;
							break;
						}
					}
					if (dup)
						continue;

					if (nrows == cap) {
						cap *= 2;
						const char **grown = realloc(cells, cap * 3 * sizeof(*cells));
						if (!grown) {
							rc = RICE_ERR_GENERAL;
							break;
						}
						cells = grown;
					}
					cells[nrows * 3 + 0] = (line[0] == '*') ? "*" : "";
					cells[nrows * 3 + 1] = t2;
					cells[nrows * 3 + 2] = (t3[0] != '\0') ? t3 : "-";
					nrows++;
				}
				if (rc == RICE_OK) {
					if (nrows == 0) {
						ui_info("No branches.");
					} else {
						const char *headers[] = {"", "BRANCH", "UPSTREAM"};
						ui_table(stdout, 3, headers, nrows, cells);
					}
				}
				free(cells);
			}
		}
		free(out);
	}

out:
	free(home);
	free(repo);
	return rc;
}

struct head_oid_entry {
	const char *path;
	const char *oid;
};

struct existing_target {
	const char *rel;
	char *norm;
	const char *head_oid;
};

static const char *find_head_oid(const struct head_oid_entry *entries, size_t n, const char *rel)
{
	for (size_t i = 0; i < n; i++) {
		if (strcmp(entries[i].path, rel) == 0)
			return entries[i].oid;
	}
	return NULL;
}

static int backup_conflict_path(const char *src, char *bak_out, size_t bak_cap)
{
	size_t slen = strlen(src);
	char *bak = malloc(slen + 16);
	if (!bak)
		return -1;

	for (int idx = 0; idx < 1000; idx++) {
		if (idx == 0)
			snprintf(bak, slen + 16, "%s.bak", src);
		else
			snprintf(bak, slen + 16, "%s.bak.%d", src, idx);

		struct stat bst;
		if (lstat(bak, &bst) == 0)
			continue;
		if (errno != ENOENT) {
			free(bak);
			return -1;
		}

		/* Atomic no-clobber for regular files/symlinks; rename fallback for dirs/EXDEV */
		if (link(src, bak) == 0) {
			if (unlink(src) != 0) {
				int saved = errno;
				unlink(bak);
				errno = saved;
				free(bak);
				return -1;
			}
			if (bak_out && bak_cap > 0)
				snprintf(bak_out, bak_cap, "%s", bak);
			free(bak);
			return 0;
		}
		if (errno == EEXIST)
			continue;
		if (errno == EPERM || errno == EXDEV || errno == EMLINK) {
			if (rename(src, bak) == 0) {
				if (bak_out && bak_cap > 0)
					snprintf(bak_out, bak_cap, "%s", bak);
				free(bak);
				return 0;
			}
		}
		free(bak);
		return -1;
	}

	errno = EEXIST;
	free(bak);
	return -1;
}

static void restore_group_key(const char *rel, char *buf, size_t cap)
{
	const char *slash = NULL;
	if (strncmp(rel, ".config/", 8) == 0 && rel[8] != '\0')
		slash = strchr(rel + 8, '/');
	else
		slash = strchr(rel, '/');

	size_t len = slash ? (size_t)(slash - rel) : strlen(rel);
	if (len >= cap)
		len = cap - 1;
	memcpy(buf, rel, len);
	buf[len] = '\0';
}

static void print_restored_groups(char *const *missing, size_t n_missing)
{
	if (n_missing == 0)
		return;

	struct {
		char key[256];
		size_t count;
	} *groups = calloc(n_missing, sizeof(*groups));
	if (!groups)
		return;

	size_t n_groups = 0;
	for (size_t i = 0; i < n_missing; i++) {
		char key[256];
		restore_group_key(missing[i], key, sizeof(key));
		size_t g = 0;
		for (; g < n_groups; g++) {
			if (strcmp(groups[g].key, key) == 0)
				break;
		}
		if (g == n_groups) {
			memcpy(groups[n_groups].key, key, sizeof(key));
			groups[n_groups].count = 1;
			n_groups++;
		} else {
			groups[g].count++;
		}
	}

	for (size_t i = 0; i < n_groups; i++) {
		if (groups[i].count == 1)
			ui_ok("Restored %s", groups[i].key);
		else
			ui_ok("Restored %s (%zu files)", groups[i].key, groups[i].count);
	}
	free(groups);
}

static int restore_file_list(const char *home, const char *repo, const char *tree_ref,
                             char **files, size_t n_files, int prompt_overwrite,
                             size_t *n_restored_out)
{
	if (n_restored_out)
		*n_restored_out = 0;
	if (n_files == 0)
		return RICE_OK;

	const char *ref = tree_ref ? tree_ref : "HEAD";

	/* Batch-fetch all tree blob OIDs in one Git process */
	char *ls_args[] = {"-c", "core.quotePath=false", "ls-tree", "-r", (char *)ref};
	char *tree_raw = NULL;
	if (run_git_argv(repo, home, 1, &tree_raw, 5, ls_args) != 0 || !tree_raw) {
		free(tree_raw);
		ui_err("failed to inspect %s tree", ref);
		return RICE_ERR_SOURCE;
	}

	size_t n_head = 0, cap_head = 16;
	struct head_oid_entry *head_entries = malloc(cap_head * sizeof(*head_entries));
	char **conflicts = calloc(n_files, sizeof(*conflicts));
	char **missing = calloc(n_files, sizeof(*missing));
	struct existing_target *existing = calloc(n_files, sizeof(*existing));
	if (!head_entries || !conflicts || !missing || !existing) {
		free(head_entries);
		free(conflicts);
		free(missing);
		free(existing);
		free(tree_raw);
		return RICE_ERR_GENERAL;
	}

	char *saveptr = NULL;
	for (char *line = strtok_r(tree_raw, "\n", &saveptr); line;
	     line = strtok_r(NULL, "\n", &saveptr)) {
		char *tab = strchr(line, '\t');
		if (!tab)
			continue;
		*tab++ = '\0';
		char *oid = skip_ws_tokens(line, 2);
		if (!oid)
			continue;
		if (n_head == cap_head) {
			cap_head *= 2;
			struct head_oid_entry *g = realloc(head_entries, cap_head * sizeof(*head_entries));
			if (!g) {
				free(head_entries);
				free(conflicts);
				free(missing);
				free(existing);
				free(tree_raw);
				return RICE_ERR_GENERAL;
			}
			head_entries = g;
		}
		unquote_git_path(tab);
		head_entries[n_head].path = tab;
		head_entries[n_head].oid = oid;
		n_head++;
	}

	int rc = RICE_OK;
	size_t n_conflicts = 0, n_missing = 0, n_existing = 0;

	for (size_t i = 0; i < n_files; i++) {
		char *rel = files[i];
		const char *h_oid = find_head_oid(head_entries, n_head, rel);
		if (!h_oid) {
			ui_err("'%s' not found in HEAD", rel);
			rc = RICE_ERR_SOURCE;
			goto cleanup;
		}

		char *dst = path_join(home, rel);
		if (!dst) {
			rc = RICE_ERR_GENERAL;
			goto cleanup;
		}

		/* Normalize parent directory only so symlinks on disk are checked directly with lstat */
		const char *slash = strrchr(dst, '/');
		char *norm_parent = NULL;
		if (slash && slash != dst) {
			size_t plen = (size_t)(slash - dst);
			char *parent = malloc(plen + 1);
			if (parent) {
				memcpy(parent, dst, plen);
				parent[plen] = '\0';
				norm_parent = path_normalize(parent);
				free(parent);
			}
		} else {
			norm_parent = rice_strdup(home);
		}
		if (!norm_parent || !path_is_within(norm_parent, home)) {
			free(norm_parent);
			free(dst);
			ui_err("refusing to restore '%s' outside HOME", rel);
			rc = RICE_ERR_FS;
			goto cleanup;
		}
		free(norm_parent);

		struct stat st;
		if (lstat(dst, &st) != 0) {
			if (errno != ENOENT) {
				ui_err("cannot access '%s': %s", dst, strerror(errno));
				free(dst);
				rc = RICE_ERR_FS;
				goto cleanup;
			}
			free(dst);
			missing[n_missing++] = rel;
			continue;
		}

		/* Preserve any existing symlink, directory, or non-regular file as a conflict */
		if (S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) {
			conflicts[n_conflicts++] = rice_strdup(rel);
			free(dst);
			if (!conflicts[n_conflicts - 1]) {
				n_conflicts--;
				rc = RICE_ERR_GENERAL;
				goto cleanup;
			}
			continue;
		}
		if (access(dst, R_OK) != 0) {
			ui_err("permission denied reading '%s'", dst);
			free(dst);
			rc = RICE_ERR_FS;
			goto cleanup;
		}

		existing[n_existing].rel = rel;
		existing[n_existing].norm = dst;
		existing[n_existing].head_oid = h_oid;
		n_existing++;
	}

	/* Batch-hash existing files in chunks of 64 to avoid per-file Git forks */
	for (size_t off = 0; off < n_existing; off += 64) {
		size_t chunk = (n_existing - off > 64) ? 64 : (n_existing - off);
		char *h_args[65];
		h_args[0] = "hash-object";
		for (size_t k = 0; k < chunk; k++)
			h_args[1 + k] = existing[off + k].norm;

		char *hash_out = NULL;
		if (run_git_argv(repo, home, 1, &hash_out, (int)(1 + chunk), h_args) != 0 || !hash_out) {
			free(hash_out);
			ui_err("failed to hash existing files");
			rc = RICE_ERR_FS;
			goto cleanup;
		}

		char *hsave = NULL;
		char *hline = strtok_r(hash_out, "\n", &hsave);
		for (size_t k = 0; k < chunk; k++) {
			if (!hline) {
				free(hash_out);
				ui_err("unexpected hash-object output");
				rc = RICE_ERR_FS;
				goto cleanup;
			}
			hline[strcspn(hline, "\r")] = '\0';
			if (strcmp(hline, existing[off + k].head_oid) != 0) {
				conflicts[n_conflicts] = rice_strdup(existing[off + k].rel);
				if (!conflicts[n_conflicts]) {
					free(hash_out);
					rc = RICE_ERR_GENERAL;
					goto cleanup;
				}
				n_conflicts++;
			}
			hline = strtok_r(NULL, "\n", &hsave);
		}
		free(hash_out);
	}

	int conflicts_skipped = 0;
	if (n_conflicts > 0) {
		for (size_t i = 0; i < n_conflicts; i++)
			fprintf(stderr, "Conflict: %s\n", conflicts[i]);

		char prompt[512];
		if (n_conflicts == 1)
			snprintf(prompt, sizeof(prompt),
			         "Back up existing file to %s.bak and replace?", conflicts[0]);
		else
			snprintf(prompt, sizeof(prompt),
			         "Back up %zu existing files (.bak) and replace?", n_conflicts);

		if (prompt_overwrite && ui_confirm(prompt)) {
			for (size_t i = 0; i < n_conflicts; i++) {
				char *src = path_join(home, conflicts[i]);
				if (!src) {
					rc = RICE_ERR_GENERAL;
					goto cleanup;
				}
				if (backup_conflict_path(src, NULL, 0) != 0) {
					ui_err("failed to back up '%s': %s", conflicts[i], strerror(errno));
					free(src);
					rc = RICE_ERR_FS;
					goto cleanup;
				}
				free(src);
				missing[n_missing++] = conflicts[i];
			}
		} else {
			conflicts_skipped = 1;
		}
	}

	if (n_missing > 0) {
		/* Restore only verified-missing files without -f */
		char **co_args = calloc(3 + n_missing, sizeof(*co_args));
		if (!co_args) {
			rc = RICE_ERR_GENERAL;
			goto cleanup;
		}
		co_args[0] = "checkout";
		co_args[1] = (char *)ref;
		co_args[2] = "--";
		for (size_t i = 0; i < n_missing; i++) {
			co_args[3 + i] = path_join(home, missing[i]);
			if (!co_args[3 + i]) {
				for (size_t j = 0; j < i; j++)
					free(co_args[3 + j]);
				free(co_args);
				rc = RICE_ERR_GENERAL;
				goto cleanup;
			}
		}

		int is_head = (strcmp(ref, "HEAD") == 0);
		char **all_skipped = NULL;
		size_t n_skipped = 0;
		char **restore_skipped = NULL;
		size_t n_restore_skipped = 0;
		char *tmp_idx_dir = NULL;
		char *saved_idx_env = NULL;

		if (is_head) {
			restore_skipped = calloc(n_missing, sizeof(*restore_skipped));
			if (restore_skipped && index_get_paths(repo, home, 0, &all_skipped, &n_skipped) == 0 && n_skipped > 0) {
				for (size_t i = 0; i < n_missing; i++) {
					if (str_list_contains(all_skipped, n_skipped, missing[i]))
						restore_skipped[n_restore_skipped++] = missing[i];
				}
				if (n_restore_skipped > 0)
					index_update_skip_worktree(repo, home, restore_skipped, n_restore_skipped, 0);
			}
		} else {
			/* Use a throwaway index so restoring from another branch never mutates ~/.rice/index */
			tmp_idx_dir = make_private_tmpdir("rice-idx");
			char *tmp_idx = tmp_idx_dir ? path_join(tmp_idx_dir, "index") : NULL;
			if (!tmp_idx) {
				rm_rf(tmp_idx_dir);
				free(tmp_idx_dir);
				for (size_t i = 0; i < n_missing; i++)
					free(co_args[3 + i]);
				free(co_args);
				rc = RICE_ERR_FS;
				goto cleanup;
			}
			const char *old_idx = getenv("GIT_INDEX_FILE");
			if (old_idx)
				saved_idx_env = rice_strdup(old_idx);
			setenv("GIT_INDEX_FILE", tmp_idx, 1);
			free(tmp_idx);
		}

		char target[128];
		if (n_missing == 1)
			snprintf(target, sizeof(target), "%s", missing[0]);
		else {
			restore_group_key(missing[0], target, sizeof(target));
			size_t tlen = strlen(target);
			snprintf(target + tlen, sizeof(target) - tlen, " (+%zu more)", n_missing - 1);
		}

		if (run_git_quiet_target(repo, home, "Restoring", target, "restore failed",
		                         (int)(3 + n_missing), co_args) != 0) {
			if (is_head && n_restore_skipped > 0)
				index_update_skip_worktree(repo, home, restore_skipped, n_restore_skipped, 1);
			rc = RICE_ERR_GENERAL;
		}

		if (!is_head) {
			if (saved_idx_env) {
				setenv("GIT_INDEX_FILE", saved_idx_env, 1);
				free(saved_idx_env);
			} else {
				unsetenv("GIT_INDEX_FILE");
			}
			rm_rf(tmp_idx_dir);
			free(tmp_idx_dir);
		}

		free(restore_skipped);
		free_str_list(all_skipped, n_skipped);
		for (size_t i = 0; i < n_missing; i++)
			free(co_args[3 + i]);
		free(co_args);
		if (rc != RICE_OK)
			goto cleanup;

		print_restored_groups(missing, n_missing);
		if (n_restored_out)
			*n_restored_out = n_missing;
	}

	if (rc == RICE_OK && conflicts_skipped)
		rc = RICE_ERR_CANCEL;

cleanup:
	for (size_t i = 0; i < n_existing; i++)
		free(existing[i].norm);
	free(existing);
	free(missing);
	for (size_t i = 0; i < n_conflicts; i++)
		free(conflicts[i]);
	free(conflicts);
	free(head_entries);
	free(tree_raw);
	return rc;
}

static int resolve_tree_ref(const char *repo, const char *home,
                            const char *ext_repo, const char *ext_branch,
                            char **ref_out)
{
	if (ext_repo || !ext_branch) {
		*ref_out = rice_strdup("HEAD");
		return *ref_out ? RICE_OK : RICE_ERR_GENERAL;
	}

	char local_ref[512];
	snprintf(local_ref, sizeof(local_ref), "refs/heads/%s", ext_branch);
	if (ref_exists(repo, home, local_ref)) {
		*ref_out = rice_strdup(local_ref);
		return *ref_out ? RICE_OK : RICE_ERR_GENERAL;
	}

	if (fetch_all_remote_refs(repo, home) != 0)
		return RICE_ERR_SOURCE;

	char remote_ref[512];
	snprintf(remote_ref, sizeof(remote_ref), "refs/remotes/origin/%s", ext_branch);
	if (ref_exists(repo, home, remote_ref)) {
		*ref_out = rice_strdup(remote_ref);
		return *ref_out ? RICE_OK : RICE_ERR_GENERAL;
	}

	ui_err("branch '%s' not found locally or on origin", ext_branch);
	return RICE_ERR_SOURCE;
}

int cmd_restore(int argc, char **argv)
{
	const char *ext_repo = NULL;
	const char *ext_branch = NULL;
	for (int i = 0; i < argc; i++) {
		if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--repo") == 0) {
			if (i + 1 >= argc || argv[i + 1][0] == '\0') {
				ui_err("'%s' requires a value", argv[i]);
				return RICE_ERR_ARGS;
			}
			if (ext_repo) {
				ui_err("duplicate '%s' option", argv[i]);
				return RICE_ERR_ARGS;
			}
			ext_repo = argv[++i];
		} else if (strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--branch") == 0) {
			if (i + 1 >= argc || argv[i + 1][0] == '\0') {
				ui_err("'%s' requires a value", argv[i]);
				return RICE_ERR_ARGS;
			}
			if (ext_branch) {
				ui_err("duplicate '%s' option", argv[i]);
				return RICE_ERR_ARGS;
			}
			ext_branch = argv[++i];
		} else if (argv[i][0] == '-') {
			ui_err("unknown option '%s'", argv[i]);
			return RICE_ERR_ARGS;
		} else {
			return ui_err_usage("rice restore [-r <repo>] [-b <branch>]");
		}
	}

	char *home = NULL, *repo = NULL, *tree_ref = NULL;
	int rc = open_repo_or_external(ext_repo, ext_branch, &home, &repo);
	if (rc != RICE_OK)
		return rc;

	rc = resolve_tree_ref(repo, home, ext_repo, ext_branch, &tree_ref);
	if (rc != RICE_OK)
		goto out;

	char *ls_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "--name-only", tree_ref};
	char *tree_out = NULL;
	if (run_git_argv(repo, home, 1, &tree_out, 7, ls_args) != 0 || !tree_out) {
		ui_err("nothing to restore (%s not found)", tree_ref);
		free(tree_out);
		rc = RICE_ERR_SOURCE;
		goto out;
	}

	char **files = NULL;
	size_t n_files = 0;
	if (split_lines(tree_out, &files, &n_files) != 0) {
		free(tree_out);
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	size_t n_restored = 0;
	rc = restore_file_list(home, repo, tree_ref, files, n_files, 1, &n_restored);
	if (rc == RICE_OK) {
		if (n_restored > 0)
			ui_ok("Restored %zu %s", n_restored, n_restored == 1 ? "file" : "files");
		else
			ui_ok("All dotfiles up to date");
	}

	free(files);
	free(tree_out);
out:
	free(tree_ref);
	if (ext_repo && repo)
		rm_rf(repo);
	free(home);
	free(repo);
	return rc;
}

/* Basename stem: strip one trailing extension; dotfiles without extension keep full name. */
static int base_stem_equals(const char *base, const char *name)
{
	const char *dot = strrchr(base, '.');
	if (!dot || dot == base || dot[1] == '\0')
		return 0;
	size_t stem_len = (size_t)(dot - base);
	return strlen(name) == stem_len && strncmp(base, name, stem_len) == 0;
}

/* Collect entries matching name by basename (want_stem=0) or by basename stem (want_stem=1),
   skipping entries nested inside an already-matched directory. Returns count. */
static size_t collect_matches(char *const *entries, size_t n_entries, const char *name,
                              int want_stem, char **matches)
{
	size_t n_matches = 0;
	for (size_t i = 0; i < n_entries; i++) {
		const char *entry = entries[i];
		const char *slash = strrchr(entry, '/');
		const char *base = slash ? slash + 1 : entry;
		int hit = (strcmp(base, name) == 0) || (want_stem && base_stem_equals(base, name));
		if (!hit)
			continue;

		int nested = 0;
		for (size_t j = 0; j < n_matches; j++) {
			size_t plen = strlen(matches[j]);
			if (strncmp(entry, matches[j], plen) == 0 && entry[plen] == '/') {
				nested = 1;
				break;
			}
		}
		if (nested)
			continue;

		matches[n_matches++] = (char *)entry;
	}
	return n_matches;
}

int repo_install_package(const char *name, const char *ext_repo, const char *ext_branch)
{
	if (!name || name[0] == '\0')
		return RICE_ERR_ARGS;

	char *home = NULL, *repo = NULL, *tree_ref = NULL;
	int rc = open_repo_or_external(ext_repo, ext_branch, &home, &repo);
	if (rc != RICE_OK)
		return rc;

	rc = resolve_tree_ref(repo, home, ext_repo, ext_branch, &tree_ref);
	if (rc != RICE_OK)
		goto out;

	char *ls_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "-t", "--name-only", tree_ref};
	char *tree_out = NULL;
	if (run_git_argv(repo, home, 1, &tree_out, 8, ls_args) != 0 || !tree_out) {
		ui_err("bare repository has no commits on %s", tree_ref);
		free(tree_out);
		rc = RICE_ERR_SOURCE;
		goto out;
	}

	char **all_entries = NULL;
	size_t n_entries = 0;
	if (split_lines(tree_out, &all_entries, &n_entries) != 0) {
		free(tree_out);
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	/* Exact filename match wins; otherwise extensionless match on a unique stem.
	   Never guess among multiple matches. */
	size_t mcap = n_entries ? n_entries : 1;
	char **matches = malloc(mcap * sizeof(*matches));
	if (!matches) {
		free(all_entries);
		free(tree_out);
		rc = RICE_ERR_GENERAL;
		goto out;
	}

	size_t n_matches = collect_matches(all_entries, n_entries, name, 0, matches);
	if (n_matches == 0)
		n_matches = collect_matches(all_entries, n_entries, name, 1, matches);

	if (n_matches == 0) {
		ui_err("'%s' not found in bare repository", name);
		rc = RICE_ERR_SOURCE;
		goto free_matches;
	}

	if (n_matches > 1) {
		ui_err("ambiguous name '%s': %zu matches:", name, n_matches);
		for (size_t j = 0; j < n_matches; j++)
			fprintf(stderr, "  %s\n", matches[j]);
		rc = RICE_ERR_ARGS;
		goto free_matches;
	}

	const char *selected = matches[0];

	size_t top_len = strlen(":/") + strlen(selected) + 1;
	char *top_spec = malloc(top_len);
	if (!top_spec) {
		rc = RICE_ERR_GENERAL;
		goto free_matches;
	}
	snprintf(top_spec, top_len, ":/%s", selected);
	char *sub_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "--name-only", tree_ref, "--", top_spec};
	char *sub_out = NULL;
	int sub_rc = run_git_argv(repo, home, 1, &sub_out, 9, sub_args);
	free(top_spec);
	if (sub_rc != 0 || !sub_out) {
		free(sub_out);
		rc = RICE_ERR_SOURCE;
		goto free_matches;
	}

	char **files = NULL;
	size_t n_files = 0;
	if (split_lines(sub_out, &files, &n_files) != 0 || n_files == 0) {
		free(files);
		free(sub_out);
		rc = RICE_ERR_SOURCE;
		goto free_matches;
	}

	rc = restore_file_list(home, repo, tree_ref, files, n_files, 1, NULL);
	if (rc == RICE_OK)
		ui_ok("Installed %zu file(s) from repository (%s)", n_files, selected);

	free(files);
	free(sub_out);

free_matches:
	free(matches);
	free(all_entries);
	free(tree_out);
out:
	free(tree_ref);
	if (ext_repo && repo)
		rm_rf(repo);
	free(home);
	free(repo);
	return rc;
}

int cmd_doctor(int argc, char **argv)
{
	(void)argv;
	if (argc != 0)
		return ui_err_usage("rice doctor");

	int has_git = tool_exists("git");
	int has_curl = tool_exists("curl");
	int has_tar = tool_exists("tar");
	int has_unzip = tool_exists("unzip");
	int has_zstd = tool_exists("zstd");
	int has_sha256 = tool_exists("sha256sum");

	const char *tool_headers[] = {"TOOL", "ROLE", "STATUS", "NOTES"};
	const char *tool_cells[] = {
		"git", "required", has_git ? "ok" : "MISSING", "",
		"curl", "optional", has_curl ? "ok" : "missing", has_curl ? "" : "needed for remote URLs",
		"tar", "optional", has_tar ? "ok" : "missing", has_tar ? "" : "needed for .tar.*",
		"unzip", "optional", has_unzip ? "ok" : "missing", has_unzip ? "" : "needed for .zip",
		"zstd", "optional", has_zstd ? "ok" : "missing", has_zstd ? "" : "needed for .tar.zst",
		"sha256sum", "optional", has_sha256 ? "ok" : "missing", has_sha256 ? "" : "needed for rice bin"
	};
	ui_table(stdout, 4, tool_headers, 6, tool_cells);

	if (!has_git)
		return RICE_ERR_DEP;

	char *home = NULL, *repo = NULL;
	int rc = repo_paths(&home, &repo);
	if (rc != RICE_OK)
		return rc;

	int exists = file_exists(repo);
	char *wt_out = NULL, *br_out = NULL, *rem_out = NULL;
	const char *branch_val = "(n/a)";
	const char *remote_val = "(none)";
	const char *perm_val = "(n/a)";

	if (exists) {
		rc = ensure_repo_exists(repo, home);
		if (rc == RICE_OK) {
			char *wt_args[] = {"config", "--get", "core.worktree"};
			run_git_argv(repo, home, 1, &wt_out, 3, wt_args);
			if (wt_out)
				wt_out[strcspn(wt_out, "\n")] = '\0';

			char *br_args[] = {"symbolic-ref", "--short", "HEAD"};
			if (run_git_argv(repo, home, 1, &br_out, 3, br_args) == 0 && br_out) {
				br_out[strcspn(br_out, "\n")] = '\0';
				branch_val = br_out;
			} else {
				branch_val = "(detached or unborn)";
			}

			char *rem_args[] = {"remote"};
			run_git_argv(repo, home, 1, &rem_out, 1, rem_args);
			if (rem_out && rem_out[0] != '\0') {
				rem_out[strcspn(rem_out, "\n")] = '\0';
				remote_val = rem_out;
			}

			perm_val = (access(repo, R_OK | W_OK | X_OK) == 0) ? "ok" : "insufficient";
		}
	} else {
		rc = RICE_ERR_SOURCE;
	}

	putc('\n', stdout);
	const char *repo_headers[] = {"REPOSITORY", "VALUE"};
	const char *repo_cells[] = {
		"HOME", home,
		"repo", repo,
		"state", exists ? "exists" : "not initialized",
		"worktree", (wt_out && wt_out[0]) ? wt_out : "(unset)",
		"branch", branch_val,
		"remote", remote_val,
		"permissions", perm_val
	};
	ui_table(stdout, 2, repo_headers, 7, repo_cells);

	free(wt_out);
	free(br_out);
	free(rem_out);
	free(home);
	free(repo);
	return rc;
}

static void fmt_bytes(unsigned long long bytes, char *buf, size_t cap)
{
	if (bytes >= 1024ULL * 1024ULL) {
		unsigned long long mb = bytes / (1024ULL * 1024ULL);
		unsigned long long tenth = ((bytes % (1024ULL * 1024ULL)) * 10ULL) / (1024ULL * 1024ULL);
		if (mb < 10 && tenth > 0)
			snprintf(buf, cap, "%llu.%llu MB", mb, tenth);
		else
			snprintf(buf, cap, "%llu MB", (bytes + 512ULL * 1024ULL) / (1024ULL * 1024ULL));
	} else if (bytes >= 1024ULL) {
		snprintf(buf, cap, "%llu KB", (bytes + 512ULL) / 1024ULL);
	} else {
		snprintf(buf, cap, "%llu B", bytes);
	}
}

static unsigned long long dir_size_bytes(const char *path)
{
	DIR *d = opendir(path);
	if (!d)
		return 0;
	unsigned long long total = 0;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
			continue;
		char *sub = path_join(path, ent->d_name);
		if (!sub)
			continue;
		struct stat st;
		if (lstat(sub, &st) == 0) {
			if (S_ISDIR(st.st_mode))
				total += dir_size_bytes(sub);
			else if (S_ISREG(st.st_mode))
				total += (unsigned long long)st.st_size;
		}
		free(sub);
	}
	closedir(d);
	return total;
}

static int clean_push_item(char ***paths, int **is_dirs, size_t *n, size_t *cap,
                           char *path, int is_dir)
{
	if (*n == *cap) {
		size_t next = (*cap == 0) ? 16 : (*cap * 2);
		char **gp = realloc(*paths, next * sizeof(**paths));
		if (!gp)
			return -1;
		*paths = gp;
		int *gd = realloc(*is_dirs, next * sizeof(**is_dirs));
		if (!gd)
			return -1;
		*is_dirs = gd;
		*cap = next;
	}
	(*paths)[*n] = path;
	(*is_dirs)[*n] = is_dir;
	(*n)++;
	return 0;
}

static void print_clean_path(const char *path, const char *home)
{
	if (home) {
		size_t hlen = strlen(home);
		if (hlen > 1 && strncmp(path, home, hlen) == 0 &&
		    (path[hlen] == '/' || path[hlen] == '\0')) {
			printf("  ~%s\n", path + hlen);
			return;
		}
	}
	printf("  %s\n", path);
}

int cmd_clean(int argc, char **argv)
{
	int force = 0;
	if (argc == 1 && (strcmp(argv[0], "-f") == 0 || strcmp(argv[0], "--force") == 0)) {
		force = 1;
	} else if (argc != 0) {
		return ui_err_usage("rice clean [-f]");
	}

	char **tmp_paths = NULL, **bak_paths = NULL;
	int *tmp_dirs = NULL, *bak_dirs = NULL;
	size_t n_tmp = 0, cap_tmp = 0, n_bak = 0, cap_bak = 0;
	unsigned long long tmp_bytes = 0, bak_bytes = 0;

	/* 1. Scan rice-owned temporary downloads */
	char *cache_dirs[3] = {NULL, NULL, NULL};
	size_t n_cache_dirs = 0;
	char cdir_tmp[64];
	snprintf(cdir_tmp, sizeof(cdir_tmp), "/tmp/rice-%lu", (unsigned long)getuid());
	cache_dirs[n_cache_dirs++] = rice_strdup(cdir_tmp);
	const char *xdg = getenv("XDG_CACHE_HOME");
	char *cdir_home = NULL;
	if (xdg && xdg[0] == '/')
		cdir_home = path_join(xdg, "rice");
	else {
		char *h = get_home();
		if (h) {
			cdir_home = path_join(h, ".cache/rice");
			free(h);
		}
	}
	if (cdir_home)
		cache_dirs[n_cache_dirs++] = cdir_home;
	for (size_t ci = 0; ci < n_cache_dirs; ci++) {
		const char *cdir = cache_dirs[ci];
		if (!cdir)
			continue;
		struct stat cst;
		if (lstat(cdir, &cst) != 0 || !S_ISDIR(cst.st_mode) || cst.st_uid != getuid())
			continue;
		DIR *d = opendir(cdir);
		if (!d)
			continue;
		struct dirent *ent;
		while ((ent = readdir(d)) != NULL) {
			if (strncmp(ent->d_name, "rice-", 5) != 0 &&
			    strncmp(ent->d_name, ".rice-dl-", 9) != 0)
				continue;
			char *p = path_join(cdir, ent->d_name);
			if (!p)
				continue;
			struct stat st;
			if (lstat(p, &st) == 0 && S_ISREG(st.st_mode)) {
				if (clean_push_item(&tmp_paths, &tmp_dirs, &n_tmp, &cap_tmp, p, 0) == 0)
					tmp_bytes += (unsigned long long)st.st_size;
				else
					free(p);
			} else {
				free(p);
			}
		}
		closedir(d);
	}
	for (size_t ci = 0; ci < n_cache_dirs; ci++)
		free(cache_dirs[ci]);

	/* 2. Scan rice-managed .bak backups for tracked dotfiles in HEAD */
	char *home = NULL, *repo = NULL;
	struct stat rst;
	if (repo_paths(&home, &repo) == RICE_OK && lstat(repo, &rst) == 0 && S_ISDIR(rst.st_mode)) {
		char *ls_args[] = {"-c", "core.quotePath=false", "ls-tree", "--full-tree", "-r", "--name-only", "HEAD"};
		char *tree_out = NULL;
		if (run_git_argv(repo, home, 1, &tree_out, 7, ls_args) == 0 && tree_out) {
			char **files = NULL;
			size_t n_files = 0;
			if (split_lines(tree_out, &files, &n_files) == 0) {
				for (size_t i = 0; i < n_files; i++) {
					char *base = path_join(home, files[i]);
					if (!base)
						continue;
					size_t blen = strlen(base);
					int misses = 0;
					for (int idx = 0; idx < 1000 && misses < 3; idx++) {
						char *cand = malloc(blen + 16);
						if (!cand)
							break;
						if (idx == 0)
							snprintf(cand, blen + 16, "%s.bak", base);
						else
							snprintf(cand, blen + 16, "%s.bak.%d", base, idx);
						struct stat st;
						if (lstat(cand, &st) != 0) {
							free(cand);
							misses++;
							continue;
						}
						misses = 0;
						int is_d = S_ISDIR(st.st_mode);
						unsigned long long sz = is_d ? dir_size_bytes(cand)
						                             : (S_ISREG(st.st_mode) ? (unsigned long long)st.st_size : 0);
						if (clean_push_item(&bak_paths, &bak_dirs, &n_bak, &cap_bak, cand, is_d) == 0)
							bak_bytes += sz;
						else
							free(cand);
					}
					free(base);
				}
				free(files);
			}
		}
		free(tree_out);
	}
	char tmp_sz[32], bak_sz[32];
	fmt_bytes(tmp_bytes, tmp_sz, sizeof(tmp_sz));
	fmt_bytes(bak_bytes, bak_sz, sizeof(bak_sz));
	printf("Temporary downloads: %zu %s (%s)\n", n_tmp, n_tmp == 1 ? "file" : "files", tmp_sz);
	for (size_t i = 0; i < n_tmp; i++)
		print_clean_path(tmp_paths[i], home);
	printf("Managed backups:     %zu %s (%s)\n", n_bak, n_bak == 1 ? "file" : "files", bak_sz);
	for (size_t i = 0; i < n_bak; i++)
		print_clean_path(bak_paths[i], home);

	free(home);
	free(repo);

	int rc = RICE_OK;
	if (n_tmp == 0 && n_bak == 0) {
		ui_ok("Nothing to clean");
		goto out;
	}

	if (!force) {
		printf("\n");
		if (!ui_confirm("Remove these files?")) {
			rc = RICE_ERR_CANCEL;
			goto out;
		}
	}

	size_t removed = 0, failed = 0;
	for (size_t i = 0; i < n_tmp; i++) {
		if (unlink(tmp_paths[i]) == 0)
			removed++;
		else
			failed++;
	}
	for (size_t i = 0; i < n_bak; i++) {
		int r = bak_dirs[i] ? rm_rf(bak_paths[i]) : unlink(bak_paths[i]);
		if (r == 0)
			removed++;
		else
			failed++;
	}

	if (failed > 0) {
		ui_err("failed to remove %zu file(s)", failed);
		rc = RICE_ERR_FS;
	} else {
		ui_ok("Removed %zu %s", removed, removed == 1 ? "file" : "files");
	}

out:
	for (size_t i = 0; i < n_tmp; i++)
		free(tmp_paths[i]);
	for (size_t i = 0; i < n_bak; i++)
		free(bak_paths[i]);
	free(tmp_paths);
	free(bak_paths);
	free(tmp_dirs);
	free(bak_dirs);
	return rc;
}
