#define _POSIX_C_SOURCE 200809L
#include "ui.h"
#include "rice.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long long now_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    return 0;
  return (long long)ts.tv_sec * 1000LL + (long long)(ts.tv_nsec / 1000000LL);
}

int ui_is_tty(FILE *stream) {
  if (!stream)
    return 0;
  const char *term = getenv("TERM");
  if (term && strcmp(term, "dumb") == 0)
    return 0;
  return isatty(fileno(stream)) == 1;
}

int ui_use_color(FILE *stream) {
  if (!ui_is_tty(stream))
    return 0;
  const char *no_color = getenv("NO_COLOR");
  if (no_color && no_color[0] != '\0')
    return 0;
  return 1;
}

const char *ui_color(FILE *stream, const char *ansi_code) {
  return ui_use_color(stream) ? ansi_code : "";
}

int ui_term_width(FILE *stream) {
  if (!stream || !isatty(fileno(stream)))
    return 80;
  struct winsize ws;
  if (ioctl(fileno(stream), TIOCGWINSZ, &ws) == 0 && ws.ws_col >= 20)
    return (int)ws.ws_col;
  return 80;
}

int ui_term_height(FILE *stream) {
  if (!stream || !isatty(fileno(stream)))
    return 24;
  struct winsize ws;
  if (ioctl(fileno(stream), TIOCGWINSZ, &ws) == 0 && ws.ws_row >= 1)
    return (int)ws.ws_row;
  const char *lines = getenv("LINES");
  if (lines && lines[0] != '\0') {
    char *end = NULL;
    long v = strtol(lines, &end, 10);
    if (end != lines && v > 0 && v < 100000)
      return (int)v;
  }
  return 24;
}

/* Run shell command `cmd` with `text` on stdin, inheriting our terminal. */
static int run_pager(const char *cmd, const char *text, size_t len) {
  int fds[2];
  if (pipe(fds) != 0)
    return -1;

  pid_t pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return -1;
  }
  if (pid == 0) {
    if (dup2(fds[0], STDIN_FILENO) < 0)
      _exit(126);
    close(fds[0]);
    close(fds[1]);
    execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
    _exit(127); /* pager command not found */
  }
  close(fds[0]);

  struct sigaction ignore, saved;
  memset(&ignore, 0, sizeof(ignore));
  ignore.sa_handler = SIG_IGN;
  sigemptyset(&ignore.sa_mask);
  sigaction(SIGPIPE, &ignore, &saved); /* pager may exit early; don't die */

  size_t off = 0;
  while (off < len) {
    ssize_t w = write(fds[1], text + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      break; /* EPIPE: pager closed its input */
    }
    off += (size_t)w;
  }
  close(fds[1]);
  sigaction(SIGPIPE, &saved, NULL);

  int status = 0;
  while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
    ;

  /* 127 = pager could not be executed; let caller fall back to raw output */
  if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
    return -1;
  return 0;
}

void ui_print_paged(FILE *out, const char *text) {
  if (!text)
    return;
  if (!out)
    out = stdout;

  size_t len = strlen(text);
  if (ui_is_tty(out)) {
    /* count lines; trailing partial line counts */
    size_t lines = 0;
    for (size_t i = 0; i < len; i++)
      if (text[i] == '\n')
        lines++;
    if (len > 0 && text[len - 1] != '\n')
      lines++;

    if (lines > (size_t)ui_term_height(out)) {
      const char *pager = getenv("PAGER");
      if (!pager || pager[0] == '\0')
        pager = "less -FRX";
      fflush(out);
      if (run_pager(pager, text, len) == 0)
        return;
      /* fall through: pager unavailable, print raw */
    }
  }

  fwrite(text, 1, len, out);
  fflush(out);
}

static void vprint_status(FILE *stream, const char *clr, const char *sym,
                          const char *prefix, const char *fmt, va_list ap) {
  const char *c = ui_color(stream, clr);
  const char *r = ui_color(stream, UI_CLR_RESET);
  fprintf(stream, "%s%s%s %s", c, sym, r, prefix);
  vfprintf(stream, fmt, ap);
  fputc('\n', stream);
}

void ui_ok(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprint_status(stdout, UI_CLR_OK, "✓", "", fmt, ap);
  va_end(ap);
}

void ui_info(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprint_status(stdout, UI_CLR_HEAD, "•", "", fmt, ap);
  va_end(ap);
}

void ui_warn(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprint_status(stderr, UI_CLR_WARN, "!", "rice: warning: ", fmt, ap);
  va_end(ap);
}

static int err_quiet = 0;

void ui_set_err_quiet(int quiet) { err_quiet = quiet; }

void ui_err(const char *fmt, ...) {
  if (err_quiet)
    return;
  va_list ap;
  va_start(ap, fmt);
  vprint_status(stderr, UI_CLR_ERR, "✗", "rice: ", fmt, ap);
  va_end(ap);
}

void ui_diag(const char *detail) {
  if (err_quiet || !detail || detail[0] == '\0')
    return;
  const char *d = ui_color(stderr, UI_CLR_DIM);
  const char *r = ui_color(stderr, UI_CLR_RESET);
  const char *p = detail;
  while (*p) {
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    while (len > 0 && (p[len - 1] == '\r' || p[len - 1] == ' '))
      len--;
    if (len > 0)
      fprintf(stderr, "  %s%.*s%s\n", d, (int)len, p, r);
    if (!nl)
      break;
    p = nl + 1;
  }
}

