#define _XOPEN_SOURCE 700
#include "rice.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum source_kind {
  SRC_LOCAL_FILE,
  SRC_LOCAL_DIR,
  SRC_LOCAL_ARCHIVE,
  SRC_DIRECT_URL,
  SRC_GIT_REPO
};

struct parsed_source {
  enum source_kind kind;
  char *clone_url;
  char *branch;
  char *subpath;
  char *archive_url;
  char *raw_url;
  char *direct_url;
  char *local_path;
};

static void free_source(struct parsed_source *s) {
  free(s->clone_url);
  free(s->branch);
  free(s->subpath);
  free(s->archive_url);
  free(s->raw_url);
  free(s->direct_url);
  free(s->local_path);
  memset(s, 0, sizeof(*s));
}

static char *alloc_printf(const char *fmt, ...) {
  va_list ap, ap2;
  va_start(ap, fmt);
  va_copy(ap2, ap);
  int n = vsnprintf(NULL, 0, fmt, ap);
  va_end(ap);
  if (n < 0) {
    va_end(ap2);
    return NULL;
  }
  char *buf = malloc((size_t)n + 1);
  if (buf)
    vsnprintf(buf, (size_t)n + 1, fmt, ap2);
  va_end(ap2);
  return buf;
}

/* Parse GitHub/GitLab/Codeberg URL or shorthand into clone_url/branch/subpath
 * or direct_url. */
static int parse_install_source(const char *input, struct parsed_source *out) {
  memset(out, 0, sizeof(*out));
  if (!input || input[0] == '\0')
    return RICE_ERR_ARGS;

  /* Local existing file, directory, or archive */
  if (file_exists(input)) {
    struct stat st;
    if (lstat(input, &st) != 0)
      return RICE_ERR_FS;
    out->local_path = path_normalize(input);
    if (!out->local_path)
      return RICE_ERR_FS;
    if (S_ISDIR(st.st_mode))
      out->kind = SRC_LOCAL_DIR;
    else if (archive_type_from_name(out->local_path) != ARCHIVE_NONE)
      out->kind = SRC_LOCAL_ARCHIVE;
    else
      out->kind = SRC_LOCAL_FILE;
    return RICE_OK;
  }

  if (strncmp(input, "http://", 7) == 0 || strncmp(input, "https://", 8) == 0) {
    const char *host = strstr(input, "://") + 3;

    if (strncmp(host, "raw.githubusercontent.com/", 26) == 0) {
      out->kind = SRC_DIRECT_URL;
      out->direct_url = rice_strdup(input);
      return out->direct_url ? RICE_OK : RICE_ERR_GENERAL;
    }

    const char *gh = (strncmp(host, "github.com/", 11) == 0) ? host + 11 : NULL;
    const char *gl = (strncmp(host, "gitlab.com/", 11) == 0) ? host + 11 : NULL;
    const char *cb =
        (strncmp(host, "codeberg.org/", 13) == 0) ? host + 13 : NULL;
    const char *base_host = gh   ? "https://github.com/"
                            : gl ? "https://gitlab.com/"
                            : cb ? "https://codeberg.org/"
                                 : NULL;
    const char *rest = gh ? gh : (gl ? gl : cb);

    if (base_host && rest) {
      char *copy = rice_strdup(rest);
      if (!copy)
        return RICE_ERR_GENERAL;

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

        /* Strip trailing .git on repo if present */
        size_t rlen = strlen(repo);
        if (rlen > 4 && strcmp(repo + rlen - 4, ".git") == 0)
          repo[rlen - 4] = '\0';

        /* Check direct raw/release/archive forms */
        if ((tail && (strncmp(tail, "raw/", 4) == 0 ||
                      strncmp(tail, "-/raw/", 6) == 0 ||
                      strncmp(tail, "raw/branch/", 11) == 0 ||
                      strncmp(tail, "releases/", 9) == 0 ||
                      strncmp(tail, "archive/", 8) == 0 ||
                      strncmp(tail, "-/archive/", 10) == 0)) ||
            archive_type_from_name(input) != ARCHIVE_NONE) {
          free(copy);
          out->kind = SRC_DIRECT_URL;
          out->direct_url = rice_strdup(input);
          return out->direct_url ? RICE_OK : RICE_ERR_GENERAL;
        }

        size_t clen = strlen(base_host) + strlen(owner) + 1 + strlen(repo) + 5;
        out->clone_url = malloc(clen);
        if (!out->clone_url) {
          free(copy);
          return RICE_ERR_GENERAL;
        }
        snprintf(out->clone_url, clen, "%s%s/%s.git", base_host, owner, repo);
        out->kind = SRC_GIT_REPO;

        if (tail) {
          const char *after = NULL;
          int is_blob = 0;
          if (strncmp(tail, "tree/", 5) == 0)
            after = tail + 5;
          else if (strncmp(tail, "blob/", 5) == 0) {
            after = tail + 5;
            is_blob = 1;
          } else if (strncmp(tail, "-/tree/", 7) == 0)
            after = tail + 7;
          else if (strncmp(tail, "-/blob/", 7) == 0) {
            after = tail + 7;
            is_blob = 1;
          } else if (strncmp(tail, "src/branch/", 11) == 0)
            after = tail + 11;

          if (after) {
            const char *sp = strchr(after, '/');
            if (sp) {
              size_t blen = (size_t)(sp - after);
              out->branch = malloc(blen + 1);
              if (out->branch) {
                memcpy(out->branch, after, blen);
                out->branch[blen] = '\0';
              }
              if (*(sp + 1) != '\0')
                out->subpath = rice_strdup(sp + 1);
            } else {
              out->branch = rice_strdup(after);
            }
          }
          if (out->branch && out->subpath) {
            if (is_blob && gh)
              out->raw_url = alloc_printf("https://raw.githubusercontent.com/%s/%s/%s/%s",
                                          owner, repo, out->branch, out->subpath);
            else if (is_blob && gl)
              out->raw_url = alloc_printf("https://gitlab.com/%s/%s/-/raw/%s/%s",
                                          owner, repo, out->branch, out->subpath);
            else if (cb && strncmp(tail, "src/branch/", 11) == 0)
              out->raw_url = alloc_printf("https://codeberg.org/%s/%s/raw/branch/%s/%s",
                                          owner, repo, out->branch, out->subpath);
          }
        }
        if (!out->subpath) {
          const char *ref = out->branch ? out->branch : "HEAD";
          if (gl)
            out->archive_url = alloc_printf("%s%s/%s/-/archive/%s/%s-%s.tar.gz",
                                            base_host, owner, repo, ref, repo, ref);
          else
            out->archive_url = alloc_printf("%s%s/%s/archive/%s.tar.gz",
                                            base_host, owner, repo, ref);
        }
        free(copy);
        return RICE_OK;
      }
      free(copy);
    }

    out->kind = SRC_DIRECT_URL;
    out->direct_url = rice_strdup(input);
    return out->direct_url ? RICE_OK : RICE_ERR_GENERAL;
  }

  /* GitHub shorthand: owner/repo or owner/repo/path... */
  if (input[0] != '/' && input[0] != '.' && strchr(input, '/') != NULL) {
    char *copy = rice_strdup(input);
    if (!copy)
      return RICE_ERR_GENERAL;
    char *owner = copy;
    char *s1 = strchr(owner, '/');
    *s1++ = '\0';
    char *repo = s1;
    char *s2 = strchr(repo, '/');
    if (s2)
      *s2++ = '\0';

    if (owner[0] == '\0' || repo[0] == '\0') {
      free(copy);
      return RICE_ERR_SOURCE;
    }
    size_t clen =
        strlen("https://github.com/") + strlen(owner) + 1 + strlen(repo) + 5;
    out->clone_url = malloc(clen);
    if (!out->clone_url) {
      free(copy);
      return RICE_ERR_GENERAL;
    }
    snprintf(out->clone_url, clen, "https://github.com/%s/%s.git", owner, repo);
    out->kind = SRC_GIT_REPO;
    if (s2 && s2[0] != '\0')
      out->subpath = rice_strdup(s2);
    else
      out->archive_url = alloc_printf("https://github.com/%s/%s/archive/HEAD.tar.gz",
                                      owner, repo);
    free(copy);
    return RICE_OK;
  }

  ui_err("invalid or missing source '%s'", input);
  return RICE_ERR_SOURCE;
}

