#define _XOPEN_SOURCE 700
#include "rice.h"

#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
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

static int parent_dir_of(const char *path, char **out_dir) {
  const char *slash = strrchr(path, '/');
  if (!slash) {
    *out_dir = rice_strdup(".");
    return *out_dir ? 0 : -1;
  }
  size_t len = (size_t)(slash - path);
  if (len == 0)
    len = 1;
  *out_dir = malloc(len + 1);
  if (!*out_dir)
    return -1;
  memcpy(*out_dir, path, len);
  (*out_dir)[len] = '\0';
  return 0;
}

static int path_needs_root(const char *path) {
  if (!path || path[0] == '\0' || geteuid() == 0)
    return 0;

  char *cur = rice_strdup(path);
  if (!cur)
    return 0;
  size_t len = strlen(cur);
  while (len > 1 && cur[len - 1] == '/')
    cur[--len] = '\0';

  int needs = 0;
  for (;;) {
    struct stat st;
    if (lstat(cur, &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        needs = (access(cur, W_OK | X_OK) != 0 && errno == EACCES);
      } else {
        char *parent = NULL;
        if (parent_dir_of(cur, &parent) == 0) {
          needs = (access(parent, W_OK | X_OK) != 0 && errno == EACCES);
          free(parent);
        }
      }
      break;
    }
    if (errno == EACCES) {
      needs = 1;
      break;
    }
    if (errno != ENOENT && errno != ENOTDIR)
      break;

    if (strcmp(cur, "/") == 0) {
      needs = (access("/", W_OK | X_OK) != 0 && errno == EACCES);
      break;
    }
    char *slash = strrchr(cur, '/');
    if (!slash) {
      needs = (access(".", W_OK | X_OK) != 0 && errno == EACCES);
      break;
    }
    if (slash == cur)
      cur[1] = '\0';
    else
      *slash = '\0';
  }
  free(cur);
  return needs;
}

struct priv_ctx {
  int authed;
};

static int ensure_priv_auth(struct priv_ctx *pctx, const char *dst,
                            int *needs_priv_out) {
  int priv = path_needs_root(dst);
  if (needs_priv_out)
    *needs_priv_out = priv;
  if (!priv || pctx->authed)
    return RICE_OK;

  if (!tool_exists("sudo")) {
    ui_err("'sudo' is required to install to '%s'", dst);
    return RICE_ERR_DEP;
  }

  ui_info("Administrator privileges required for '%s'", dst);
  if (run_process((char *[]){"sudo", "-v", NULL}) != 0) {
    ui_err("authentication failed; installation cancelled");
    return RICE_ERR_CANCEL;
  }
  pctx->authed = 1;
  return RICE_OK;
}

static int priv_mkdir_p(const char *dir, int priv) {
  if (!priv)
    return mkdir_p(dir);
  char *err_out = NULL;
  char *argv[] = {"sudo", "mkdir", "-p", "--", (char *)dir, NULL};
  int rc = run_process_io(argv, NULL, &err_out);
  if (rc != 0)
    ui_diag(err_out);
  free(err_out);
  return rc == 0 ? 0 : -1;
}

static int priv_stage_copy_atomic(const char *src, const char *dst, int priv) {
  if (!priv)
    return stage_copy_atomic(src, dst);

  char *parent = NULL;
  if (parent_dir_of(dst, &parent) != 0)
    return -1;

  char *err_out = NULL;
  char *argv[] = {
      "sudo",
      "sh",
      "-c",
      "mkdir -p -- \"$1\" && tmp=$(mktemp \"$1/.rice-tmp-XXXXXX\") && "
      "{ cp -p -- \"$2\" \"$tmp\" && chmod a-st -- \"$tmp\" && mv -f -- \"$tmp\" \"$3\" || "
      "{ rm -f -- \"$tmp\"; exit 1; }; }",
      "rice-priv-cp",
      parent,
      (char *)src,
      (char *)dst,
      NULL};
  int rc = run_process_io(argv, NULL, &err_out);
  if (rc != 0)
    ui_diag(err_out);
  free(err_out);
  free(parent);
  return rc == 0 ? 0 : -1;
}

