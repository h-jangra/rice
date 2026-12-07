#ifndef RICE_H
#define RICE_H

#include "ui.h"
#include <stddef.h>
#include <stdio.h>

#ifndef RICE_VERSION
#define RICE_VERSION "dev"
#endif

enum rice_exit_code {
    RICE_OK = 0,
    RICE_ERR_GENERAL = 1,
    RICE_ERR_ARGS = 2,
    RICE_ERR_DEP = 3,
    RICE_ERR_SOURCE = 4,
    RICE_ERR_FS = 5,
    RICE_ERR_CANCEL = 6
};

enum archive_type {
    ARCHIVE_NONE = 0,
    ARCHIVE_TAR_GZ,
    ARCHIVE_TAR_XZ,
    ARCHIVE_TAR_ZST,
    ARCHIVE_ZIP
};

/* Path and filesystem helpers (src/util.c) */
char *rice_strdup(const char *s);
const char *path_basename(const char *path);
char *get_home(void);
char *path_join(const char *a, const char *b);
char *path_normalize(const char *path);
int path_is_within(const char *path, const char *root);
int path_is_symlink(const char *path);
int file_exists(const char *path);
int mkdir_p(const char *path);
int copy_file(const char *src, const char *dst);
int stage_copy_atomic(const char *src, const char *dst);
int tool_exists(const char *name);
char *make_private_tmpdir(const char *prefix);
int rm_rf(const char *path);

/* Download and archive helpers (src/util.c) */
int download_file(const char *url, const char *dst);
enum archive_type archive_type_from_name(const char *path);
int archive_validate_and_extract(const char *archive_path, const char *dest_tmpdir);

/* Process execution helpers (src/util.c) */
int run_process(char *const argv[]);
int run_process_io(char *const argv[], char **out, char **err_out);
int run_process_capture(char *const argv[], char **out);
int run_process_spinner(char *const argv[], char **out, char **err_out,
                        const char *label, const char *target);

/* Repository commands (src/repo.c) */
int cmd_init(int argc, char **argv);
int cmd_add(int argc, char **argv);
int cmd_remove(int argc, char **argv);
int cmd_discard(int argc, char **argv);
int cmd_list(int argc, char **argv);
int cmd_status(int argc, char **argv);
int cmd_diff(int argc, char **argv);
int cmd_push(int argc, char **argv);
int cmd_pull(int argc, char **argv);
int cmd_switch(int argc, char **argv);
int cmd_branches(int argc, char **argv);
int cmd_restore(int argc, char **argv);
int cmd_doctor(int argc, char **argv);
int cmd_clean(int argc, char **argv);
int repo_install_package(const char *name, const char *ext_repo, const char *ext_branch);

/* File installer (src/install.c) */
int cmd_install(int argc, char **argv);

/* Binary installer (src/bin.c) */
int cmd_bin(int argc, char **argv);

#endif