void ui_summary(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  fprintf(stdout, "%s", ui_color(stdout, UI_CLR_DIM));
  vfprintf(stdout, fmt, ap);
  fprintf(stdout, "%s\n", ui_color(stdout, UI_CLR_RESET));
  va_end(ap);
}

int ui_err_usage(const char *usage) {
  ui_err("usage: %s", usage);
  return RICE_ERR_ARGS;
}

static int confirm_from_stream(const char *message, FILE *in) {
  fprintf(stderr, "%s?%s %s [y/N] ", ui_color(stderr, UI_CLR_WARN),
          ui_color(stderr, UI_CLR_RESET), message);
  fflush(stderr);

  char buf[32];
  if (!fgets(buf, sizeof(buf), in))
    return 0;
  return buf[0] == 'y' || buf[0] == 'Y';
}

int ui_confirm(const char *message) {
  return confirm_from_stream(message, stdin);
}

int ui_confirm_tty(const char *message) {
  FILE *tty = fopen("/dev/tty", "r");
  if (!tty) {
    ui_err("cannot prompt for confirmation without a terminal");
    return -1;
  }
  int ans = confirm_from_stream(message, tty);
  fclose(tty);
  return ans;
}

void ui_table(FILE *out, size_t ncols, const char *const *headers, size_t nrows,
              const char *const *cells) {
  if (!out || ncols == 0)
    return;

  size_t *widths = calloc(ncols, sizeof(*widths));
  if (!widths)
    return;

  if (headers) {
    for (size_t c = 0; c < ncols; c++) {
      size_t len = headers[c] ? strlen(headers[c]) : 0;
      if (len > widths[c])
        widths[c] = len;
    }
  }
  for (size_t r = 0; r < nrows; r++) {
    for (size_t c = 0; c < ncols; c++) {
      const char *val = cells[r * ncols + c];
      size_t len = val ? strlen(val) : 0;
      if (len > widths[c])
        widths[c] = len;
    }
  }

  if (headers) {
    const char *h = ui_color(out, UI_CLR_HEAD);
    const char *rst = ui_color(out, UI_CLR_RESET);
    fputs(h, out);
    for (size_t c = 0; c < ncols; c++) {
      const char *val = headers[c] ? headers[c] : "";
      if (c + 1 < ncols)
        fprintf(out, "%-*s  ", (int)widths[c], val);
      else
        fputs(val, out);
    }
    fputs(rst, out);
    fputc('\n', out);
  }

  for (size_t r = 0; r < nrows; r++) {
    for (size_t c = 0; c < ncols; c++) {
      const char *val = cells[r * ncols + c] ? cells[r * ncols + c] : "";
      if (c + 1 < ncols)
        fprintf(out, "%-*s  ", (int)widths[c], val);
      else
        fputs(val, out);
    }
    fputc('\n', out);
  }

  free(widths);
}

static void copy_trunc(char *dst, size_t cap, const char *src) {
  if (!src || cap == 0) {
    if (cap > 0)
      dst[0] = '\0';
    return;
  }
  size_t len = strlen(src);
  if (len >= cap)
    len = cap - 1;
  memcpy(dst, src, len);
  dst[len] = '\0';
}

static size_t utf8_char_len(unsigned char c) {
  if (c < 0x80)
    return 1;
  if ((c & 0xE0) == 0xC0)
    return 2;
  if ((c & 0xF0) == 0xE0)
    return 3;
  if ((c & 0xF8) == 0xF0)
    return 4;
  return 1;
}

/* Copy src into out, clamping display width to max_cols without splitting UTF-8
   characters or counting ANSI CSI escape sequences toward display width. */
static size_t copy_ansi_utf8_cols(const char *src, int max_cols, int use_color,
                                  char *out, size_t cap) {
  if (!out || cap == 0)
    return 0;
  if (!src || max_cols <= 0) {
    out[0] = '\0';
    return 0;
  }

  size_t si = 0, oi = 0;
  int cols = 0;
  int truncated = 0;
  while (src[si] != '\0') {
    unsigned char c = (unsigned char)src[si];
    if (c == '\033' && src[si + 1] == '[') {
      size_t end = si + 2;
      while (src[end] != '\0' && (src[end] < '@' || src[end] > '~'))
        end++;
      if (src[end] != '\0')
        end++;
      size_t seq_len = end - si;
      if (oi + seq_len >= cap)
        break;
      memcpy(out + oi, src + si, seq_len);
      oi += seq_len;
      si = end;
      continue;
    }

    size_t clen = utf8_char_len(c);
    for (size_t k = 1; k < clen; k++) {
      if ((src[si + k] & 0xC0) != 0x80) {
        clen = k;
        break;
      }
    }
    if (cols + 1 > max_cols || oi + clen >= cap) {
      truncated = 1;
      break;
    }
    memcpy(out + oi, src + si, clen);
    oi += clen;
    si += clen;
    cols++;
  }

  if (truncated && use_color) {
    size_t rlen = strlen(UI_CLR_RESET);
    if (oi + rlen < cap) {
      memcpy(out + oi, UI_CLR_RESET, rlen);
      oi += rlen;
    }
  }
  out[oi] = '\0';
  return oi;
}

static void format_scaled_val(double val, char *out, size_t cap) {
  long long whole = (long long)(val + 0.05);
  double diff = val - (double)whole;
  if (diff < 0)
    diff = -diff;
  if (diff < 0.05 || val >= 100.0)
    snprintf(out, cap, "%lld", (long long)(val + 0.5));
  else
    snprintf(out, cap, "%.1f", val);
}