static int confirm_overwrite(const char *dst, int batch_stdin) {
  char prompt[512];
  snprintf(prompt, sizeof(prompt), "Overwrite '%s'?", dst);
  if (batch_stdin) {
    int ans = ui_confirm_tty(prompt);
    if (ans < 0)
      return RICE_ERR_GENERAL;
    return ans ? RICE_OK : RICE_ERR_CANCEL;
  }
  return ui_confirm(prompt) ? RICE_OK : RICE_ERR_CANCEL;
}

static int install_single_file(const char *src_file, const char *dst_arg,
                               int batch_stdin) {
  char *norm_dst = path_normalize(dst_arg ? dst_arg : ".");
  if (!norm_dst)
    return RICE_ERR_FS;

  struct stat st;
  char *final_dst = NULL;
  if (lstat(norm_dst, &st) == 0 && S_ISDIR(st.st_mode)) {
    final_dst = path_join(norm_dst, path_basename(src_file));
    free(norm_dst);
  } else {
    final_dst = norm_dst;
  }
  if (!final_dst)
    return RICE_ERR_GENERAL;

  if (file_exists(final_dst)) {
    int crc = confirm_overwrite(final_dst, batch_stdin);
    if (crc != RICE_OK) {
      free(final_dst);
      return crc;
    }
  }

  int rc =
      (stage_copy_atomic(src_file, final_dst) == 0) ? RICE_OK : RICE_ERR_FS;
  if (rc == RICE_OK)
    ui_ok("Installed %s", final_dst);
  free(final_dst);
  return rc;
}

static int install_dir_recursive(const char *src_dir, const char *dst_dir,
                                 int ask_overwrite, int batch_stdin,
                                 size_t *count) {
  DIR *d = opendir(src_dir);
  if (!d)
    return RICE_ERR_FS;

  if (mkdir_p(dst_dir) != 0) {
    closedir(d);
    return RICE_ERR_FS;
  }

  int rc = RICE_OK;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 ||
        strcmp(ent->d_name, ".git") == 0)
      continue;

    char *src_child = path_join(src_dir, ent->d_name);
    char *dst_child = path_join(dst_dir, ent->d_name);
    if (!src_child || !dst_child) {
      free(src_child);
      free(dst_child);
      rc = RICE_ERR_GENERAL;
      break;
    }

    struct stat st;
    if (lstat(src_child, &st) != 0) {
      rc = RICE_ERR_FS;
    } else if (S_ISLNK(st.st_mode)) {
      ui_warn("skipping symlink '%s'", src_child);
    } else if (S_ISDIR(st.st_mode)) {
      rc = install_dir_recursive(src_child, dst_child, ask_overwrite,
                                 batch_stdin, count);
    } else if (S_ISREG(st.st_mode)) {
      if (ask_overwrite && file_exists(dst_child))
        rc = confirm_overwrite(dst_child, batch_stdin);
      if (rc == RICE_OK) {
        if (stage_copy_atomic(src_child, dst_child) != 0)
          rc = RICE_ERR_FS;
        else
          (*count)++;
      }
    }

    free(src_child);
    free(dst_child);
    if (rc != RICE_OK)
      break;
  }

  closedir(d);
  return rc;
}

