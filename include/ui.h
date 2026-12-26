#ifndef UI_H
#define UI_H

#include <stddef.h>
#include <stdio.h>

/* ANSI color codes */
#define UI_CLR_HEAD  "\033[1;36m"
#define UI_CLR_CMD   "\033[1;32m"
#define UI_CLR_ALIAS "\033[34m"
#define UI_CLR_OK    "\033[32m"
#define UI_CLR_ERR   "\033[31m"
#define UI_CLR_WARN  "\033[33m"
#define UI_CLR_DIM   "\033[2m"
#define UI_CLR_RESET "\033[0m"

/* Terminal capability detection */
int ui_is_tty(FILE *stream);
int ui_use_color(FILE *stream);
const char *ui_color(FILE *stream, const char *ansi_code);
int ui_term_width(FILE *stream);
int ui_term_height(FILE *stream);

/* Print text to out; when out is a TTY and output exceeds its height,
   page through $PAGER (default "less -FRX"). Piped output is pager-free. */
void ui_print_paged(FILE *out, const char *text);

/* Standard status messages */
void ui_ok(const char *fmt, ...);
void ui_info(const char *fmt, ...);
void ui_warn(const char *fmt, ...);
void ui_err(const char *fmt, ...);
void ui_diag(const char *detail);
void ui_set_err_quiet(int quiet);
void ui_summary(const char *fmt, ...);
int ui_err_usage(const char *usage);

/* Interactive prompts */
int ui_confirm(const char *message);
int ui_confirm_tty(const char *message);

/* Aligned tables */
void ui_table(FILE *out, size_t ncols, const char *const *headers,
              size_t nrows, const char *const *cells);

/* Progress indicators (no-op animation in non-TTY) */
struct ui_progress {
	int active;
	int is_tty;
	int is_bar;
	size_t tick;
	int last_pct;
	long long start_ms;
	long long last_draw_ms;
	long long bytes_done;
	long long bytes_total;
	char label[64];
	char target[128];
};

void ui_spinner_start(struct ui_progress *p, const char *label, const char *target);
void ui_spinner_tick(struct ui_progress *p);
void ui_progress_start(struct ui_progress *p, const char *label, const char *target);
void ui_progress_update(struct ui_progress *p, long long done, long long total);
void ui_progress_pct(struct ui_progress *p, int pct);
void ui_progress_bytes(struct ui_progress *p, long long done, long long total);
void ui_progress_finish(struct ui_progress *p, int ok, const char *msg);
size_t ui_format_progress_line(const struct ui_progress *p, int max_cols,
                               int use_color, char *out, size_t cap);

/* Command help registry and renderers */
enum cmd_group {
	CMD_GROUP_DOTFILES = 0,
	CMD_GROUP_INSTALLERS,
	CMD_GROUP_UTILITY
};

struct help_kv {
	const char *key;
	const char *desc;
};

struct rice_command_help {
	const char *name;
	const char *alias;
	enum cmd_group group;
	const char *top_usage;
	const char *summary;
	const char *const *usages;
	size_t n_usages;
	const char *description;
	const struct help_kv *args;
	size_t n_args;
	const struct help_kv *options;
	size_t n_options;
	const char *const *examples;
	size_t n_examples;
};

extern const struct rice_command_help COMMANDS[];
extern const size_t N_COMMANDS;

void render_top_level(FILE *out, int full);
void render_command(FILE *out, const struct rice_command_help *cmd);
const struct rice_command_help *find_command_help(const char *name_or_alias);
int ui_print_cmd_help(const char *cmd);

#endif