static void format_bytes_single(long long bytes, char *out, size_t cap) {
  if (bytes < 0)
    bytes = 0;
  if (bytes >= 1024LL * 1024LL * 1024LL) {
    char num[32];
    format_scaled_val((double)bytes / (1024.0 * 1024.0 * 1024.0), num, sizeof(num));
    snprintf(out, cap, "%s GB", num);
  } else if (bytes >= 1024LL * 1024LL) {
    char num[32];
    format_scaled_val((double)bytes / (1024.0 * 1024.0), num, sizeof(num));
    snprintf(out, cap, "%s MB", num);
  } else if (bytes >= 1024LL) {
    char num[32];
    format_scaled_val((double)bytes / 1024.0, num, sizeof(num));
    snprintf(out, cap, "%s KB", num);
  } else {
    snprintf(out, cap, "%lld B", bytes);
  }
}

static void format_bytes_pair(long long done, long long total, char *out,
                              size_t cap) {
  if (done < 0)
    done = 0;
  double div = 1.0;
  const char *unit = "B";
  if (total >= 1024LL * 1024LL * 1024LL) {
    div = 1024.0 * 1024.0 * 1024.0;
    unit = "GB";
  } else if (total >= 1024LL * 1024LL) {
    div = 1024.0 * 1024.0;
    unit = "MB";
  } else if (total >= 1024LL) {
    div = 1024.0;
    unit = "KB";
  }

  if (div == 1.0) {
    snprintf(out, cap, "%lld / %lld B", done, total);
    return;
  }
  char dnum[32], tnum[32];
  format_scaled_val((double)done / div, dnum, sizeof(dnum));
  format_scaled_val((double)total / div, tnum, sizeof(tnum));
  snprintf(out, cap, "%s / %s %s", dnum, tnum, unit);
}

static void format_duration(long long ms, char *out, size_t cap) {
  if (ms < 0)
    ms = 0;
  long long secs = ms / 1000;
  if (secs < 60)
    snprintf(out, cap, "%llds", secs);
  else if (secs < 3600)
    snprintf(out, cap, "%lldm%02llds", secs / 60, secs % 60);
  else
    snprintf(out, cap, "%lldh%02lldm", secs / 3600, (secs % 3600) / 60);
}

size_t ui_format_progress_line(const struct ui_progress *p, int max_cols,
                               int use_color, char *out, size_t cap) {
  if (!p || !out || cap == 0)
    return 0;
  if (max_cols < 1)
    max_cols = 1;

  const char *c_head = use_color ? UI_CLR_HEAD : "";
  const char *c_dim = use_color ? UI_CLR_DIM : "";
  const char *c_rst = use_color ? UI_CLR_RESET : "";

  char raw[1024];
  long long elapsed = 0;
  if (p->start_ms > 0)
    elapsed = now_ms() - p->start_ms;
  if (elapsed < 0)
    elapsed = 0;
  char elapsed_s[32] = "";
  if (elapsed >= 1000) {
    char dur[24];
    format_duration(elapsed, dur, sizeof(dur));
    snprintf(elapsed_s, sizeof(elapsed_s), " %s", dur);
  }

  if (p->is_bar && p->last_pct >= 0) {
    int bar_w = 20;
    if (max_cols < 50)
      bar_w = 10;
    if (max_cols < 25)
      bar_w = 5;
    if (bar_w < 1)
      bar_w = 1;
    int filled = (p->last_pct * bar_w) / 100;
    if (filled < 0)
      filled = 0;
    if (filled > bar_w)
      filled = bar_w;
    int edge = (p->last_pct > 0 && filled < bar_w) ? 1 : 0;

    char bar[256];
    size_t pos = 0;
    pos += (size_t)snprintf(bar + pos, sizeof(bar) - pos, "%s", c_head);
    for (int i = 0; i < filled && pos + 4 < sizeof(bar); i++) {
      memcpy(bar + pos, "█", 3);
      pos += 3;
    }
    if (edge && pos + 4 < sizeof(bar)) {
      memcpy(bar + pos, "▓", 3);
      pos += 3;
    }
    pos += (size_t)snprintf(bar + pos, sizeof(bar) - pos, "%s", c_dim);
    for (int i = filled + edge; i < bar_w && pos + 4 < sizeof(bar); i++) {
      memcpy(bar + pos, "░", 3);
      pos += 3;
    }
    snprintf(bar + pos, sizeof(bar) - pos, "%s", c_rst);

    char eta[32] = "";
    if (p->last_pct > 0 && p->last_pct < 100 && elapsed >= 1000) {
      char dur[24];
      format_duration(elapsed * (100 - p->last_pct) / p->last_pct, dur,
                      sizeof(dur));
      snprintf(eta, sizeof(eta), " ~%s", dur);
    }

    if (p->bytes_total > 0) {
      char sz[64];
      format_bytes_pair(p->bytes_done, p->bytes_total, sz, sizeof(sz));
      if (p->target[0] != '\0')
        snprintf(raw, sizeof(raw), "%s %s %s... %s (%d%%)%s", bar, p->label,
                 p->target, sz, p->last_pct, eta);
      else
        snprintf(raw, sizeof(raw), "%s %s... %s (%d%%)%s", bar, p->label, sz,
                 p->last_pct, eta);
    } else if (p->target[0] != '\0') {
      snprintf(raw, sizeof(raw), "%s %3d%%%s %s %s", bar, p->last_pct, eta,
               p->label, p->target);
    } else {
      snprintf(raw, sizeof(raw), "%s %3d%%%s %s", bar, p->last_pct, eta,
               p->label);
    }
  } else {
    static const char *const spin_frames[] = {"⣾", "⣽", "⣻", "⢿",
                                              "⡿", "⣟", "⣯", "⣷"};
    const char *frame =
        spin_frames[p->tick % (sizeof(spin_frames) / sizeof(spin_frames[0]))];
    if (p->bytes_done > 0 && p->bytes_total <= 0) {
      char sz[32];
      format_bytes_single(p->bytes_done, sz, sizeof(sz));
      if (p->target[0] != '\0')
        snprintf(raw, sizeof(raw), "%s%s%s %s %s... %s%s", c_head, frame,
                 c_rst, p->label, p->target, sz, elapsed_s);
      else
        snprintf(raw, sizeof(raw), "%s%s%s %s... %s%s", c_head, frame, c_rst,
                 p->label, sz, elapsed_s);
    } else if (p->target[0] != '\0') {
      snprintf(raw, sizeof(raw), "%s%s%s %s %s...%s", c_head, frame, c_rst,
               p->label, p->target, elapsed_s);
    } else {
      snprintf(raw, sizeof(raw), "%s%s%s %s...%s", c_head, frame, c_rst,
               p->label, elapsed_s);
    }
  }

  return copy_ansi_utf8_cols(raw, max_cols, use_color, out, cap);
}