static char *resolve_dir_dest(const struct parsed_source *src,
                              const char *dest_arg) {
  if (dest_arg)
    return path_normalize(dest_arg);

  if (src->kind == SRC_GIT_REPO) {
    if (src->subpath) {
      const char *b = path_basename(src->subpath);
      if (b && b[0] != '\0')
        return path_normalize(b);
    } else if (src->clone_url) {
      const char *b = path_basename(src->clone_url);
      char *name = rice_strdup(b);
      if (name) {
        size_t len = strlen(name);
        if (len > 4 && strcmp(name + len - 4, ".git") == 0)
          name[len - 4] = '\0';
        char *res =
            (name[0] != '\0') ? path_normalize(name) : path_normalize(".");
        free(name);
        return res;
      }
    }
  } else if (src->kind == SRC_LOCAL_DIR && src->local_path) {
    const char *b = path_basename(src->local_path);
    if (b && b[0] != '\0' && strcmp(b, ".") != 0)
      return path_normalize(b);
  } else if ((src->kind == SRC_DIRECT_URL && src->direct_url &&
              archive_type_from_name(src->direct_url) == ARCHIVE_ZIP) ||
             (src->kind == SRC_LOCAL_ARCHIVE && src->local_path &&
              archive_type_from_name(src->local_path) == ARCHIVE_ZIP)) {
    const char *raw =
        (src->kind == SRC_DIRECT_URL) ? src->direct_url : src->local_path;
    const char *b = path_basename(raw);
    if (b && b[0] != '\0') {
      char *name = rice_strdup(b);
      if (name) {
        size_t len = strlen(name);
        if (len > 4)
          name[len - 4] = '\0';
        char *res =
            (name[0] != '\0') ? path_normalize(name) : path_normalize(".");
        free(name);
        return res;
      }
    }
  }

  return path_normalize(".");
}

static int install_dir_summary(const char *src_dir,
                               const struct parsed_source *src,
                               const char *dest_arg, int batch_stdin) {
  char *dst = resolve_dir_dest(src, dest_arg);
  if (!dst)
    return RICE_ERR_FS;

  size_t count = 0;
  int rc = install_dir_recursive(src_dir, dst, 1, batch_stdin, &count);
  if (rc == RICE_OK)
    ui_ok("Installed %zu file(s) to %s", count, dst);
  free(dst);
  return rc;
}

/* Drop Git metadata and reject absolute or repo-escaping symlinks before
 * copying. */
static int sanitize_clone(const char *root, const char *root_norm,
                          const char *dir) {
  DIR *d = opendir(dir);
  if (!d)
    return RICE_ERR_FS;

  int rc = RICE_OK;
  struct dirent *ent;
  while (rc == RICE_OK && (ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;

    char *path = path_join(dir, ent->d_name);
    if (!path) {
      rc = RICE_ERR_GENERAL;
      break;
    }

    if (strcmp(ent->d_name, ".git") == 0) {
      /* metadata (dir or worktree file) is never installed */
      if (rm_rf(path) != 0)
        rc = RICE_ERR_FS;
      free(path);
      continue;
    }

    struct stat st;
    if (lstat(path, &st) != 0) {
      rc = RICE_ERR_FS;
    } else if (S_ISLNK(st.st_mode)) {
      char target[PATH_MAX];
      ssize_t n = readlink(path, target, sizeof(target) - 1);
      if (n < 0) {
        rc = RICE_ERR_FS;
      } else {
        target[n] = '\0';
        int safe = 0;
        if (target[0] != '/') {
          char *joined = path_join(dir, target);
          char *norm = joined ? path_normalize(joined) : NULL;
          safe = norm && path_is_within(norm, root_norm);
          free(joined);
          free(norm);
        }
        if (!safe) {
          ui_err("refusing to install symlink '%s' -> '%s' outside repository",
                 path + strlen(root) + 1, target);
          rc = RICE_ERR_SOURCE;
        }
      }
    } else if (S_ISDIR(st.st_mode)) {
      rc = sanitize_clone(root, root_norm, path);
    }
    free(path);
  }

  closedir(d);
  return rc;
}

static int install_git_repo(const char *clone_dir,
                            const struct parsed_source *src,
                            const char *dest_arg, int batch_stdin) {
  char *dst = resolve_dir_dest(src, dest_arg);
  char *root_norm = path_normalize(clone_dir);
  if (!dst || !root_norm) {
    free(dst);
    free(root_norm);
    return RICE_ERR_FS;
  }

  int rc = sanitize_clone(clone_dir, root_norm, clone_dir);
  free(root_norm);
  if (rc == RICE_OK && file_exists(dst))
    rc = confirm_overwrite(dst, batch_stdin);
  if (rc == RICE_OK && mkdir_p(dst) != 0)
    rc = RICE_ERR_FS;
  if (rc == RICE_OK) {
    char *src_dir = path_join(clone_dir, ".");
    char *cp_args[] = {"cp", "-a", "--", src_dir, dst, NULL};
    if (!src_dir || run_process(cp_args) != 0) {
      ui_err("failed to copy repository to %s", dst);
      rc = RICE_ERR_FS;
    }
    free(src_dir);
  }
  if (rc == RICE_OK)
    ui_ok("Installed repository to %s", dst);
  free(dst);
  return rc;
}

static char *find_single_subdir(const char *dir) {
  DIR *d = opendir(dir);
  if (!d)
    return NULL;
  char *found = NULL;
  int count = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    if (++count > 1) {
      free(found);
      found = NULL;
      break;
    }
    found = path_join(dir, ent->d_name);
  }
  closedir(d);
  struct stat st;
  if (count != 1 || !found || lstat(found, &st) != 0 || !S_ISDIR(st.st_mode)) {
    free(found);
    return NULL;
  }
  return found;
}