static int priv_backup_file(const char *dst, char **bak_out, int priv) {
  *bak_out = NULL;
  struct stat st;
  if (lstat(dst, &st) != 0)
    return (errno == ENOENT) ? 0 : -1;

  char *parent = NULL;
  if (parent_dir_of(dst, &parent) != 0)
    return -1;

  if (!priv) {
    size_t blen = strlen(parent) + strlen("/.rice-bak-XXXXXX") + 1;
    char *bak = malloc(blen);
    if (!bak) {
      free(parent);
      return -1;
    }
    snprintf(bak, blen, "%s/.rice-bak-XXXXXX", parent);
    free(parent);
    int fd = mkstemp(bak);
    if (fd < 0) {
      free(bak);
      return -1;
    }
    close(fd);
    /* rename() refuses to replace the placeholder with a directory, so
     * reserve a unique name first and remove the placeholder. */
    if (unlink(bak) != 0 || rename(dst, bak) != 0) {
      free(bak);
      return -1;
    }
    *bak_out = bak;
    return 0;
  }

  char *out = NULL;
  char *err_out = NULL;
  char *argv[] = {
      "sudo",
      "sh",
      "-c",
      "if [ -e \"$2\" ] || [ -L \"$2\" ]; then "
      "bak=$(mktemp \"$1/.rice-bak-XXXXXX\") && rm -f -- \"$bak\" && "
      "mv -f -- \"$2\" \"$bak\" && printf '%s' \"$bak\"; fi",
      "rice-priv-bak",
      parent,
      (char *)dst,
      NULL};
  int rc = run_process_io(argv, &out, &err_out);
  free(parent);
  if (rc != 0) {
    ui_diag(err_out);
    free(err_out);
    free(out);
    return -1;
  }
  free(err_out);
  if (out && out[0] != '\0')
    *bak_out = out;
  else
    free(out);
  return 0;
}

static void priv_remove_path(const char *path, int priv) {
  if (!path)
    return;
  if (!priv) {
    rm_rf(path);
    return;
  }
  char *argv[] = {"sudo", "rm", "-rf", "--", (char *)path, NULL};
  run_process_io(argv, NULL, NULL);
}

static void priv_restore_backup(const char *bak, const char *dst, int priv) {
  if (!bak)
    return;
  if (!priv) {
    rename(bak, dst);
    return;
  }
  char *argv[] = {"sudo", "mv", "-f", "--", (char *)bak, (char *)dst, NULL};
  run_process_io(argv, NULL, NULL);
}

struct tx_item {
  char *dst;
  char *bak;
  int priv;
};

struct tx_log {
  struct tx_item *items;
  size_t n;
  size_t cap;
};

static int tx_grow(struct tx_log *tx) {
  if (tx->n < tx->cap)
    return RICE_OK;
  size_t ncap = tx->cap ? tx->cap * 2 : 16;
  struct tx_item *grown = realloc(tx->items, ncap * sizeof(*grown));
  if (!grown)
    return RICE_ERR_GENERAL;
  tx->items = grown;
  tx->cap = ncap;
  return RICE_OK;
}

/* Move an existing destination aside so it can be replaced by a different
 * kind of entry (for example, a file replaced by a directory). */
static int tx_backup_path(struct tx_log *tx, const char *dst, int priv) {
  int rc = tx_grow(tx);
  if (rc != RICE_OK)
    return rc;

  char *bak = NULL;
  if (priv_backup_file(dst, &bak, priv) != 0)
    return RICE_ERR_FS;

  tx->items[tx->n].dst = rice_strdup(dst);
  tx->items[tx->n].bak = bak;
  tx->items[tx->n].priv = priv;
  if (!tx->items[tx->n].dst) {
    if (bak) {
      priv_restore_backup(bak, dst, priv);
      free(bak);
    }
    return RICE_ERR_GENERAL;
  }
  tx->n++;
  return RICE_OK;
}

static int tx_backup_and_copy(struct tx_log *tx, const char *src,
                              const char *dst, int priv) {
  int rc = tx_grow(tx);
  if (rc != RICE_OK)
    return rc;

  char *bak = NULL;
  if (priv_backup_file(dst, &bak, priv) != 0)
    return RICE_ERR_FS;

  if (priv_stage_copy_atomic(src, dst, priv) != 0) {
    if (bak) {
      priv_restore_backup(bak, dst, priv);
      free(bak);
    }
    return RICE_ERR_FS;
  }

  tx->items[tx->n].dst = rice_strdup(dst);
  tx->items[tx->n].bak = bak;
  tx->items[tx->n].priv = priv;
  if (!tx->items[tx->n].dst) {
    priv_remove_path(dst, priv);
    if (bak) {
      priv_restore_backup(bak, dst, priv);
      free(bak);
    }
    return RICE_ERR_GENERAL;
  }
  tx->n++;
  return RICE_OK;
}