static void draw_progress_line(const struct ui_progress *p) {
  if (!p->active || !p->is_tty)
    return;

  int width = ui_term_width(stderr);
  int max_cols = (width > 1) ? width - 1 : 79;
  char line[1024];
  ui_format_progress_line(p, max_cols, ui_use_color(stderr), line,
                          sizeof(line));

  fprintf(stderr, "\r\033[K%s", line);
  fflush(stderr);
}

void ui_spinner_start(struct ui_progress *p, const char *label,
                      const char *target) {
  if (!p)
    return;
  memset(p, 0, sizeof(*p));
  p->active = 1;
  p->is_tty = ui_is_tty(stderr);
  p->is_bar = 0;
  p->last_pct = -1;
  p->start_ms = now_ms();
  p->last_draw_ms = p->start_ms;
  copy_trunc(p->label, sizeof(p->label), label ? label : "Working");
  copy_trunc(p->target, sizeof(p->target), target);
  draw_progress_line(p);
}

void ui_spinner_tick(struct ui_progress *p) {
  if (!p || !p->active || !p->is_tty)
    return;
  long long now = now_ms();
  if (now - p->last_draw_ms < 80)
    return;
  p->last_draw_ms = now;
  p->tick++;
  draw_progress_line(p);
}

void ui_progress_start(struct ui_progress *p, const char *label,
                       const char *target) {
  if (!p)
    return;
  memset(p, 0, sizeof(*p));
  p->active = 1;
  p->is_tty = ui_is_tty(stderr);
  p->is_bar = 1;
  p->last_pct = 0;
  p->start_ms = now_ms();
  p->last_draw_ms = p->start_ms;
  copy_trunc(p->label, sizeof(p->label), label ? label : "Working");
  copy_trunc(p->target, sizeof(p->target), target);
  draw_progress_line(p);
}

void ui_progress_pct(struct ui_progress *p, int pct) {
  if (!p || !p->active)
    return;
  if (pct < 0)
    pct = 0;
  if (pct > 100)
    pct = 100;
  p->is_bar = 1;
  if (!p->is_tty)
    return;
  long long now = now_ms();
  if (pct == p->last_pct && now - p->last_draw_ms < 80)
    return;
  p->last_pct = pct;
  p->last_draw_ms = now;
  draw_progress_line(p);
}

void ui_progress_bytes(struct ui_progress *p, long long done,
                       long long total) {
  if (!p || !p->active)
    return;
  p->bytes_done = done;
  p->bytes_total = total;
  if (total > 0) {
    int pct = (int)((done * 100LL) / total);
    if (pct < 0)
      pct = 0;
    if (pct > 100)
      pct = 100;
    p->is_bar = 1;
    if (!p->is_tty) {
      p->last_pct = pct;
      return;
    }
    long long now = now_ms();
    if (pct == p->last_pct && now - p->last_draw_ms < 80)
      return;
    p->last_pct = pct;
    p->last_draw_ms = now;
    draw_progress_line(p);
  } else {
    p->is_bar = 0;
    p->last_pct = -1;
    if (!p->is_tty)
      return;
    long long now = now_ms();
    if (now - p->last_draw_ms < 80)
      return;
    p->last_draw_ms = now;
    p->tick++;
    draw_progress_line(p);
  }
}

void ui_progress_update(struct ui_progress *p, long long done,
                        long long total) {
  if (!p || !p->active || total <= 0)
    return;
  int pct = (int)((done * 100LL) / total);
  ui_progress_pct(p, pct);
}

void ui_progress_finish(struct ui_progress *p, int ok, const char *msg) {
  if (!p || !p->active)
    return;
  if (p->is_tty) {
    fprintf(stderr, "\r\033[K");
    fflush(stderr);
  }
  p->active = 0;
  if (msg && msg[0] != '\0') {
    if (ok)
      ui_ok("%s", msg);
    else
      ui_err("%s", msg);
  }
}