static int run_git_quiet_step(char *const argv[], const char *label,
                              const char *target) {
  char *err_out = NULL;
  int rc = run_process_spinner(argv, NULL, &err_out, label, target);
  if (rc != 0) {
    ui_err("%s failed", label);
    ui_diag(err_out);
  }
  free(err_out);
  return rc;
}

struct edit_entry {
  char *rel;
  char *staged;
};

struct edit_plan_item {
  char *rel;
  char *staged;
  char *dst;
};

static void free_edit_entries(struct edit_entry *entries, size_t n) {
  for (size_t i = 0; i < n; i++) {
    free(entries[i].rel);
    free(entries[i].staged);
  }
  free(entries);
}

static void free_edit_plan(struct edit_plan_item *items, size_t n) {
  for (size_t i = 0; i < n; i++) {
    free(items[i].rel);
    free(items[i].staged);
    free(items[i].dst);
  }
  free(items);
}

static int cmp_edit_entry(const void *a, const void *b) {
  const struct edit_entry *ea = a;
  const struct edit_entry *eb = b;
  return strcmp(ea->rel, eb->rel);
}

static int add_edit_entry(struct edit_entry **entries, size_t *n, size_t *cap,
                          const char *rel, const char *staged) {
  if (*n == *cap) {
    size_t ncap = (*cap == 0) ? 16 : (*cap * 2);
    struct edit_entry *tmp = realloc(*entries, ncap * sizeof(*tmp));
    if (!tmp)
      return RICE_ERR_GENERAL;
    *entries = tmp;
    *cap = ncap;
  }
  (*entries)[*n].rel = rice_strdup(rel);
  (*entries)[*n].staged = rice_strdup(staged);
  if (!(*entries)[*n].rel || !(*entries)[*n].staged) {
    free((*entries)[*n].rel);
    free((*entries)[*n].staged);
    return RICE_ERR_GENERAL;
  }
  (*n)++;
  return RICE_OK;
}

static int collect_dir_entries(const char *dir, const char *rel_prefix,
                               struct edit_entry **entries, size_t *n,
                               size_t *cap) {
  DIR *d = opendir(dir);
  if (!d)
    return RICE_ERR_FS;

  int rc = RICE_OK;
  struct dirent *ent;
  while (rc == RICE_OK && (ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 ||
        strcmp(ent->d_name, ".git") == 0)
      continue;

    char *full = path_join(dir, ent->d_name);
    char *rel = rel_prefix ? path_join(rel_prefix, ent->d_name)
                           : rice_strdup(ent->d_name);
    if (!full || !rel) {
      free(full);
      free(rel);
      rc = RICE_ERR_GENERAL;
      break;
    }

    struct stat st;
    if (lstat(full, &st) != 0) {
      rc = RICE_ERR_FS;
    } else if (S_ISLNK(st.st_mode)) {
      ui_warn("skipping symlink '%s'", rel);
    } else if (S_ISDIR(st.st_mode)) {
      rc = collect_dir_entries(full, rel, entries, n, cap);
    } else if (S_ISREG(st.st_mode)) {
      rc = add_edit_entry(entries, n, cap, rel, full);
    }

    free(full);
    free(rel);
  }

  closedir(d);
  return rc;
}

static char *default_edit_base(const struct parsed_source *src,
                               int is_single_file) {
  if (is_single_file || src->kind == SRC_LOCAL_ARCHIVE ||
      src->kind == SRC_DIRECT_URL)
    return rice_strdup("");

  if (src->kind == SRC_GIT_REPO) {
    if (src->subpath) {
      const char *b = path_basename(src->subpath);
      if (b && b[0] != '\0')
        return rice_strdup(b);
    } else if (src->clone_url) {
      const char *b = path_basename(src->clone_url);
      char *name = rice_strdup(b);
      if (name) {
        size_t len = strlen(name);
        if (len > 4 && strcmp(name + len - 4, ".git") == 0)
          name[len - 4] = '\0';
        if (name[0] != '\0')
          return name;
        free(name);
      }
    }
  } else if (src->kind == SRC_LOCAL_DIR && src->local_path) {
    const char *b = path_basename(src->local_path);
    if (b && b[0] != '\0' && strcmp(b, ".") != 0)
      return rice_strdup(b);
  }

  return rice_strdup("");
}

static char *trim_ws(char *s) {
  while (*s == ' ' || *s == '\t')
    s++;
  size_t len = strlen(s);
  while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t'))
    s[--len] = '\0';
  return s;
}

static int has_dotdot_segment(const char *p) {
  const char *cur = p;
  while (*cur) {
    while (*cur == '/')
      cur++;
    if (*cur == '\0')
      break;
    const char *end = cur;
    while (*end && *end != '/')
      end++;
    if ((size_t)(end - cur) == 2 && cur[0] == '.' && cur[1] == '.')
      return 1;
    cur = end;
  }
  return 0;
}

static char *expand_dollar(const char *dst, const char *filename) {
  size_t count = 0;
  for (const char *p = dst; *p; p++) {
    if (*p == '$')
      count++;
  }
  size_t flen = strlen(filename);
  size_t len = strlen(dst) + count * flen + 1;
  char *out = malloc(len);
  if (!out)
    return NULL;
  char *w = out;
  for (const char *p = dst; *p; p++) {
    if (*p == '$') {
      memcpy(w, filename, flen);
      w += flen;
    } else {
      *w++ = *p;
    }
  }
  *w = '\0';
  return out;
}