static void tx_rollback(struct tx_log *tx) {
  for (size_t i = tx->n; i > 0; i--) {
    struct tx_item *it = &tx->items[i - 1];
    priv_remove_path(it->dst, it->priv);
    if (it->bak) {
      priv_restore_backup(it->bak, it->dst, it->priv);
      free(it->bak);
    }
    free(it->dst);
  }
  free(tx->items);
  memset(tx, 0, sizeof(*tx));
}

static void tx_commit(struct tx_log *tx) {
  for (size_t i = 0; i < tx->n; i++) {
    if (tx->items[i].bak) {
      priv_remove_path(tx->items[i].bak, tx->items[i].priv);
      free(tx->items[i].bak);
    }
    free(tx->items[i].dst);
  }
  free(tx->items);
  memset(tx, 0, sizeof(*tx));
}

static int confirm_overwrite(const char *dst, int is_dir, int batch_stdin) {
  char prompt[512];
  size_t len = dst ? strlen(dst) : 0;
  const char *slash = (is_dir && len > 0 && dst[len - 1] != '/') ? "/" : "";
  snprintf(prompt, sizeof(prompt), "Overwrite '%s%s'?", dst, slash);
  if (batch_stdin) {
    int ans = ui_confirm_tty(prompt);
    if (ans < 0)
      return RICE_ERR_GENERAL;
    return ans ? RICE_OK : RICE_ERR_CANCEL;
  }
  return ui_confirm(prompt) ? RICE_OK : RICE_ERR_CANCEL;
}

static int install_single_file(const char *src_file, const char *dst_arg,
                               const char *dst_name, int batch_stdin) {
  char *norm_dst = path_normalize(dst_arg ? dst_arg : ".");
  if (!norm_dst)
    return RICE_ERR_FS;

  struct stat st;
  char *final_dst = NULL;
  if (lstat(norm_dst, &st) == 0 && S_ISDIR(st.st_mode)) {
    final_dst = path_join(norm_dst, dst_name ? dst_name : path_basename(src_file));
    free(norm_dst);
  } else {
    final_dst = norm_dst;
  }
  if (!final_dst)
    return RICE_ERR_GENERAL;

  if (file_exists(final_dst)) {
    int crc = confirm_overwrite(final_dst, 0, batch_stdin);
    if (crc != RICE_OK) {
      free(final_dst);
      return crc;
    }
  }

  struct priv_ctx pctx = {0};
  int priv = 0;
  int rc = ensure_priv_auth(&pctx, final_dst, &priv);
  if (rc == RICE_OK) {
    struct tx_log tx = {0};
    rc = tx_backup_and_copy(&tx, src_file, final_dst, priv);
    if (rc == RICE_OK) {
      tx_commit(&tx);
      ui_ok("Installed %s", final_dst);
    } else {
      tx_rollback(&tx);
    }
  }
  free(final_dst);
  return rc;
}

static int dir_has_conflict(const char *src_dir, const char *dst_dir) {
  struct stat dst_st;
  if (lstat(dst_dir, &dst_st) != 0)
    return 0;
  if (S_ISLNK(dst_st.st_mode))
    return 1;
  if (!S_ISDIR(dst_st.st_mode))
    return 1;

  DIR *d = opendir(src_dir);
  if (!d)
    return 0;

  int conflict = 0;
  struct dirent *ent;
  while (!conflict && (ent = readdir(d)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0 ||
        strcmp(ent->d_name, ".git") == 0)
      continue;

    char *src_child = path_join(src_dir, ent->d_name);
    char *dst_child = path_join(dst_dir, ent->d_name);
    if (!src_child || !dst_child) {
      free(src_child);
      free(dst_child);
      break;
    }

    struct stat st;
    if (lstat(src_child, &st) == 0 && !S_ISLNK(st.st_mode)) {
      if (S_ISDIR(st.st_mode)) {
        struct stat child_dst_st;
        if (stat(dst_child, &child_dst_st) == 0) {
          if (S_ISDIR(child_dst_st.st_mode))
            conflict = dir_has_conflict(src_child, dst_child);
          else
            conflict = 1;
        } else if (lstat(dst_child, &child_dst_st) == 0) {
          conflict = 1;
        }
      } else if (S_ISREG(st.st_mode)) {
        if (file_exists(dst_child))
          conflict = 1;
      }
    }

    free(src_child);
    free(dst_child);
  }

  closedir(d);
  return conflict;
}