static const char *const init_usages[] = {"rice init [remote] [-f]",
                                          "rice init [remote] [--force]"};
static const struct help_kv init_args[] = {
    {"[remote]", "Optional Git remote URL to set as origin"}};
static const struct help_kv init_opts[] = {
    {"-f, --force", "Reinitialize existing repository after backing it up"}};
static const char *const init_examples[] = {
    "rice init", "rice init git@github.com:user/dotfiles.git"};

static const char *const add_usages[] = {"rice add <path...>",
                                         "rice a <path...>"};
static const struct help_kv add_args[] = {
    {"<path...>", "One or more files or directories inside HOME"}};
static const char *const add_examples[] = {"rice add ~/.bashrc ~/.config/nvim",
                                           "rice a ~/.zshrc"};

static const char *const remove_usages[] = {"rice remove <path>",
                                            "rice rm <path>"};
static const struct help_kv remove_args[] = {
    {"<path>", "Tracked file or directory to untrack"}};
static const char *const remove_examples[] = {"rice remove ~/.bashrc",
                                              "rice rm ~/.config/nvim"};

static const char *const discard_usages[] = {"rice discard <path...>",
                                             "rice dis <path...>"};
static const struct help_kv discard_args[] = {
    {"<path...>", "One or more tracked files or directories inside HOME"}};
static const char *const discard_examples[] = {
    "rice discard ~/.bashrc ~/.config/nvim", "rice dis ~/.zshrc"};

static const char *const list_usages[] = {"rice list", "rice ls"};
static const char *const list_examples[] = {"rice list", "rice ls"};

static const char *const status_usages[] = {"rice status", "rice st"};
static const char *const status_examples[] = {"rice st", "rice status"};

static const char *const diff_usages[] = {"rice diff [path]", "rice d [path]"};
static const struct help_kv diff_args[] = {
    {"[path]", "Optional tracked path to limit diff output"}};
static const char *const diff_examples[] = {"rice diff", "rice d ~/.bashrc"};

static const char *const push_usages[] = {"rice push", "rice p"};
static const char *const push_examples[] = {"rice push", "rice p"};

static const char *const pull_usages[] = {"rice pull [-f]", "rice pl [-f]"};
static const struct help_kv pull_opts[] = {
    {"-f", "Allow pulling when local uncommitted changes exist"}};
static const char *const pull_examples[] = {"rice pull", "rice pl -f"};

static const char *const switch_usages[] = {
    "rice switch <branch>", "rice switch -c <branch>", "rice sw [-c] <branch>"};
static const struct help_kv switch_args[] = {
    {"<branch>", "Branch to switch to"}};
static const struct help_kv switch_opts[] = {
    {"-c", "Create the branch if it does not exist"}};
static const char *const switch_examples[] = {"rice switch main",
                                              "rice sw -c feature/login"};

static const char *const branches_usages[] = {"rice branches [-a]",
                                              "rice br [-a|--all]"};
static const struct help_kv branches_opts[] = {
    {"-a, --all", "Fetch and list remote branches as well"}};
static const char *const branches_examples[] = {"rice branches", "rice br -a"};

static const char *const restore_usages[] = {"rice restore [-r <repo>] [-b <branch>]",
                                             "rice rs [-r <repo>] [-b <branch>]"};
static const struct help_kv restore_opts[] = {
    {"-r, --repo <repo>", "Restore from external repository without rice init"},
    {"-b, --branch <branch>", "Branch in repository (default: current/HEAD)"}};
static const char *const restore_examples[] = {"rice restore",
                                               "rice restore -b main",
                                               "rice restore -r h-jangra/dots -b main"};

static const char *const install_usages[] = {"rice install <src> [dest]",
                                             "rice install <config> [-r <repo>] [-b <branch>]",
                                             "rice install -e <src>",
                                             "rice i <src> [dest]"};
static const struct help_kv install_args[] = {
    {"<src>", "Local path, ~/.rice path, owner/repo[/path], or URL"},
    {"[dest]", "Destination (default: current directory)"}};
static const struct help_kv install_opts[] = {
    {"-e, --edit", "Edit installation manifest before installing"},
    {"-r, --repo <repo>", "Install config from external repository"},
    {"-b, --branch <branch>", "Branch in repository (default: current/HEAD)"}};
static const char *const install_examples[] = {
    "rice i ~/Downloads/theme",
    "rice i tmux -r h-jangra/dots -b main",
    "rice i https://github.com/user/repo/tree/main/browser",
    "rice i -e https://example.com/fonts.zip"};

static const char *const bin_usages[] = {
    "rice bin <source> [name] [--tag <version>] [--name <name>]",
    "rice bin list", "rice bin ls",
    "rice bin remove [-f|--force] <name...>",
    "rice bin rm [-f|--force] <name...>"};
static const struct help_kv bin_args[] = {
    {"<source>", "GitHub repo (owner/repo), release URL, or local binary"},
    {"[name]", "Optional installed command name"}};
static const struct help_kv bin_opts[] = {
    {"--tag <version>", "Release tag (overrides tag in URL)"},
    {"--name <name>", "Installed command/manifest name"},
    {"-f, --force", "Skip confirmation prompt (for remove)"}};
static const char *const bin_examples[] = {
    "rice bin username/repository",
    "rice bin https://github.com/h-jangra/rice/releases/tag/v1.1.0 rice1",
    "rice bin list"};

static const char *const doctor_usages[] = {"rice doctor"};
static const char *const doctor_examples[] = {"rice doctor"};

