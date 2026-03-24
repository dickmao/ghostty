#include <assert.h>
#include <poll.h>
#include <pty.h>
#include <signal.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <ghostty/vt.h>

typedef struct {
  uint16_t cols;
  uint16_t x;
  bool has_attrs;
  bool bold, italic;
  int underline;
  bool has_fg;
  GhosttyColorRgb fg;
  bool has_bg;
  GhosttyColorRgb bg;
  char run[4096];
  size_t run_len;
} RowCtx;

static volatile sig_atomic_t g_winch = 0;
static void on_winch(int sig) { (void)sig; g_winch = 1; }

/* Strip bracketed paste markers (ESC [ 200 ~ and ESC [ 201 ~) in-place. */
static size_t strip_bracketed_paste(uint8_t *buf, size_t n) {
  static const uint8_t begin[6] = { 0x1b, '[', '2', '0', '0', '~' };
  static const uint8_t end[6]   = { 0x1b, '[', '2', '0', '1', '~' };
  size_t r = 0, w = 0;
  while (r < n) {
    if (r + 6 <= n &&
        (memcmp(buf + r, begin, 6) == 0 || memcmp(buf + r, end, 6) == 0)) {
      r += 6;
    } else {
      buf[w++] = buf[r++];
    }
  }
  return w;
}

static bool rgb_eq(GhosttyColorRgb a, GhosttyColorRgb b) {
  return a.r == b.r && a.g == b.g && a.b == b.b;
}

static bool attrs_eq(const RowCtx *ctx, bool bold, bool italic, int underline,
                     bool has_fg, GhosttyColorRgb fg,
                     bool has_bg, GhosttyColorRgb bg) {
  if (ctx->bold != bold || ctx->italic != italic || ctx->underline != underline)
    return false;
  if (ctx->has_fg != has_fg || (has_fg && !rgb_eq(ctx->fg, fg)))
    return false;
  if (ctx->has_bg != has_bg || (has_bg && !rgb_eq(ctx->bg, bg)))
    return false;
  return true;
}

static void emit_attrs(bool bold, bool italic, int underline,
                       bool has_fg, GhosttyColorRgb fg,
                       bool has_bg, GhosttyColorRgb bg) {
  printf("\033[0m");
  if (bold) printf("\033[1m");
  if (italic) printf("\033[3m");
  if (underline != GHOSTTY_SGR_UNDERLINE_NONE) printf("\033[4m");
  if (has_fg) printf("\033[38;2;%d;%d;%dm", fg.r, fg.g, fg.b);
  if (has_bg) printf("\033[48;2;%d;%d;%dm", bg.r, bg.g, bg.b);
}

static void append_cp(RowCtx *ctx, uint32_t cp) {
  char tmp[4];
  size_t len;
  if      (cp < 0x80)    { tmp[0] = cp; len = 1; }
  else if (cp < 0x800)   { tmp[0] = 0xC0|(cp>>6);  tmp[1] = 0x80|(cp&0x3F); len = 2; }
  else if (cp < 0x10000) { tmp[0] = 0xE0|(cp>>12); tmp[1] = 0x80|((cp>>6)&0x3F);  tmp[2] = 0x80|(cp&0x3F); len = 3; }
  else                   { tmp[0] = 0xF0|(cp>>18);  tmp[1] = 0x80|((cp>>12)&0x3F); tmp[2] = 0x80|((cp>>6)&0x3F); tmp[3] = 0x80|(cp&0x3F); len = 4; }
  if (ctx->run_len + len <= sizeof(ctx->run))
    memcpy(ctx->run + ctx->run_len, tmp, len), ctx->run_len += len;
}

static void row_flush(RowCtx *ctx) {
  if (ctx->run_len) { fwrite(ctx->run, 1, ctx->run_len, stdout); ctx->run_len = 0; }
  if (ctx->has_attrs) { printf("\033[0m"); ctx->has_attrs = false; }
}