static int resolve_manifest_dst(const char *raw_dst, const char *filename,
                                const char *home_norm, const char *cwd_norm,
                                size_t lineno, char **out_dst) {
  *out_dst = NULL;
  if (has_dotdot_segment(raw_dst)) {
    ui_err("manifest line %zu: unsafe '..' in destination '%s'", lineno,
           raw_dst);
    return RICE_ERR_SOURCE;
  }

  char *expanded_dollar = expand_dollar(raw_dst, filename);
  if (!expanded_dollar)
    return RICE_ERR_GENERAL;

  int is_tilde = 0;
  int is_rel = 0;
  char *path_to_norm = NULL;

  if (strcmp(expanded_dollar, "~") == 0 ||
      strncmp(expanded_dollar, "~/", 2) == 0) {
    is_tilde = 1;
    char *home = get_home();
    if (!home || home[0] == '\0') {
      free(home);
      free(expanded_dollar);
      ui_err("HOME is not set");
      return RICE_ERR_FS;
    }
    if (expanded_dollar[1] == '\0')
      path_to_norm = rice_strdup(home);
    else
      path_to_norm = path_join(home, expanded_dollar + 2);
    free(home);
  } else if (expanded_dollar[0] == '/') {
    path_to_norm = rice_strdup(expanded_dollar);
  } else {
    is_rel = 1;
    path_to_norm = rice_strdup(expanded_dollar);
  }
  free(expanded_dollar);

  if (!path_to_norm)
    return RICE_ERR_GENERAL;

  char *norm = path_normalize(path_to_norm);
  free(path_to_norm);
  if (!norm) {
    ui_err("manifest line %zu: invalid destination '%s'", lineno, raw_dst);
    return RICE_ERR_FS;
  }

  if (is_tilde && (!home_norm || !path_is_within(norm, home_norm))) {
    ui_err("manifest line %zu: destination escapes HOME via symlink '%s'",
           lineno, raw_dst);
    free(norm);
    return RICE_ERR_SOURCE;
  }
  if (is_rel && (!cwd_norm || !path_is_within(norm, cwd_norm))) {
    ui_err("manifest line %zu: destination escapes working directory via "
           "symlink '%s'",
           lineno, raw_dst);
    free(norm);
    return RICE_ERR_SOURCE;
  }

  struct stat st;
  if (lstat(norm, &st) == 0) {
    if (S_ISLNK(st.st_mode)) {
      ui_err("manifest line %zu: refusing symlink destination '%s'", lineno,
             norm);
      free(norm);
      return RICE_ERR_SOURCE;
    }
    if (S_ISDIR(st.st_mode)) {
      char *joined = path_join(norm, filename);
      free(norm);
      if (!joined)
        return RICE_ERR_GENERAL;
      norm = joined;
      if (lstat(norm, &st) == 0 &&
          (S_ISLNK(st.st_mode) || S_ISDIR(st.st_mode))) {
        ui_err("manifest line %zu: invalid destination '%s'", lineno, norm);
        free(norm);
        return RICE_ERR_SOURCE;
      }
    }
  }

  *out_dst = norm;
  return RICE_OK;
}