static const char *const clean_usages[] = {"rice clean [-f]"};
static const struct help_kv clean_options[] = {
    {"-f", "Skip confirmation prompt"}};
static const char *const clean_examples[] = {"rice clean", "rice clean -f"};

static const char *const help_usages[] = {"rice help [command]"};
static const struct help_kv help_args[] = {
    {"[command]", "Command name or alias to inspect"}};
static const char *const help_examples[] = {"rice help", "rice help switch"};

static const char *const version_usages[] = {"rice version"};
static const char *const version_examples[] = {"rice version"};

#define ARR_LEN(a) (sizeof(a) / sizeof((a)[0]))

const struct rice_command_help COMMANDS[] = {
    {"init", NULL, CMD_GROUP_DOTFILES, "init [remote] [-f]",
     "Initialize the dotfile repository", init_usages, ARR_LEN(init_usages),
     "Creates the ~/.rice bare Git repository. With -f, backs up and\n"
     "reinitializes an existing repository.",
     init_args, ARR_LEN(init_args), init_opts, ARR_LEN(init_opts),
     init_examples, ARR_LEN(init_examples)},
    {"add", "a", CMD_GROUP_DOTFILES, "add <path...>", "Track files", add_usages,
     ARR_LEN(add_usages),
     "Tracks files or directories inside HOME in the ~/.rice repository.",
     add_args, ARR_LEN(add_args), NULL, 0, add_examples, ARR_LEN(add_examples)},
    {"remove", "rm", CMD_GROUP_DOTFILES, "remove <path>", "Untrack files",
     remove_usages, ARR_LEN(remove_usages),
     "Stops tracking a file or directory without deleting it from HOME.",
     remove_args, ARR_LEN(remove_args), NULL, 0, remove_examples,
     ARR_LEN(remove_examples)},
    {"discard", "dis", CMD_GROUP_DOTFILES, "discard <path...>",
     "Discard tracking changes", discard_usages, ARR_LEN(discard_usages),
     "Discards staged or local tracking changes for files or directories\n"
     "without deleting or modifying them in HOME.",
     discard_args, ARR_LEN(discard_args), NULL, 0, discard_examples,
     ARR_LEN(discard_examples)},
    {"list", "ls", CMD_GROUP_DOTFILES, "list", "List tracked files",
     list_usages, ARR_LEN(list_usages),
     "Lists all dotfiles currently tracked in ~/.rice.", NULL, 0, NULL, 0,
     list_examples, ARR_LEN(list_examples)},
    {"status", "st", CMD_GROUP_DOTFILES, "status", "Show working-tree changes",
     status_usages, ARR_LEN(status_usages),
     "Shows tracked files that are modified, staged, or missing\n"
     "compared to the last commit.",
     NULL, 0, NULL, 0, status_examples, ARR_LEN(status_examples)},
    {"diff", "d", CMD_GROUP_DOTFILES, "diff [path]", "Show differences",
     diff_usages, ARR_LEN(diff_usages),
     "Shows uncommitted changes for tracked dotfiles.", diff_args,
     ARR_LEN(diff_args), NULL, 0, diff_examples, ARR_LEN(diff_examples)},
    {"push", "p", CMD_GROUP_DOTFILES, "push", "Commit and push changes",
     push_usages, ARR_LEN(push_usages),
     "Stages tracked changes, creates a commit if needed, and pushes\n"
     "to the configured remote.",
     NULL, 0, NULL, 0, push_examples, ARR_LEN(push_examples)},
    {"pull", "pl", CMD_GROUP_DOTFILES, "pull [-f]",
     "Fetch and integrate remote updates", pull_usages, ARR_LEN(pull_usages),
     "Fetches and integrates updates from the remote repository.", NULL, 0,
     pull_opts, ARR_LEN(pull_opts), pull_examples, ARR_LEN(pull_examples)},
    {"switch", "sw", CMD_GROUP_DOTFILES, "switch [-c] <branch>",
     "Switch branch (create with -c)", switch_usages, ARR_LEN(switch_usages),
     "Switches the working tree to <branch>. With -c, creates the\n"
     "branch first.",
     switch_args, ARR_LEN(switch_args), switch_opts, ARR_LEN(switch_opts),
     switch_examples, ARR_LEN(switch_examples)},
    {"branches", "br", CMD_GROUP_DOTFILES, "branches [-a]",
     "List branches (all with -a)", branches_usages, ARR_LEN(branches_usages),
     "Lists local branches in ~/.rice, or local and remote branches\n"
     "when -a is passed.",
     NULL, 0, branches_opts, ARR_LEN(branches_opts), branches_examples,
     ARR_LEN(branches_examples)},
    {"restore", "rs", CMD_GROUP_DOTFILES, "restore [-r <repo>] [-b <branch>]",
     "Restore missing tracked files", restore_usages, ARR_LEN(restore_usages),
     "Restores missing tracked dotfiles from HEAD into HOME,\n"
     "prompting to back up and replace conflicting local files.",
     NULL, 0, restore_opts, ARR_LEN(restore_opts), restore_examples,
     ARR_LEN(restore_examples)},
    {"install", "i", CMD_GROUP_INSTALLERS, "install <src> [dest]",
     "Install files from a path or URL", install_usages,
     ARR_LEN(install_usages),
     "Installs files, directories, or archives from a local path,\n"
     "~/.rice HEAD, owner/repo shorthand, or URL.",
     install_args, ARR_LEN(install_args), install_opts, ARR_LEN(install_opts),
     install_examples, ARR_LEN(install_examples)},
    {"bin", NULL, CMD_GROUP_INSTALLERS, "bin <command>",
     "Install/manage a binary", bin_usages, ARR_LEN(bin_usages),
     "Installs, lists, or removes prebuilt binaries from GitHub\n"
     "releases, URLs, or local executables.",
     bin_args, ARR_LEN(bin_args), bin_opts, ARR_LEN(bin_opts), bin_examples,
     ARR_LEN(bin_examples)},
    {"doctor", NULL, CMD_GROUP_UTILITY, "doctor", "Check repository health",
     doctor_usages, ARR_LEN(doctor_usages),
     "Checks required and optional tools and verifies ~/.rice health.", NULL, 0,
     NULL, 0, doctor_examples, ARR_LEN(doctor_examples)},
    {"clean", NULL, CMD_GROUP_UTILITY, "clean [-f]",
     "Clean temporary downloads and managed backups", clean_usages,
     ARR_LEN(clean_usages),
     "Removes rice-owned cached downloads in /tmp and .bak backups of tracked "
     "dotfiles.",
     NULL, 0, clean_options, ARR_LEN(clean_options), clean_examples,
     ARR_LEN(clean_examples)},
    {"help", NULL, CMD_GROUP_UTILITY, "help [command]",
     "Show help (this screen, or per-command)", help_usages,
     ARR_LEN(help_usages),
     "Shows top-level help or detailed help for a specific command.", help_args,
     ARR_LEN(help_args), NULL, 0, help_examples, ARR_LEN(help_examples)},
    {"version", NULL, CMD_GROUP_UTILITY, "version", "Show version",
     version_usages, ARR_LEN(version_usages),
     "Prints the installed rice version.", NULL, 0, NULL, 0, version_examples,
     ARR_LEN(version_examples)}};