static int install_dir_recursive(const char *src_dir, const char *dst_dir,
                                 struct priv_ctx *pctx, struct tx_log *tx,
                                 size_t *count) {
  DIR *d = opendir(src_dir);
  if (!d)
    return RICE_ERR_FS;

  int dir_priv = 0;
  int rc = ensure_priv_auth(pctx, dst_dir, &dir_priv);
  if (rc == RICE_OK) {
    struct stat dst_st;
    if (lstat(dst_dir, &dst_st) == 0) {
      int is_dir = !S_ISLNK(dst_st.st_mode) && S_ISDIR(dst_st.st_mode);
      if (!is_dir)
        rc = tx_backup_path(tx, dst_dir, dir_priv);
    }
  }
  if (rc == RICE_OK && priv_mkdir_p(dst_dir, dir_priv) != 0)
    rc = RICE_ERR_FS;
  if (rc != RICE_OK) {
    closedir(d);
    return rc;
  }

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
      char target[PATH_MAX];
      ssize_t n = readlink(src_child, target, sizeof(target) - 1);
      if (n < 0) {
        rc = RICE_ERR_FS;
      } else {
        target[n] = '\0';
        if (target[0] == '/') {
          ui_warn("skipping absolute symlink '%s'", src_child);
        } else {
          char *link_dst = path_join(dst_dir, ent->d_name);
          char *joined = link_dst ? path_join(dst_dir, target) : NULL;
          char *norm_target = joined ? path_normalize(joined) : NULL;
          if (!link_dst || !norm_target || !path_is_within(norm_target, dst_dir)) {
            ui_warn("skipping symlink '%s' outside destination", src_child);
          } else {
            int lpriv = 0;
            rc = ensure_priv_auth(pctx, link_dst, &lpriv);
            if (rc == RICE_OK)
              rc = tx_backup_path(tx, link_dst, lpriv);
            if (rc == RICE_OK) {
              if (lpriv) {
                char *ln_argv[] = {"sudo", "ln", "-s", "--", target, link_dst, NULL};
                if (run_process_io(ln_argv, NULL, NULL) != 0)
                  rc = RICE_ERR_FS;
              } else if (symlink(target, link_dst) != 0) {
                rc = RICE_ERR_FS;
              }
            }
            if (rc == RICE_OK) {
              (*count)++;
              /* record created symlink for rollback */
              if (tx->n == tx->cap) {
                size_t ncap = tx->cap ? tx->cap * 2 : 16;
                struct tx_item *g = realloc(tx->items, ncap * sizeof(*g));
                if (!g) rc = RICE_ERR_GENERAL;
                else { tx->items = g; tx->cap = ncap; }
              }
              if (rc == RICE_OK) {
                tx->items[tx->n].dst = rice_strdup(link_dst);
                tx->items[tx->n].bak = NULL;
                tx->items[tx->n].priv = lpriv;
                if (!tx->items[tx->n].dst) rc = RICE_ERR_GENERAL;
                else tx->n++;
              }
            }
          }
          free(joined);
          free(norm_target);
          free(link_dst);
        }
      }
    } else if (S_ISDIR(st.st_mode)) {
      rc = install_dir_recursive(src_child, dst_child, pctx, tx, count);
    } else if (S_ISREG(st.st_mode)) {
      int file_priv = 0;
      rc = ensure_priv_auth(pctx, dst_child, &file_priv);
      if (rc == RICE_OK) {
        rc = tx_backup_and_copy(tx, src_child, dst_child, file_priv);
        if (rc == RICE_OK)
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
  } else {
    enum archive_type at = ARCHIVE_NONE;
    const char *raw = NULL;
    if (src->kind == SRC_DIRECT_URL && src->direct_url) {
      raw = src->direct_url;
      at = archive_type_from_name(raw);
    } else if (src->kind == SRC_LOCAL_ARCHIVE && src->local_path) {
      raw = src->local_path;
      at = archive_type_from_name(raw);
    }
    if (at != ARCHIVE_NONE && raw) {
      const char *b = path_basename(raw);
      if (b && b[0] != '\0') {
        char *name = rice_strdup(b);
        if (name) {
          size_t len = strlen(name);
          size_t ext_len = 4;
          if (at == ARCHIVE_TAR_ZST)
            ext_len = 8;
          else if (at == ARCHIVE_TAR_XZ ||
                   (at == ARCHIVE_TAR_GZ && len > 7 &&
                    strcmp(name + len - 7, ".tar.gz") == 0))
            ext_len = 7;
          if (len > ext_len)
            name[len - ext_len] = '\0';
          char *res =
              (name[0] != '\0') ? path_normalize(name) : path_normalize(".");
          free(name);
          return res;
        }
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

  if (dir_has_conflict(src_dir, dst)) {
    int crc = confirm_overwrite(dst, 1, batch_stdin);
    if (crc != RICE_OK) {
      free(dst);
      return crc;
    }
  }

  struct priv_ctx pctx = {0};
  struct tx_log tx = {0};
  size_t count = 0;
  int rc = install_dir_recursive(src_dir, dst, &pctx, &tx, &count);
  if (rc == RICE_OK) {
    tx_commit(&tx);
    ui_ok("Installed %zu file(s) to %s", count, dst);
  } else {
    tx_rollback(&tx);
  }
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
  char *root_norm = path_normalize(clone_dir);
  if (!root_norm)
    return RICE_ERR_FS;

  int rc = sanitize_clone(clone_dir, root_norm, clone_dir);
  free(root_norm);
  if (rc != RICE_OK)
    return rc;

  return install_dir_summary(clone_dir, src, dest_arg, batch_stdin);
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
              "# Remove lines to skip files.'$' = original filename\n\n");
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
    struct priv_ctx pctx = {0};
    int *plan_priv = calloc(n_plan, sizeof(*plan_priv));
    if (!plan_priv) {
      rc = RICE_ERR_GENERAL;
    } else {
      for (size_t i = 0; i < n_plan && rc == RICE_OK; i++)
        rc = ensure_priv_auth(&pctx, plan[i].dst, &plan_priv[i]);

      if (rc == RICE_OK) {
        struct tx_log tx = {0};
        for (size_t i = 0; i < n_plan; i++) {
          rc = tx_backup_and_copy(&tx, plan[i].staged, plan[i].dst, plan_priv[i]);
          if (rc != RICE_OK) {
            ui_err("failed to install '%s'", plan[i].dst);
            break;
          }
        }
        if (rc == RICE_OK) {
          tx_commit(&tx);
          ui_ok("Installed %zu file(s)", n_plan);
        } else {
          tx_rollback(&tx);
        }
      }
      free(plan_priv);
    }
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

static char g_active_dl_tmp[256];

static void dl_signal_cleanup(int sig)
{
  if (g_active_dl_tmp[0] != '\0') {
    unlink(g_active_dl_tmp);
    g_active_dl_tmp[0] = '\0';
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

static void cache_dir_path(char *out, size_t cap)
{
  const char *xdg = getenv("XDG_CACHE_HOME");
  if (xdg && xdg[0] == '/')
    snprintf(out, cap, "%s/rice", xdg);
  else {
    const char *home = getenv("HOME");
    if (home && home[0] != '\0')
      snprintf(out, cap, "%s/.cache/rice", home);
    else
      snprintf(out, cap, "/tmp/rice-%lu", (unsigned long)getuid());
  }
}

static uint64_t fnv1a_64(const char *s, uint64_t seed)
{
  uint64_t h = seed;
  for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
    h ^= *p;
    h *= 1099511628211ULL;
  }
  return h;
}

static char *cache_path_for_url(const char *cdir, const char *url, const char *hint_name)
{
  const char *base = (hint_name && hint_name[0]) ? hint_name : path_basename(url);
  if (!base || base[0] == '\0')
    base = "download";

  char clean[65];
  size_t k = 0;
  for (size_t i = 0; base[i] != '\0' && k + 1 < sizeof(clean); i++) {
    unsigned char c = (unsigned char)base[i];
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
      clean[k++] = (char)c;
    else
      clean[k++] = '_';
  }
  clean[k] = '\0';

  uint64_t h1 = fnv1a_64(url, 14695981039346656037ULL);
  uint64_t h2 = fnv1a_64(url, 1099511628211ULL ^ strlen(url));

  size_t cap = strlen(cdir) + 1 + 5 + 32 + 1 + k + 1;
  char *out = malloc(cap);
  if (!out)
    return NULL;
  snprintf(out, cap, "%s/rice-%016llx%016llx-%s", cdir,
           (unsigned long long)h1, (unsigned long long)h2, clean);
  return out;
}

static int ensure_cache_dir(const char *cdir)
{
  if (mkdir_p(cdir) != 0)
    return -1;
  if (chmod(cdir, 0700) != 0)
    return -1;
  struct stat st;
  if (lstat(cdir, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != getuid())
    return -1;
  return 0;
}

static int is_valid_cached_file(const char *path)
{
  struct stat st;
  return path && lstat(path, &st) == 0 && S_ISREG(st.st_mode) &&
         st.st_size > 0 && access(path, R_OK) == 0;
}

static int download_cached(const char *url, const char *hint_name,
                           char **cache_out, int *hit_out)
{
  if (cache_out)
    *cache_out = NULL;
  if (hit_out)
    *hit_out = 0;

  char cdir[64];
  cache_dir_path(cdir, sizeof(cdir));
  if (!url || ensure_cache_dir(cdir) != 0)
    return RICE_ERR_FS;

  char *cache_path = cache_path_for_url(cdir, url, hint_name);
  if (!cache_path)
    return RICE_ERR_GENERAL;

  if (is_valid_cached_file(cache_path)) {
    if (hit_out)
      *hit_out = 1;
    *cache_out = cache_path;
    return RICE_OK;
  }

  char tmp_path[128];
  snprintf(tmp_path, sizeof(tmp_path), "%s/.rice-dl-XXXXXX", cdir);
  int fd = mkstemp(tmp_path);
  if (fd < 0) {
    free(cache_path);
    return RICE_ERR_FS;
  }
  close(fd);

  snprintf(g_active_dl_tmp, sizeof(g_active_dl_tmp), "%s", tmp_path);
  struct sigaction sa, old_int, old_term;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = dl_signal_cleanup;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, &old_int);
  sigaction(SIGTERM, &sa, &old_term);

  int rc = download_file(url, tmp_path);

  sigaction(SIGINT, &old_int, NULL);
  sigaction(SIGTERM, &old_term, NULL);
  g_active_dl_tmp[0] = '\0';

  if (rc != RICE_OK || !is_valid_cached_file(tmp_path)) {
    unlink(tmp_path);
    free(cache_path);
    return (rc != RICE_OK) ? rc : RICE_ERR_SOURCE;
  }

  if (rename(tmp_path, cache_path) != 0) {
    unlink(tmp_path);
    free(cache_path);
    return RICE_ERR_FS;
  }

  *cache_out = cache_path;
  return RICE_OK;
}

static int extract_cached_archive(const char *url, const char *hint_name,
                                  const char *extract_dir,
                                  char **cached_file_out, int cache_hit) {
  if (archive_validate_and_extract(*cached_file_out, extract_dir) == RICE_OK)
    return RICE_OK;

  unlink(*cached_file_out);
  free(*cached_file_out);
  *cached_file_out = NULL;
  if (!cache_hit)
    return RICE_ERR_SOURCE;

  int dl_rc = download_cached(url, hint_name, cached_file_out, NULL);
  if (dl_rc != RICE_OK)
    return dl_rc;

  rm_rf(extract_dir);
  if (mkdir_p(extract_dir) != 0 ||
      archive_validate_and_extract(*cached_file_out, extract_dir) != RICE_OK) {
    unlink(*cached_file_out);
    free(*cached_file_out);
    *cached_file_out = NULL;
    return RICE_ERR_SOURCE;
  }
  return RICE_OK;
}

static int install_one(const char *source_arg, const char *dest_arg,
                       int batch_stdin, int edit_mode) {
  if (!edit_mode && !dest_arg && source_arg && source_arg[0] != '\0' &&
      strchr(source_arg, '/') == NULL &&
      strncmp(source_arg, "http://", 7) != 0 &&
      strncmp(source_arg, "https://", 8) != 0 && !file_exists(source_arg)) {
    return repo_install_package(source_arg, NULL, NULL);
  }

  struct parsed_source src;
  int rc = parse_install_source(source_arg, &src);
  if (rc != RICE_OK)
    return rc;

  char *cached_file = NULL;
  char *tmpdir = make_private_tmpdir("rice-install");
  if (!tmpdir) {
    free_source(&src);
    return RICE_ERR_FS;
  }

  if (src.kind == SRC_LOCAL_FILE) {
    rc = edit_mode ? install_edit_root(src.local_path, 1, &src, tmpdir)
                   : install_single_file(src.local_path, dest_arg, NULL, batch_stdin);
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
    int cache_hit = 0;
    rc = download_cached(src.direct_url, bname, &cached_file, &cache_hit);
    if (rc == RICE_OK) {
      if (archive_type_from_name(cached_file) != ARCHIVE_NONE) {
        char *extract_dir = path_join(tmpdir, "extract");
        if (!extract_dir || mkdir_p(extract_dir) != 0) {
          free(extract_dir);
          rc = RICE_ERR_FS;
        } else {
          rc = extract_cached_archive(src.direct_url, bname, extract_dir,
                                      &cached_file, cache_hit);
          if (rc == RICE_OK && dir_has_entries(extract_dir)) {
            rc = edit_mode ? install_edit_root(extract_dir, 0, &src, tmpdir)
                           : install_dir_summary(extract_dir, &src, dest_arg, batch_stdin);
          }
          free(extract_dir);
        }
      } else {
        rc = edit_mode ? install_edit_root(cached_file, 1, &src, tmpdir)
                       : install_single_file(cached_file, dest_arg, bname, batch_stdin);
      }
    }
  } else if (src.kind == SRC_GIT_REPO) {
    /* Fast path 1: single file via raw URL */
    if (src.raw_url && src.subpath) {
      const char *bname = path_basename(src.subpath);
      ui_set_err_quiet(1);
      int dl_rc = download_cached(src.raw_url, (bname && bname[0]) ? bname : "download",
                                  &cached_file, NULL);
      ui_set_err_quiet(0);
      if (dl_rc == RICE_OK) {
        rc = edit_mode ? install_edit_root(cached_file, 1, &src, tmpdir)
                       : install_single_file(cached_file, dest_arg,
                                             (bname && bname[0]) ? bname : NULL,
                                             batch_stdin);
        goto cleanup;
      }
    }

    /* Fast path 2: entire repository via tarball */
    if (src.archive_url && !src.subpath) {
      char *extract_dir = path_join(tmpdir, "extract");
      int cache_hit = 0;
      ui_set_err_quiet(1);
      int dl_rc = (extract_dir && mkdir_p(extract_dir) == 0 &&
                   download_cached(src.archive_url, "repo.tar.gz", &cached_file, &cache_hit) == RICE_OK)
                      ? RICE_OK
                      : RICE_ERR_SOURCE;
      if (dl_rc == RICE_OK) {
        if (extract_cached_archive(src.archive_url, "repo.tar.gz", extract_dir,
                                   &cached_file, cache_hit) != RICE_OK)
          dl_rc = RICE_ERR_SOURCE;
      }
      ui_set_err_quiet(0);
      if (dl_rc == RICE_OK) {
        char *top = find_single_subdir(extract_dir);
        rc = install_fetched_repo(top ? top : extract_dir, &src, dest_arg,
                                  batch_stdin, edit_mode, tmpdir);
        free(top);
        free(extract_dir);
        goto cleanup;
      }
      free(extract_dir);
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
      char *cl_args[13];
      int k = 0;
      cl_args[k++] = "git";
      cl_args[k++] = "clone";
      cl_args[k++] = "--depth";
      cl_args[k++] = "1";
      cl_args[k++] = "--filter=blob:none";
      cl_args[k++] = "--sparse";
      cl_args[k++] = "--no-checkout";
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
        char *co_args[] = {"git", "-C", repo_dir, "checkout", NULL};
        if (run_git_quiet_step(sp_args, "Checking out", src.subpath) != 0 ||
            run_git_quiet_step(co_args, "Checking out", src.subpath) != 0)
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
                         : install_single_file(target, dest_arg, NULL, batch_stdin);
        }
      }
      free(target);
    }
    free(repo_dir);
  }

cleanup:
  free(cached_file);
  rm_rf(tmpdir);
  free(tmpdir);
  free_source(&src);
  return rc;
}

struct batch_item {
  char *src;
  char *dst;
  int valid;
};

static int run_install_batch(void) {
  if (ui_is_tty(stdin))
    ui_info("Enter sources (one per line, Ctrl+D to install):");

  struct batch_item *items = NULL;
  size_t n_items = 0, cap_items = 0;
  char *line = NULL;
  size_t line_cap = 0;
  ssize_t nread;

  while ((nread = getline(&line, &line_cap, stdin)) >= 0) {
    while (nread > 0 && (line[nread - 1] == '\n' || line[nread - 1] == '\r'))
      line[--nread] = '\0';

    char *p = trim_ws(line);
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

    if (n_items == cap_items) {
      size_t ncap = cap_items ? cap_items * 2 : 16;
      struct batch_item *grown = realloc(items, ncap * sizeof(*grown));
      if (!grown) {
        free(line);
        for (size_t i = 0; i < n_items; i++) {
          free(items[i].src);
          free(items[i].dst);
        }
        free(items);
        return RICE_ERR_GENERAL;
      }
      items = grown;
      cap_items = ncap;
    }

    items[n_items].src = rice_strdup(src);
    items[n_items].dst = dst ? rice_strdup(dst) : NULL;
    items[n_items].valid = 1;
    if (!items[n_items].src || (dst && !items[n_items].dst)) {
      free(items[n_items].src);
      free(items[n_items].dst);
      free(line);
      for (size_t i = 0; i < n_items; i++) {
        free(items[i].src);
        free(items[i].dst);
      }
      free(items);
      return RICE_ERR_GENERAL;
    }
    n_items++;
  }
  free(line);

  if (n_items == 0) {
    free(items);
    return RICE_OK;
  }

  size_t failures = 0;
  int last_err = RICE_OK;

  ui_info("Installing %zu source(s)...", n_items);
  for (size_t i = 0; i < n_items; i++) {
    ui_info("[%zu/%zu] %s", i + 1, n_items, items[i].src);
    int irc = install_one(items[i].src, items[i].dst, 1, 0);
    if (irc != RICE_OK) {
      failures++;
      if (last_err == RICE_OK)
        last_err = irc;
    }
  }

  for (size_t i = 0; i < n_items; i++) {
    free(items[i].src);
    free(items[i].dst);
  }
  free(items);

  if (failures > 0) {
    ui_err("%zu of %zu source(s) failed", failures, n_items);
    return last_err;
  }
  ui_ok("Installed %zu source(s)", n_items);
  return RICE_OK;
}

int cmd_install(int argc, char **argv) {
  int edit_mode = 0;
  const char *ext_repo = NULL;
  const char *ext_branch = NULL;
  const char *pos[2] = {NULL, NULL};
  int npos = 0;

  for (int i = 0; i < argc; i++) {
    if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
      return ui_print_cmd_help("install");
    } else if (strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--edit") == 0) {
      edit_mode = 1;
    } else if (strcmp(argv[i], "-r") == 0 || strcmp(argv[i], "--repo") == 0) {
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
    } else if (argv[i][0] == '-' && argv[i][1] != '\0') {
      ui_err("unknown option '%s'", argv[i]);
      return RICE_ERR_ARGS;
    } else {
      if (npos >= 2)
        return ui_err_usage("rice install [-e|--edit] <source> [destination]");
      pos[npos++] = argv[i];
    }
  }

  if (ext_repo || ext_branch) {
    if (edit_mode || npos != 1)
      return ui_err_usage("rice install <config> [-r <repo>] [-b <branch>]");
    return repo_install_package(pos[0], ext_repo, ext_branch);
  }

  if (edit_mode) {
    if (npos != 1)
      return ui_err_usage("rice install -e <source>");
    return install_one(pos[0], NULL, 0, 1);
  }

  if (npos == 1 || npos == 2)
    return install_one(pos[0], (npos == 2) ? pos[1] : NULL, 0, 0);

  if (npos == 0)
    return run_install_batch();

  return ui_err_usage("rice install <source> [destination]");
}