static int install_edit_root(const char *src_root, int is_single_file,
                             const struct parsed_source *src,
                             const char *tmpdir) {
  struct edit_entry *entries = NULL;
  size_t n_entries = 0, cap_entries = 0;
  int rc = RICE_OK;

  if (is_single_file) {
    struct stat st;
    if (lstat(src_root, &st) != 0)
      return RICE_ERR_FS;
    if (!S_ISREG(st.st_mode)) {
      ui_err("refusing to install non-regular file '%s'", src_root);
      return RICE_ERR_SOURCE;
    }
    rc = add_edit_entry(&entries, &n_entries, &cap_entries,
                        path_basename(src_root), src_root);
  } else {
    rc =
        collect_dir_entries(src_root, NULL, &entries, &n_entries, &cap_entries);
  }
  if (rc != RICE_OK) {
    free_edit_entries(entries, n_entries);
    return rc;
  }
  if (n_entries == 0) {
    free_edit_entries(entries, n_entries);
    ui_err("no installable files found in source");
    return RICE_ERR_SOURCE;
  }

  qsort(entries, n_entries, sizeof(*entries), cmp_edit_entry);

  char *base = default_edit_base(src, is_single_file);
  char *manifest_path = path_join(tmpdir, "install.manifest");
  if (!base || !manifest_path) {
    free(base);
    free(manifest_path);
    free_edit_entries(entries, n_entries);
    return RICE_ERR_GENERAL;
  }

  FILE *mf = fopen(manifest_path, "w");
  if (!mf) {
    free(base);
    free(manifest_path);
    free_edit_entries(entries, n_entries);
    return RICE_ERR_FS;
  }
  fprintf(mf, "# <source> : <destination>\n"
              "# Remove lines to skip files.'$' = original filename\n\n ");
  for (size_t i = 0; i < n_entries; i++) {
    const char *rel = entries[i].rel;
    const char *slash = strrchr(rel, '/');
    if (base[0] != '\0' && slash)
      fprintf(mf, "%s : ./%s/%.*s/$\n", rel, base, (int)(slash - rel), rel);
    else if (base[0] != '\0')
      fprintf(mf, "%s : ./%s/$\n", rel, base);
    else if (slash)
      fprintf(mf, "%s : ./%.*s/$\n", rel, (int)(slash - rel), rel);
    else
      fprintf(mf, "%s : ./$\n", rel);
  }
  fclose(mf);
  free(base);

  const char *ed = getenv("VISUAL");
  if (!ed || ed[0] == '\0')
    ed = getenv("EDITOR");
  if (!ed || ed[0] == '\0') {
    if (tool_exists("vi")) {
      ed = "vi";
    } else {
      ui_err("no editor configured (set VISUAL or EDITOR)");
      free(manifest_path);
      free_edit_entries(entries, n_entries);
      return RICE_ERR_DEP;
    }
  }

  size_t cmd_len = strlen(ed) + strlen(" \"$1\"") + 1;
  char *ed_cmd = malloc(cmd_len);
  if (!ed_cmd) {
    free(manifest_path);
    free_edit_entries(entries, n_entries);
    return RICE_ERR_GENERAL;
  }
  snprintf(ed_cmd, cmd_len, "%s \"$1\"", ed);
  char *ed_argv[] = {"sh", "-c", ed_cmd, "rice-editor", manifest_path, NULL};
  int erc = run_process(ed_argv);
  free(ed_cmd);
  if (erc != 0) {
    ui_err("editor exited with status %d; installation cancelled", erc);
    free(manifest_path);
    free_edit_entries(entries, n_entries);
    return RICE_ERR_CANCEL;
  }

  mf = fopen(manifest_path, "r");
  free(manifest_path);
  if (!mf) {
    free_edit_entries(entries, n_entries);
    return RICE_ERR_FS;
  }

  char *home = get_home();
  char *home_norm = (home && home[0] != '\0') ? path_normalize(home) : NULL;
  free(home);
  char *cwd_norm = path_normalize(".");

  struct edit_plan_item *plan = NULL;
  size_t n_plan = 0, cap_plan = 0;
  char *line = NULL;
  size_t line_cap = 0;
  ssize_t nread;
  size_t lineno = 0;

  while (rc == RICE_OK && (nread = getline(&line, &line_cap, mf)) >= 0) {
    lineno++;
    while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r'))
      line[--nread] = '\0';

    char *p = trim_ws(line);
    if (*p == '\0' || *p == '#')
      continue;

    char *sep = strstr(p, " : ");
    size_t sep_len = 3;
    if (!sep) {
      sep = strchr(p, ':');
      sep_len = 1;
    }
    if (!sep) {
      ui_err("manifest line %zu: missing ':' separator", lineno);
      rc = RICE_ERR_ARGS;
      break;
    }

    *sep = '\0';
    char *src_part = trim_ws(p);
    char *dst_part = trim_ws(sep + sep_len);
    if (src_part[0] == '\0' || dst_part[0] == '\0') {
      ui_err("manifest line %zu: empty source or destination", lineno);
      rc = RICE_ERR_ARGS;
      break;
    }

    const struct edit_entry *found = NULL;
    for (size_t i = 0; i < n_entries; i++) {
      if (strcmp(entries[i].rel, src_part) == 0) {
        found = &entries[i];
        break;
      }
    }
    if (!found) {
      ui_err("manifest line %zu: unknown or unsafe source '%s'", lineno,
             src_part);
      rc = RICE_ERR_SOURCE;
      break;
    }

    char *resolved_dst = NULL;
    rc = resolve_manifest_dst(dst_part, path_basename(found->rel), home_norm,
                              cwd_norm, lineno, &resolved_dst);
    if (rc != RICE_OK)
      break;

    if (n_plan == cap_plan) {
      size_t ncap = (cap_plan == 0) ? 16 : (cap_plan * 2);
      struct edit_plan_item *tmp = realloc(plan, ncap * sizeof(*tmp));
      if (!tmp) {
        free(resolved_dst);
        rc = RICE_ERR_GENERAL;
        break;
      }
      plan = tmp;
      cap_plan = ncap;
    }
    plan[n_plan].rel = rice_strdup(found->rel);
    plan[n_plan].staged = rice_strdup(found->staged);
    plan[n_plan].dst = resolved_dst;
    if (!plan[n_plan].rel || !plan[n_plan].staged) {
      free(plan[n_plan].rel);
      free(plan[n_plan].staged);
      free(plan[n_plan].dst);
      rc = RICE_ERR_GENERAL;
      break;
    }
    n_plan++;
  }

  free(line);
  fclose(mf);
  free(home_norm);
  free(cwd_norm);
  free_edit_entries(entries, n_entries);

  if (rc == RICE_OK && n_plan == 0) {
    ui_info("No files selected; installation cancelled.");
    rc = RICE_ERR_CANCEL;
  }

  if (rc == RICE_OK) {
    ui_info("Planned installation (%zu file(s)):", n_plan);
    for (size_t i = 0; i < n_plan; i++)
      printf("  %s -> %s\n", plan[i].rel, plan[i].dst);
    if (!ui_confirm("Proceed with installation?"))
      rc = RICE_ERR_CANCEL;
  }

  if (rc == RICE_OK) {
    for (size_t i = 0; i < n_plan; i++) {
      if (stage_copy_atomic(plan[i].staged, plan[i].dst) != 0) {
        ui_err("failed to install '%s'", plan[i].dst);
        rc = RICE_ERR_FS;
        break;
      }
    }
    if (rc == RICE_OK)
      ui_ok("Installed %zu file(s)", n_plan);
  }

  free_edit_plan(plan, n_plan);
  return rc;
}

static int install_fetched_repo(const char *repo_dir,
                                const struct parsed_source *src,
                                const char *dest_arg, int batch_stdin,
                                int edit_mode, const char *tmpdir) {
  if (!edit_mode)
    return install_git_repo(repo_dir, src, dest_arg, batch_stdin);

  char *root_norm = path_normalize(repo_dir);
  if (!root_norm)
    return RICE_ERR_FS;
  int rc = sanitize_clone(repo_dir, root_norm, repo_dir);
  free(root_norm);
  if (rc == RICE_OK)
    rc = install_edit_root(repo_dir, 0, src, tmpdir);
  return rc;
}

static int dir_has_entries(const char *dir) {
  DIR *d = opendir(dir);
  if (!d)
    return 0;
  struct dirent *ent;
  int has = 0;
  while ((ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
      has = 1;
      break;
    }
  }
  closedir(d);
  return has;
}