const size_t N_COMMANDS = ARR_LEN(COMMANDS);

enum kv_style { KV_CMD = 0, KV_ARG_FLAG, KV_USAGE_LINE };

static void print_cmd_line(FILE *out, const char *line) {
  const char *c = ui_color(out, UI_CLR_CMD);
  const char *r = ui_color(out, UI_CLR_RESET);
  if (strncmp(line, "rice ", 5) != 0) {
    fputs(line, out);
    return;
  }
  const char *rest = line + 5;
  const char *end = rest;
  /* Highlight "rice <cmd>" when <cmd> is a literal command word */
  if (*rest != '\0' && *rest != '<' && *rest != '[' && *rest != '-') {
    while (*end && *end != ' ')
      end++;
  } else {
    end = line + 4;
  }
  fprintf(out, "%s%.*s%s%s", c, (int)(end - line), line, r, end);
}

static void print_key_colored(FILE *out, const char *key, enum kv_style style) {
  const char *c = ui_color(out, UI_CLR_CMD);
  const char *y = ui_color(out, UI_CLR_WARN);
  const char *r = ui_color(out, UI_CLR_RESET);

  if (style == KV_USAGE_LINE) {
    print_cmd_line(out, key);
    return;
  }
  if (style == KV_ARG_FLAG) {
    fprintf(out, "%s%s%s", y, key, r);
    return;
  }
  const char *sp = strchr(key, ' ');
  if (!sp) {
    fprintf(out, "%s%s%s", c, key, r);
    return;
  }
  fprintf(out, "%s%.*s%s%s%s%s", c, (int)(sp - key), key, r, y, sp, r);
}

static void print_kv_section(FILE *out, const char *title,
                             const struct help_kv *rows, size_t n,
                             enum kv_style style) {
  const char *h = ui_color(out, UI_CLR_HEAD);
  const char *d = ui_color(out, UI_CLR_DIM);
  const char *r = ui_color(out, UI_CLR_RESET);

  size_t max_len = 0;
  for (size_t i = 0; i < n; i++) {
    size_t len = strlen(rows[i].key);
    if (len > max_len)
      max_len = len;
  }
  fprintf(out, "%s%s%s\n", h, title, r);
  for (size_t i = 0; i < n; i++) {
    fputs("  ", out);
    print_key_colored(out, rows[i].key, style);
    if (rows[i].desc && rows[i].desc[0] != '\0') {
      size_t pad = max_len - strlen(rows[i].key) + 2;
      for (size_t s = 0; s < pad; s++)
        fputc(' ', out);
      fprintf(out, "%s%s%s", d, rows[i].desc, r);
    }
    fputc('\n', out);
  }
}

static void print_group_section(FILE *out, const char *title,
                                enum cmd_group group) {
  struct help_kv rows[16];
  size_t n = 0;
  for (size_t i = 0; i < N_COMMANDS && n < ARR_LEN(rows); i++) {
    if (COMMANDS[i].group == group) {
      rows[n].key = COMMANDS[i].top_usage;
      rows[n].desc = COMMANDS[i].summary;
      n++;
    }
  }
  print_kv_section(out, title, rows, n, KV_CMD);
}

static void print_compact_group(FILE *out, const char *label,
                                enum cmd_group group) {
  const char *h = ui_color(out, UI_CLR_HEAD);
  const char *c = ui_color(out, UI_CLR_CMD);
  const char *r = ui_color(out, UI_CLR_RESET);

  fprintf(out, "%s%-14s%s", h, label, r);
  int first = 1;
  for (size_t i = 0; i < N_COMMANDS; i++) {
    if (COMMANDS[i].group == group) {
      fprintf(out, "%s%s%s%s", first ? "" : " ", c, COMMANDS[i].name, r);
      first = 0;
    }
  }
  fputc('\n', out);
}