int main(void) {
  setvbuf(stdout, NULL, _IOFBF, 65536);

  struct winsize ws;
  ioctl(STDIN_FILENO, TIOCGWINSZ, &ws);

  GhosttyTerminal terminal;
  GhosttyTerminalOptions opts = {
    .cols = ws.ws_col,
    .rows = ws.ws_row,
    .max_scrollback = 1000,
  };
  assert(ghostty_terminal_new(NULL, &terminal, opts) == GHOSTTY_SUCCESS);

  GhosttyRenderState rs;
  assert(ghostty_render_state_new(NULL, &rs) == GHOSTTY_SUCCESS);

  GhosttyRenderStateRowIterator iter;
  assert(ghostty_render_state_row_iterator_new(NULL, &iter) == GHOSTTY_SUCCESS);

  GhosttyRenderStateRowCells cells;
  assert(ghostty_render_state_row_cells_new(NULL, &cells) == GHOSTTY_SUCCESS);

  int master;
  pid_t pid = forkpty(&master, NULL, NULL, &ws);
  assert(pid >= 0);

  if (pid == 0) {
    execl("/bin/sh", "sh", "-c",
          "stty -nl sane iutf8 erase ^? >/dev/null && exec bash",
          NULL);
    _exit(1);
  }

  struct termios orig;
  tcgetattr(STDIN_FILENO, &orig);
  struct termios raw = orig;
  cfmakeraw(&raw);
  tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);

  signal(SIGWINCH, on_winch);

  printf("\033[2J\033[H");
  fflush(stdout);

  uint8_t buf[4096];
  struct pollfd pfds[2] = {
    { .fd = STDIN_FILENO, .events = POLLIN },
    { .fd = master,       .events = POLLIN },
  };
  for (;;) {
    if (poll(pfds, 2, -1) < 0 && !g_winch) break;
    if (g_winch) {
      g_winch = 0;
      ioctl(STDIN_FILENO, TIOCGWINSZ, &ws);
      ioctl(master, TIOCSWINSZ, &ws);
      assert(ghostty_terminal_resize(terminal, ws.ws_col, ws.ws_row) == GHOSTTY_SUCCESS);
      assert(ghostty_render_state_update(rs, terminal) == GHOSTTY_SUCCESS);
    }
    if (pfds[0].revents & POLLIN) {
      ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
      if (n <= 0) break;
      bool in_viewport = false;
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_HAS_VALUE, &in_viewport);
      int32_t scroll_delta = 0;
      /* PgUp: ESC [ 5 ~ */
      if (n == 4 && buf[0] == 0x1b && buf[1] == '[' && buf[2] == '5' && buf[3] == '~') {
        uint16_t rows = 0;
        ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);
        scroll_delta = -(int32_t)rows;
      /* PgDn: ESC [ 6 ~ */
      } else if (n == 4 && buf[0] == 0x1b && buf[1] == '[' && buf[2] == '6' && buf[3] == '~') {
        uint16_t rows = 0;
        ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);
        scroll_delta = (int32_t)rows;
      /* Up arrow: ESC [ A — scroll when in history */
      } else if (!in_viewport && n == 3 && buf[0] == 0x1b && buf[1] == '[' && buf[2] == 'A') {
        scroll_delta = -1;
      /* Down arrow: ESC [ B — scroll when in history */
      } else if (!in_viewport && n == 3 && buf[0] == 0x1b && buf[1] == '[' && buf[2] == 'B') {
        scroll_delta = 1;
      } else {
        if (!in_viewport) {
          GhosttyTerminalScrollViewport sv = { .tag = GHOSTTY_SCROLL_VIEWPORT_BOTTOM };
          ghostty_terminal_scroll_viewport(terminal, sv);
          assert(ghostty_render_state_update(rs, terminal) == GHOSTTY_SUCCESS);
        }
        write(master, buf, n);
      }
      if (scroll_delta) {
        GhosttyTerminalScrollViewport sv = {
          .tag = GHOSTTY_SCROLL_VIEWPORT_DELTA,
          .value = { .delta = scroll_delta },
        };
        ghostty_terminal_scroll_viewport(terminal, sv);
        assert(ghostty_render_state_update(rs, terminal) == GHOSTTY_SUCCESS);
      }
    }
    if (pfds[1].revents & POLLIN) {
      struct timespec deadline;
      clock_gettime(CLOCK_MONOTONIC, &deadline);
      deadline.tv_nsec += 8000000;
      if (deadline.tv_nsec >= 1000000000) { deadline.tv_sec++; deadline.tv_nsec -= 1000000000; }
      do {
        ssize_t n = read(master, buf, sizeof(buf));
        if (n <= 0) goto done;
        n = (ssize_t)strip_bracketed_paste(buf, (size_t)n);
        if (n > 0) ghostty_terminal_vt_write(terminal, buf, (size_t)n);
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        if (now.tv_sec > deadline.tv_sec ||
            (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) break;
      } while (poll(&pfds[1], 1, 0) > 0);
      assert(ghostty_render_state_update(rs, terminal) == GHOSTTY_SUCCESS);
    }
    GhosttyRenderStateDirty d = GHOSTTY_RENDER_STATE_DIRTY_FALSE;
    ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_DIRTY, &d);
    if (d != GHOSTTY_RENDER_STATE_DIRTY_FALSE) {
      uint16_t cols = 0, rows = 0;
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_COLS, &cols);
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_ROWS, &rows);
      (void)rows;
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &iter);
      uint16_t y = 0;
      while (ghostty_render_state_row_iterator_next(iter)) {
        bool dirty_row = false;
        ghostty_render_state_row_get(iter, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY, &dirty_row);
        if (!dirty_row) { y++; continue; }
        printf("\033[%d;1H\033[2K", y + 1);
        ghostty_render_state_row_get(iter, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &cells);
        RowCtx ctx = { .cols = cols };
        uint16_t x = 0;
        while (ghostty_render_state_row_cells_next(cells)) {
          GhosttyCell raw_cell = 0;
          ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw_cell);
          int wide = GHOSTTY_CELL_WIDE_NARROW;
          ghostty_cell_get(raw_cell, GHOSTTY_CELL_DATA_WIDE, &wide);
          if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) {
            x++;
            continue;
          }
          uint32_t cp = 0;
          ghostty_cell_get(raw_cell, GHOSTTY_CELL_DATA_CODEPOINT, &cp);
          GhosttyStyle style = GHOSTTY_INIT_SIZED(GhosttyStyle);
          ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style);
          bool has_fg = false;
          GhosttyColorRgb fg = {0};
          bool has_bg = false;
          GhosttyColorRgb bg = {0};
          has_fg = (ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_FG_COLOR, &fg) == GHOSTTY_SUCCESS);
          has_bg = (ghostty_render_state_row_cells_get(cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_BG_COLOR, &bg) == GHOSTTY_SUCCESS);
          if (cp == 0 && !has_bg) { x++; continue; }
          if (cp == 0) cp = ' ';
          if (x > ctx.x) {
            if (ctx.run_len) { fwrite(ctx.run, 1, ctx.run_len, stdout); ctx.run_len = 0; }
            if (ctx.has_attrs) { printf("\033[0m"); ctx.has_attrs = false; }
            printf("\033[%dC", x - ctx.x);
          }
          if (!ctx.has_attrs || !attrs_eq(&ctx, style.bold, style.italic, style.underline,
                                          has_fg, fg, has_bg, bg)) {
            if (ctx.run_len) { fwrite(ctx.run, 1, ctx.run_len, stdout); ctx.run_len = 0; }
            emit_attrs(style.bold, style.italic, style.underline, has_fg, fg, has_bg, bg);
            ctx.has_attrs = true;
            ctx.bold = style.bold; ctx.italic = style.italic; ctx.underline = style.underline;
            ctx.has_fg = has_fg; ctx.fg = fg; ctx.has_bg = has_bg; ctx.bg = bg;
          }
          append_cp(&ctx, cp);
          ctx.x = x + (wide == GHOSTTY_CELL_WIDE_WIDE ? 2 : 1);
          x++;
        }
        row_flush(&ctx);
        bool false_val = false;
        ghostty_render_state_row_set(iter, GHOSTTY_RENDER_STATE_ROW_OPTION_DIRTY, &false_val);
        y++;
      }
      bool in_viewport = false, cursor_visible = false;
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_HAS_VALUE, &in_viewport);
      ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_CURSOR_VISIBLE, &cursor_visible);
      if (in_viewport && cursor_visible) {
        uint16_t cx = 0, cy = 0;
        ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_X, &cx);
        ghostty_render_state_get(rs, GHOSTTY_RENDER_STATE_DATA_CURSOR_VIEWPORT_Y, &cy);
        printf("\033[?25h\033[%d;%dH", cy + 1, cx + 1);
      } else {
        printf("\033[?25l");
      }
      fflush(stdout);
      GhosttyRenderStateDirty dirty_false = GHOSTTY_RENDER_STATE_DIRTY_FALSE;
      ghostty_render_state_set(rs, GHOSTTY_RENDER_STATE_OPTION_DIRTY, &dirty_false);
    }
    if (pfds[1].revents & (POLLHUP | POLLERR)) break;
  }
done:
  tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig);
  close(master);
  waitpid(pid, NULL, 0);
  ghostty_render_state_row_cells_free(cells);
  ghostty_render_state_row_iterator_free(iter);
  ghostty_render_state_free(rs);
  ghostty_terminal_free(terminal);
  return 0;
}