static int install_extracted_archive(const char *archive_path,
                                     const struct parsed_source *src,
                                     const char *dest_arg, int batch_stdin,
                                     int edit_mode, const char *tmpdir) {
  char *extract_dir = path_join(tmpdir, "extract");
  if (!extract_dir || mkdir_p(extract_dir) != 0) {
    free(extract_dir);
    return RICE_ERR_FS;
  }
  int rc = archive_validate_and_extract(archive_path, extract_dir);
  if (rc == RICE_OK && dir_has_entries(extract_dir))
    rc = edit_mode ? install_edit_root(extract_dir, 0, src, tmpdir)
                   : install_dir_summary(extract_dir, src, dest_arg,
                                         batch_stdin);
  free(extract_dir);
  return rc;
}

static int install_one(const char *source_arg, const char *dest_arg,
                       int batch_stdin, int edit_mode) {
  if (!edit_mode && !dest_arg && source_arg && source_arg[0] != '\0' &&
      strchr(source_arg, '/') == NULL &&
      strncmp(source_arg, "http://", 7) != 0 &&
      strncmp(source_arg, "https://", 8) != 0 && !file_exists(source_arg)) {
    return repo_install_package(source_arg);
  }

  struct parsed_source src;
  int rc = parse_install_source(source_arg, &src);
  if (rc != RICE_OK)
    return rc;

  char *tmpdir = make_private_tmpdir("rice-install");
  if (!tmpdir) {
    free_source(&src);
    return RICE_ERR_FS;
  }

  if (src.kind == SRC_LOCAL_FILE) {
    rc = edit_mode ? install_edit_root(src.local_path, 1, &src, tmpdir)
                   : install_single_file(src.local_path, dest_arg, batch_stdin);
  } else if (src.kind == SRC_LOCAL_DIR) {
    rc = edit_mode
             ? install_edit_root(src.local_path, 0, &src, tmpdir)
             : install_dir_summary(src.local_path, &src, dest_arg, batch_stdin);
  } else if (src.kind == SRC_LOCAL_ARCHIVE) {
    rc = install_extracted_archive(src.local_path, &src, dest_arg, batch_stdin,
                                   edit_mode, tmpdir);
  } else if (src.kind == SRC_DIRECT_URL) {
    const char *bname = path_basename(src.direct_url);
    if (!bname || bname[0] == '\0')
      bname = "download";
    char *dl_path = path_join(tmpdir, bname);
    if (!dl_path) {
      rc = RICE_ERR_GENERAL;
    } else {
      rc = download_file(src.direct_url, dl_path);
      if (rc == RICE_OK) {
        if (archive_type_from_name(dl_path) != ARCHIVE_NONE) {
          rc = install_extracted_archive(dl_path, &src, dest_arg, batch_stdin,
                                         edit_mode, tmpdir);
        } else {
          rc = edit_mode ? install_edit_root(dl_path, 1, &src, tmpdir)
                         : install_single_file(dl_path, dest_arg, batch_stdin);
        }
      }
      free(dl_path);
    }
  } else if (src.kind == SRC_GIT_REPO) {
    /* Fast path 1: single file via raw URL */
    if (src.raw_url && src.subpath) {
      const char *bname = path_basename(src.subpath);
      char *dl_path = path_join(tmpdir, (bname && bname[0]) ? bname : "download");
      ui_set_err_quiet(1);
      int dl_rc = dl_path ? download_file(src.raw_url, dl_path) : RICE_ERR_GENERAL;
      ui_set_err_quiet(0);
      if (dl_rc == RICE_OK) {
        rc = edit_mode ? install_edit_root(dl_path, 1, &src, tmpdir)
                       : install_single_file(dl_path, dest_arg, batch_stdin);
        free(dl_path);
        goto cleanup;
      }
      free(dl_path);
    }

    /* Fast path 2: entire repository via tarball */
    if (src.archive_url && !src.subpath) {
      char *dl_path = path_join(tmpdir, "repo.tar.gz");
      char *extract_dir = path_join(tmpdir, "extract");
      ui_set_err_quiet(1);
      int dl_rc = (dl_path && extract_dir &&
                   download_file(src.archive_url, dl_path) == RICE_OK &&
                   mkdir_p(extract_dir) == 0 &&
                   archive_validate_and_extract(dl_path, extract_dir) == RICE_OK)
                      ? RICE_OK
                      : RICE_ERR_SOURCE;
      ui_set_err_quiet(0);
      if (dl_rc == RICE_OK) {
        char *top = find_single_subdir(extract_dir);
        rc = install_fetched_repo(top ? top : extract_dir, &src, dest_arg,
                                  batch_stdin, edit_mode, tmpdir);
        free(top);
        free(extract_dir);
        free(dl_path);
        goto cleanup;
      }
      free(extract_dir);
      free(dl_path);
    }

    /* Fallback (or subdirectory sparse checkout): shallow git clone */
    if (!tool_exists("git")) {
      ui_err("'git' is required");
      rc = RICE_ERR_DEP;
      goto cleanup;
    }
    char *repo_dir = path_join(tmpdir, "repo");
    if (!repo_dir) {
      rc = RICE_ERR_GENERAL;
      goto cleanup;
    }

    if (src.subpath) {
      char *cl_args[12];
      int k = 0;
      cl_args[k++] = "git";
      cl_args[k++] = "clone";
      cl_args[k++] = "--depth";
      cl_args[k++] = "1";
      cl_args[k++] = "--filter=blob:none";
      cl_args[k++] = "--sparse";
      if (src.branch) {
        cl_args[k++] = "--branch";
        cl_args[k++] = src.branch;
      }
      cl_args[k++] = src.clone_url;
      cl_args[k++] = repo_dir;
      cl_args[k] = NULL;

      if (run_git_quiet_step(cl_args, "Fetching", src.clone_url) != 0) {
        rc = RICE_ERR_SOURCE;
      } else {
        char *sp_args[] = {"git", "-C",        repo_dir,    "sparse-checkout",
                           "set", "--no-cone", src.subpath, NULL};
        if (run_git_quiet_step(sp_args, "Checking out", src.subpath) != 0)
          rc = RICE_ERR_SOURCE;
      }
    } else {
      char *cl_args[10];
      int k = 0;
      cl_args[k++] = "git";
      cl_args[k++] = "clone";
      cl_args[k++] = "--depth";
      cl_args[k++] = "1";
      if (src.branch) {
        cl_args[k++] = "--branch";
        cl_args[k++] = src.branch;
      }
      cl_args[k++] = src.clone_url;
      cl_args[k++] = repo_dir;
      cl_args[k] = NULL;

      if (run_git_quiet_step(cl_args, "Fetching", src.clone_url) != 0)
        rc = RICE_ERR_SOURCE;
    }

    if (rc == RICE_OK && !src.subpath) {
      rc = install_fetched_repo(repo_dir, &src, dest_arg, batch_stdin,
                                edit_mode, tmpdir);
    } else if (rc == RICE_OK) {
      char *target = path_join(repo_dir, src.subpath);
      if (!target || !file_exists(target)) {
        ui_err("subpath '%s' not found in repository", src.subpath);
        rc = RICE_ERR_SOURCE;
      } else {
        struct stat st;
        if (lstat(target, &st) != 0) {
          rc = RICE_ERR_FS;
        } else if (S_ISLNK(st.st_mode)) {
          ui_err("refusing to install symlink '%s' from repository",
                 src.subpath);
          rc = RICE_ERR_SOURCE;
        } else if (S_ISDIR(st.st_mode)) {
          rc = edit_mode
                   ? install_edit_root(target, 0, &src, tmpdir)
                   : install_dir_summary(target, &src, dest_arg, batch_stdin);
        } else {
          rc = edit_mode ? install_edit_root(target, 1, &src, tmpdir)
                         : install_single_file(target, dest_arg, batch_stdin);
        }
      }
      free(target);
    }
    free(repo_dir);
  }

cleanup:
  rm_rf(tmpdir);
  free(tmpdir);
  free_source(&src);
  return rc;
}