void render_top_level(FILE *out, int full) {
  const char *c = ui_color(out, UI_CLR_CMD);
  const char *d = ui_color(out, UI_CLR_DIM);
  const char *r = ui_color(out, UI_CLR_RESET);

  if (!full) {
    fprintf(out, "%srice%s %s - %sdotfile, file & binary manager%s\n\n", c, r,
            RICE_VERSION, d, r);
    print_compact_group(out, "repository", CMD_GROUP_DOTFILES);
    print_compact_group(out, "installation", CMD_GROUP_INSTALLERS);
    print_compact_group(out, "utilities", CMD_GROUP_UTILITY);
    fputc('\n', out);
    print_cmd_line(out, "rice help");
    fprintf(out, " <command>  %sdetailed help%s\n", d, r);
    print_cmd_line(out, "rice version");
    fprintf(out, "         %sversion info%s\n", d, r);
    return;
  }

  static const struct help_kv usage_rows[] = {
      {"rice <command> [args]", ""},
      {"rice <command> --help", "show detailed help for a command"}};
  static const struct help_kv global_opts[] = {
      {"-h, --help", "Show this help"}, {"-v, --version", "Show version"}};

  fprintf(out,
          "%srice%s %s - %sminimal dotfile, file, and binary manager%s\n\n", c,
          r, RICE_VERSION, d, r);
  print_kv_section(out, "USAGE", usage_rows, ARR_LEN(usage_rows),
                   KV_USAGE_LINE);
  fputc('\n', out);
  print_group_section(out, "REPOSITORY", CMD_GROUP_DOTFILES);
  fputc('\n', out);
  print_group_section(out, "INSTALLATION", CMD_GROUP_INSTALLERS);
  fputc('\n', out);
  print_group_section(out, "UTILITIES", CMD_GROUP_UTILITY);
  fputc('\n', out);
  print_kv_section(out, "GLOBAL OPTIONS", global_opts, ARR_LEN(global_opts),
                   KV_ARG_FLAG);
  fprintf(out, "\n%sRun 'rice help <command>' for examples and options.%s\n", d,
          r);
}

void render_command(FILE *out, const struct rice_command_help *cmd) {
  const char *h = ui_color(out, UI_CLR_HEAD);
  const char *c = ui_color(out, UI_CLR_CMD);
  const char *a = ui_color(out, UI_CLR_ALIAS);
  const char *d = ui_color(out, UI_CLR_DIM);
  const char *r = ui_color(out, UI_CLR_RESET);

  fprintf(out, "%srice %s%s - %s%s%s\n\n%sUSAGE%s\n", c, cmd->name, r, d,
          cmd->summary, r, h, r);
  for (size_t i = 0; i < cmd->n_usages; i++) {
    fputs("  ", out);
    print_cmd_line(out, cmd->usages[i]);
    fputc('\n', out);
  }

  if (cmd->alias)
    fprintf(out, "\n%sALIASES%s\n  %s%s%s\n", h, r, a, cmd->alias, r);

  if (cmd->description && cmd->description[0] != '\0') {
    fprintf(out, "\n%sDESCRIPTION%s\n", h, r);
    const char *p = cmd->description;
    while (*p) {
      const char *nl = strchr(p, '\n');
      if (nl) {
        fprintf(out, "  %s%.*s%s\n", d, (int)(nl - p), p, r);
        p = nl + 1;
      } else {
        fprintf(out, "  %s%s%s\n", d, p, r);
        break;
      }
    }
  }

  if (cmd->n_args > 0) {
    fputc('\n', out);
    print_kv_section(out, "ARGUMENTS", cmd->args, cmd->n_args, KV_ARG_FLAG);
  }
  if (cmd->n_options > 0) {
    fputc('\n', out);
    print_kv_section(out, "OPTIONS", cmd->options, cmd->n_options, KV_ARG_FLAG);
  }
  if (cmd->n_examples > 0) {
    fprintf(out, "\n%sEXAMPLES%s\n", h, r);
    for (size_t i = 0; i < cmd->n_examples; i++) {
      fputs("  ", out);
      print_cmd_line(out, cmd->examples[i]);
      fputc('\n', out);
    }
  }
}

const struct rice_command_help *find_command_help(const char *name_or_alias) {
  if (!name_or_alias)
    return NULL;
  for (size_t i = 0; i < N_COMMANDS; i++) {
    if (strcmp(name_or_alias, COMMANDS[i].name) == 0 ||
        (COMMANDS[i].alias && strcmp(name_or_alias, COMMANDS[i].alias) == 0))
      return &COMMANDS[i];
  }
  return NULL;
}

int ui_print_cmd_help(const char *cmd) {
  if (!cmd) {
    render_top_level(stdout, 1);
    return RICE_OK;
  }
  const struct rice_command_help *entry = find_command_help(cmd);
  if (entry) {
    render_command(stdout, entry);
    return RICE_OK;
  }
  const char *e = ui_color(stderr, UI_CLR_ERR);
  const char *r = ui_color(stderr, UI_CLR_RESET);
  fprintf(stderr, "%serror: unknown command '%s'%s\n\n", e, cmd, r);
  render_top_level(stderr, 1);
  return RICE_ERR_ARGS;
}