void print_install_help(void) {
  const char *h = ui_color(stdout, UI_CLR_HEAD);
  const char *d = ui_color(stdout, UI_CLR_DIM);
  const char *r = ui_color(stdout, UI_CLR_RESET);

  printf(
      "%sUsage:%s\n"
      "  rice install <source> [destination]\n"
      "  rice install -e <source>\n"
      "  rice install                          %s(read sources from "
      "stdin)%s\n\n"
      "%sAlias:%s\n"
      "  rice i\n\n"
      "%sOptions:%s\n"
      "  -e, --edit    Edit installation manifest before installing\n"
      "  -h, --help    Show this help message\n\n"
      "%sSources:%s\n"
      "  <name>                                File or directory name in "
      "~/.rice HEAD\n"
      "  owner/repo[/path]                     GitHub shorthand\n"
      "  https://github.com/...                Repo, tree, blob, or raw URL\n"
      "  https://gitlab.com/...                Repo, tree, blob, or raw URL\n"
      "  https://codeberg.org/...              Repo, src, or raw URL\n"
      "  https://...                           Direct file or archive URL\n"
      "  <local-path>                          File, directory, or archive "
      "(.tar.*, .zip)\n\n"
      "%sExamples:%s\n"
      "  rice i https://github.com/user/repo/tree/main/browser\n"
      "      Install into ./browser/\n"
      "  rice i https://github.com/user/repo/tree/main/browser .\n"
      "      Install contents directly into the current directory\n"
      "  rice i user/dotfiles/nvim ~/.config/nvim\n"
      "      Install a repo subdirectory into ~/.config/nvim\n"
      "  rice i -e https://example.com/fonts.zip\n"
      "      Select and redirect files interactively before installing\n",
      h, r, d, r, h, r, h, r, h, r, h, r);
}

int cmd_install(int argc, char **argv) {
  int edit_mode = 0;
  const char *pos[2] = {NULL, NULL};
  int npos = 0;

  for (int i = 0; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      print_install_help();
      return RICE_OK;
    } else if (strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--edit") == 0) {
      edit_mode = 1;
    } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
      ui_err("unknown option '%s'", argv[i]);
      return RICE_ERR_ARGS;
    } else {
      if (npos >= 2)
        return ui_err_usage("rice install [-e|--edit] <source> [destination]");
      pos[npos++] = argv[i];
    }
  }

  if (edit_mode) {
    if (npos != 1)
      return ui_err_usage("rice install -e <source>");
    return install_one(pos[0], NULL, 0, 1);
  }

  if (npos == 1 || npos == 2)
    return install_one(pos[0], (npos == 2) ? pos[1] : NULL, 0, 0);

  if (npos == 0) {
    char line[2048];
    while (fgets(line, sizeof(line), stdin)) {
      line[strcspn(line, "\r\n")] = '\0';
      char *p = line;
      while (*p == ' ' || *p == '\t')
        p++;
      if (*p == '\0' || *p == '#')
        continue;

      char *src = p;
      while (*p && *p != ' ' && *p != '\t')
        p++;
      char *dst = NULL;
      if (*p != '\0') {
        *p++ = '\0';
        while (*p == ' ' || *p == '\t')
          p++;
        if (*p != '\0')
          dst = p;
      }
      int rc = install_one(src, dst, 1, 0);
      if (rc != RICE_OK)
        return rc;
    }
    return RICE_OK;
  }

  return ui_err_usage("rice install <source> [destination]");
}
