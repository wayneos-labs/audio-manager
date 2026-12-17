#include "ui.h"
#include "app.h"
#include "audio.h"
#include "eq.h"
#include "smart.h"
#include <math.h>
#include <stdarg.h>
#include <string.h>

/* Catppuccin Mocha; base shades tinted plum (studio) */
#define C_BG     0x1c1424
#define C_SURF   0x2f2139
#define C_SEL    0x473354
#define C_BORDER 0x695078
#define C_TEXT   0xcdd6f4
#define C_SUB    0xa6adc8
#define C_DIM    0x6c7086
#define C_BLUE   0x89b4fa
#define C_GREEN  0xa6e3a1
#define C_YELLOW 0xf9e2af
#define C_RED    0xf38ba8
#define C_MAUVE  0xcba6f7
#define C_TEAL   0x94e2d5
#define C_PEACH  0xfab387
#define C_HOVER  0x3a2a46

static struct notcurses *nc;
static struct ncplane *P;

static int eq_focus = -1; /* equalizer band for +/-, -1 = none */
static gboolean select_entry(int index);

/* focused channel for per-channel volume, tied to the entry it was chosen on */
static int ch_focus = -1;
static AuKind ch_kind;
static guint32 ch_index;

static guint32 sel_id;   /* selected entry's index, follows it across list changes */
static gboolean have_sel;
static int sel_idx;
static int scroll;
static int view;
static char *search;
static const char *view_names[] = {"Playback", "Recording", "Outputs", "Inputs", "Cards"};

typedef enum { M_MENU, M_PROMPT, M_INFO } ModalKind;

typedef struct {
  ModalKind kind;
  char *title, *text, *tag;
  GPtrArray *items;
  int sel;
  GString *input;
  gboolean numeric;
  MenuCb mcb;
  PromptCb pcb;
  gpointer ud;
  GDestroyNotify free_ud;
} Modal;

static GPtrArray *modals;

/* Mouse: clickable regions are registered while drawing each frame. */
/* HIT_VOL: volume bar of a list row; HIT_DVOL / HIT_DBAL / HIT_DCH: volume bar,
 * balance track and per-channel bars in the details panel (act on the
 * selected entry; HIT_DCH's value is the channel) */
typedef enum { HIT_KEY, HIT_ROW, HIT_VOL, HIT_DVOL, HIT_DBAL, HIT_DCH, HIT_EQ, HIT_ITEM, HIT_MODAL, HIT_SCROLL } HitKind;
/* HIT_EQ: equalizer band slider (value = band) */

typedef struct {
  int y, x, h, w;
  HitKind kind;
  int value;        /* key code, list index or menu item index */
  int bar_x, bar_w; /* sliders: the part that maps to a value */
} Hit;

static GArray *hits;
static int mouse_y = -1, mouse_x = -1;
static gboolean mouse_inert; /* a modal covers the screen: no hover below it */
static Hit last_hover;
/* Scrollable panels: top = first visible content row, len = content rows,
 * view = visible rows starting at screen row y; x/w = panel, bar_x = scrollbar. */
typedef struct {
  int top, len, view;
  int y, x, w, bar_x;
  gboolean follow; /* stick to the end (event log) */
} Scroll;
enum { SC_LIST, SC_DETAILS, SC_LOG, N_SC };
static Scroll scrolls[N_SC] = {[SC_LOG] = {.follow = TRUE}};
static Scroll *sb_drag; /* scrollbar being dragged */
/* details content is drawn with a row offset, clipped to the visible rows */
static int clip_top = G_MININT, clip_bot = G_MAXINT, y_shift;
static int det_kind = -1; /* entry shown in the details (kind + index) */
static guint32 det_index;
static gboolean have_hover;
static gboolean button_down;
static gboolean sliding; /* left button held on a slider */
static gint64 last_button; /* monotonic time of the last button event */
static Hit slide_hit;
static AuKind slide_kind; /* entry being changed: the list may reorder meanwhile */
static guint32 slide_index;

/* ---------- drawing primitives ---------- */

static int char_w(gunichar c) {
  if (g_unichar_iszerowidth(c))
    return 0;
  return g_unichar_iswide(c) ? 2 : 1;
}

static int text_w(const char *s) {
  int w = 0;
  for (const char *p = s; p && *p; p = g_utf8_next_char(p))
    w += char_w(g_utf8_get_char(p));
  return w;
}

/* bytes of s that fit into cols columns */
static int fit(const char *s, int cols, int *width) {
  int w = 0;
  const char *p = s;
  while (*p) {
    int cw = char_w(g_utf8_get_char(p));
    if (w + cw > cols)
      break;
    w += cw;
    p = g_utf8_next_char(p);
  }
  if (width)
    *width = w;
  return p - s;
}

/* hits inside the scrolled details follow the row offset; off-screen ones are dropped */
static void hit_add(int y, int x, int h, int w, HitKind kind, int value) {
  y -= y_shift;
  if (y < clip_top || y >= clip_bot)
    return;
  Hit hit = {y, x, h, w, kind, value, 0, 0};
  g_array_append_val(hits, hit);
}

static void hit_slider(int y, int x, int w, HitKind kind, int value, int bar_x, int bar_w) {
  y -= y_shift;
  if (y < clip_top || y >= clip_bot)
    return;
  Hit hit = {y, x, 1, w, kind, value, bar_x, bar_w};
  g_array_append_val(hits, hit);
}

static gboolean hovered(int y, int x, int h, int w) {
  return !mouse_inert && mouse_y >= y && mouse_y < y + h && mouse_x >= x && mouse_x < x + w;
}

static const Hit *hit_at(int y, int x) {
  for (guint i = hits ? hits->len : 0; i > 0; i--) { /* topmost = registered last */
    const Hit *h = &g_array_index(hits, Hit, i - 1);
    if (y >= h->y && y < h->y + h->h && x >= h->x && x < h->x + h->w)
      return h;
  }
  return NULL;
}

static void bg(uint32_t c) { ncplane_set_bg_rgb(P, c); }
static void bold(gboolean on) { ncplane_set_styles(P, on ? NCSTYLE_BOLD : NCSTYLE_NONE); }

static int put(int y, int x, int maxw, uint32_t fg, const char *s) {
  if (!s || maxw <= 0)
    return 0;
  int w;
  int bytes = fit(s, maxw, &w);
  if (!bytes)
    return 0;
  y -= y_shift;
  if (y < clip_top || y >= clip_bot)
    return w;
  ncplane_set_fg_rgb(P, fg);
  ncplane_putnstr_yx(P, y, x, bytes, s);
  return w;
}

G_GNUC_PRINTF(5, 6)
static int putf(int y, int x, int maxw, uint32_t fg, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  g_autofree char *s = g_strdup_vprintf(fmt, ap);
  va_end(ap);
  return put(y, x, maxw, fg, s);
}

/* text that sends `key` when clicked; highlighted while hovered */
static int put_link(int y, int x, int maxw, uint32_t fg, uint32_t back, const char *s, uint32_t key) {
  int w = MIN(text_w(s), maxw);
  gboolean hov = hovered(y, x, 1, w);
  if (w > 0)
    hit_add(y, x, 1, w, HIT_KEY, key);
  bg(hov ? C_SEL : back);
  int n = put(y, x, maxw, hov ? C_TEXT : fg, s);
  bg(back);
  return n;
}

static void fill(int y, int x, int h, int w, uint32_t color) {
  bg(color);
  ncplane_set_fg_rgb(P, C_TEXT);
  for (int r = 0; r < h; r++)
    for (int c = 0; c < w; c++)
      ncplane_putchar_yx(P, y + r, x + c, ' ');
}

static void box(int y, int x, int h, int w, uint32_t fg, uint32_t back, const char *title, uint32_t tfg) {
  uint64_t ch = 0;
  ncchannels_set_fg_rgb(&ch, fg);
  ncchannels_set_bg_rgb(&ch, back);
  ncplane_cursor_move_yx(P, y, x);
  ncplane_rounded_box(P, 0, ch, y + h - 1, x + w - 1, 0);
  if (title) {
    bg(back);
    bold(TRUE);
    put(y, x + 2, w - 4, tfg, title);
    bold(FALSE);
  }
}

/* Volume bar over 0..AU_MAX_PERCENT (bar widths are multiples of 3, so
 * 100% falls on a cell boundary). Cells above 100% are peach when filled and
 * dashed when empty, so the boost zone stays visible. */
static void vol_bar(int y, int x, int w, int pct, gboolean mute) {
  int full = (MIN(pct, AU_MAX_PERCENT) * w + AU_MAX_PERCENT / 2) / AU_MAX_PERCENT;
  int unity = w * 100 / AU_MAX_PERCENT; /* cells up to 100% */
  for (int i = 0; i < w; i++) {
    gboolean boost = i >= unity;
    if (i < full)
      put(y, x + i, 1, mute ? C_DIM : boost ? C_PEACH : C_GREEN, "━");
    else
      put(y, x + i, 1, C_BORDER, boost ? "╌" : "─");
  }
}

/* linear peak → 0..1 on a -60..0 dB scale */
static float level_frac(float v) {
  return v <= 0.001f ? 0 : CLAMP((20 * log10f(v) + 60) / 60, 0, 1);
}

/* horizontal level meter drawn like vol_bar(); green, yellow above -12 dB, red above -3 dB.
 * The peak-hold cell is the same line in bright white: the tip of the bar
 * while the level is at its peak, left behind when it falls back. */
static void meter(int y, int x, int w, float v, float peak) {
  int full = (int)(level_frac(v) * w + 0.5f);
  int hold = MAX((int)(level_frac(peak) * w + 0.5f), full) - 1; /* never inside the bar */
  for (int i = 0; i < w; i++) {
    float pos = (i + 1.0f) / w;
    uint32_t col = pos > 0.95f ? C_RED : pos > 0.8f ? C_YELLOW : C_GREEN;
    if (i == hold)
      put(y, x + i, 1, C_TEXT, "━"); /* peak hold */
    else
      put(y, x + i, 1, i < full ? col : C_BORDER, i < full ? "━" : "─");
  }
}

/* ---------- list ---------- */

static gboolean match(const char *s, const char *needle) {
  if (!s)
    return FALSE;
  g_autofree char *hay = g_utf8_casefold(s, -1);
  return strstr(hay, needle) != NULL;
}

static gboolean visible_entry(AuEntry *e) {
  if (e->monitor)
    return FALSE;
  if (!search)
    return TRUE;
  g_autofree char *needle = g_utf8_casefold(search, -1);
  return match(e->label, needle) || match(e->name, needle) || match(e->binary, needle);
}

static gint entry_cmp(gconstpointer a, gconstpointer b) {
  AuEntry *x = *(AuEntry **)a, *y = *(AuEntry **)b;
  if (x->role != y->role)
    return x->role ? -1 : 1; /* System sounds on top */
  if (au_is_default(x) != au_is_default(y))
    return au_is_default(x) ? -1 : 1;
  int c = g_utf8_collate(x->label, y->label);
  return c ? c : (int)x->index - (int)y->index;
}

static GPtrArray *visible(void) {
  GPtrArray *all = au_list(view);
  GPtrArray *out = g_ptr_array_new();
  for (guint i = 0; i < all->len; i++)
    if (visible_entry(all->pdata[i]))
      g_ptr_array_add(out, all->pdata[i]);
  g_ptr_array_sort(out, entry_cmp);
  return out;
}

static void select_idx(GPtrArray *list, int idx) {
  if (!list->len) {
    have_sel = FALSE;
    sel_idx = 0;
    return;
  }
  sel_idx = CLAMP(idx, 0, (int)list->len - 1);
  sel_id = ((AuEntry *)list->pdata[sel_idx])->index;
  have_sel = TRUE;
}

/* keeps the selection on the same entry while the list changes */
static int sync_sel(GPtrArray *list) {
  for (guint i = 0; have_sel && i < list->len; i++)
    if (((AuEntry *)list->pdata[i])->index == sel_id) {
      sel_idx = i;
      return i;
    }
  select_idx(list, sel_idx); /* entry vanished: keep position */
  return list->len ? sel_idx : -1;
}

AuEntry *ui_selected(void) {
  g_autoptr(GPtrArray) list = visible();
  int i = sync_sel(list);
  return i >= 0 ? list->pdata[i] : NULL;
}

void ui_move(int delta) {
  g_autoptr(GPtrArray) list = visible();
  int i = sync_sel(list);
  if (i >= 0)
    select_idx(list, i + delta);
  app_dirty();
}

int ui_eq_focus(void) {
  AuEntry *e = ui_selected();
  return e && g_strcmp0(e->name, EQ_SINK) == 0 ? eq_focus : -1;
}

void ui_cycle_eq(int dir) {
  AuEntry *e = ui_selected();
  if (!e || g_strcmp0(e->name, EQ_SINK) != 0)
    return;
  /* -1 (none) → first … last → none, both ways */
  eq_focus += dir;
  if (eq_focus >= EQ_BANDS)
    eq_focus = -1;
  else if (eq_focus < -1)
    eq_focus = EQ_BANDS - 1;
  app_dirty();
}

gboolean ui_select_name(AuKind k, const char *name) {
  ui_set_view(k);
  AuEntry *e = au_find_name(k, name);
  return e && select_entry((int)e->index);
}

int ui_channel_focus(void) {
  AuEntry *e = ui_selected();
  if (ch_focus < 0 || !e || e->kind != ch_kind || e->index != ch_index || ch_focus >= e->vol.channels)
    return -1;
  return ch_focus;
}

void ui_set_channel_focus(const AuEntry *e, int ch) {
  ch_focus = ch;
  ch_kind = e->kind;
  ch_index = e->index;
  app_dirty();
}

void ui_cycle_channel(void) {
  AuEntry *e = ui_selected();
  if (!e || !e->has_vol || e->vol.channels < 2)
    return;
  int f = ui_channel_focus() + 1; /* -1 (all) → 0 → … → last → all */
  ui_set_channel_focus(e, f >= e->vol.channels ? -1 : f);
}

void ui_set_view(int v) {
  int n = G_N_ELEMENTS(view_names);
  v = (v % n + n) % n;
  if (v != view) {
    view = v;
    have_sel = FALSE;
    sel_idx = scroll = 0;
  }
  app_dirty();
}

void ui_cycle_view(int dir) { ui_set_view(view + dir); }

/* selects the entry with this index in the current view; FALSE if it is gone */
static gboolean select_entry(int index) {
  g_autoptr(GPtrArray) list = visible();
  for (guint i = 0; i < list->len; i++)
    if ((int)((AuEntry *)list->pdata[i])->index == index) {
      select_idx(list, i);
      app_dirty();
      return TRUE;
    }
  return FALSE;
}

void ui_set_search(const char *s) {
  g_free(search);
  search = s && *s ? g_strdup(s) : NULL;
  app_dirty();
}

/* ---------- scrolling ---------- */

static void scroll_set(Scroll *s, int top) {
  s->top = CLAMP(top, 0, MAX(0, s->len - s->view));
  s->follow = s->top >= s->len - s->view;
}

/* thumb on the panel's right border; its size and position follow the view */
static void scrollbar(int id) {
  Scroll *s = &scrolls[id];
  if (s->len <= s->view || s->view < 1)
    return;
  int th = MAX(1, s->view * s->view / s->len);
  int ty = (s->view - th) * s->top / (s->len - s->view);
  gboolean hov = sb_drag == s || (!sb_drag && hovered(s->y, s->bar_x, s->view, 1));
  for (int i = ty; i < ty + th; i++)
    put(s->y + i, s->bar_x, 1, hov ? C_BLUE : C_SUB, "┃");
  hit_add(s->y, s->bar_x, s->view, 1, HIT_SCROLL, id);
}

/* scrollbar click/drag: content position for a screen row */
static int scroll_pos(Scroll *s, int row) {
  int r = CLAMP(row - s->y, 0, s->view - 1);
  return s->view > 1 ? r * MAX(0, s->len - s->view) / (s->view - 1) : 0;
}

static Scroll *scroll_at(int y, int x) {
  for (int i = 0; i < N_SC; i++) {
    Scroll *s = &scrolls[i];
    if (y >= s->y && y < s->y + s->view && x >= s->x && x < s->x + s->w)
      return s;
  }
  return NULL;
}

void ui_scroll_details(int delta) {
  Scroll *s = &scrolls[SC_DETAILS];
  scroll_set(s, s->top + delta);
  app_dirty();
}

#define VOL_W 18   /* bar + percentage column */
#define DBAR_W 18  /* details panel bars: 12 cells = 100%, 18 = 150% */
#define METER_W 10 /* level meter left of it */

/* row hits carry the entry index, not the list position: the list can change
 * between drawing and the click */
static void draw_row(int y, int x, int w, AuEntry *e, gboolean sel) {
  hit_add(y, x, 1, w, HIT_ROW, (int)e->index);
  uint32_t back = sel ? C_SEL : hovered(y, x, 1, w) ? C_HOVER : C_BG;
  fill(y, x, 1, w, back);
  bg(back);
  if (sel)
    put(y, x, 1, C_BLUE, "▌");
  gboolean def = au_is_default(e);
  if (def)
    put(y, x + 2, 1, C_GREEN, "●");

  int right = e->kind == AU_CARD ? MIN(w / 2, 32) : METER_W + 1 + VOL_W;
  int nw = w - 4 - right - 1;
  bold(def);
  int n = put(y, x + 4, nw, e->corked ? C_SUB : C_TEXT, e->label);
  bold(FALSE);
  if (e->kind <= AU_RECORDING && e->name && !g_str_equal(e->name, e->label))
    putf(y, x + 4 + n, nw - n, C_DIM, " · %s", e->name);

  int rx = x + w - right;
  if (e->kind == AU_CARD) {
    const char *p = au_option_desc(e, e->active);
    int pw = MIN(text_w(p), right);
    put(y, x + w - pw - 1, pw, C_SUB, p);
    return;
  }
  meter(y, rx, METER_W, au_level(e), au_peak(e));
  rx += METER_W + 1;
  if (e->has_vol) {
    hit_slider(y, rx, VOL_W, HIT_VOL, (int)e->index, rx, 12); /* click/drag/wheel change the volume */
    vol_bar(y, rx, 12, au_percent(e), e->mute);
    if (e->mute)
      put(y, rx + 13, 5, C_RED, "mute");
    else
      putf(y, rx + 13, 5, au_percent(e) > 100 ? C_PEACH : C_TEXT, "%3d%%", au_percent(e));
  }
}

static void draw_list(int y, int x, int h, int w) {
  g_autoptr(GPtrArray) list = visible();
  int n = list->len;
  GString *t = g_string_new(NULL);
  g_string_printf(t, " %s %d ", view_names[view], n);
  if (search)
    g_string_append_printf(t, "· /%s ", search);
  g_autofree char *title = g_string_free(t, FALSE);
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, NULL, 0);
  bold(TRUE);
  put_link(y, x + 2, w - 4, C_BLUE, C_BG, title, NCKEY_TAB);
  bold(FALSE);

  int inner = h - 3;
  bg(C_BG);
  put(y + 1, x + 2, w - 4, C_DIM, "   Name");
  if (view == AU_CARD) {
    put(y + 1, x + w - 1 - VOL_W, VOL_W, C_DIM, "Profile");
  } else {
    put(y + 1, x + w - 2 - VOL_W - METER_W, METER_W, C_DIM, "Level");
    put(y + 1, x + w - 1 - VOL_W, VOL_W, C_DIM, "Volume");
  }

  if (!n) {
    const char *msg = search ? "No matches — Esc: clear search"
                    : !au_ready() ? "Not connected to the sound server"
                    : view <= AU_RECORDING ? "No app is using audio right now" : "Nothing here";
    put(y + h / 2, x + MAX(2, (w - text_w(msg)) / 2), w - 4, C_DIM, msg);
    scrolls[SC_LIST].view = 0;
    return;
  }
  int sel = sync_sel(list);
  if (sel < scroll)
    scroll = sel;
  if (sel >= scroll + inner)
    scroll = sel - inner + 1;
  scroll = CLAMP(scroll, 0, MAX(0, n - inner));
  for (int i = 0; i < inner && scroll + i < n; i++)
    draw_row(y + 2 + i, x + 1, w - 2, list->pdata[scroll + i], scroll + i == sel);
  /* the list scrolls with the selection; its bar only shows and sets it */
  Scroll *s = &scrolls[SC_LIST];
  *s = (Scroll){.top = scroll, .len = n, .view = inner, .y = y + 2, .x = x, .w = w, .bar_x = x + w - 1};
  scrollbar(SC_LIST);
  if (n > inner) {
    bg(C_BG);
    putf(y + h - 1, x + w - 12, 10, C_DIM, " %d/%d ", sel + 1, n);
  }
}

/* ---------- details ---------- */

typedef struct {
  int y, x, w, bottom;
} Cursor;

static gboolean row_ok(Cursor *c) { return c->y < c->bottom; }

static void section(Cursor *c, const char *title) {
  if (c->y > 0 && row_ok(c))
    c->y++;
  if (!row_ok(c))
    return;
  bold(TRUE);
  put(c->y++, c->x, c->w, C_MAUVE, title);
  bold(FALSE);
}

static int label(Cursor *c, const char *l) {
  put(c->y, c->x + 1, 12, C_SUB, l);
  return c->x + 14;
}

static void kv(Cursor *c, const char *l, uint32_t col, const char *v) {
  if (!row_ok(c) || !v)
    return;
  int vx = label(c, l);
  put(c->y++, vx, c->w - 14, col, v);
}

static void level_row(Cursor *c, AuEntry *e) {
  if (!row_ok(c))
    return;
  int vx = label(c, "Level");
  float v = au_level(e);
  meter(c->y, vx, DBAR_W, v, au_peak(e));
  if (v > 0.001f)
    putf(c->y++, vx + DBAR_W + 1, c->w - 15 - DBAR_W, C_SUB, "%.1f dB", 20 * log10f(v));
  else
    put(c->y++, vx + DBAR_W + 1, c->w - 15 - DBAR_W, C_DIM, "silent");
}

static void balance_row(Cursor *c, AuEntry *e) {
  if (!au_can_balance(e) || !row_ok(c))
    return;
  int vx = label(c, "Balance");
  float b = au_balance(e);
  int pos = (int)lroundf((b + 1) / 2 * 18);
  hit_slider(c->y, vx, 23, HIT_DBAL, 0, vx + 2, 19);
  put(c->y, vx, 1, C_SUB, "L");
  for (int i = 0; i < 19; i++)
    put(c->y, vx + 2 + i, 1, i == pos ? C_BLUE : i == 9 ? C_DIM : C_BORDER, i == pos ? "●" : i == 9 ? "┼" : "─");
  put(c->y, vx + 22, 1, C_SUB, "R");
  int pct = (int)lroundf(fabsf(b) * 100);
  if (pct)
    putf(c->y++, vx + 25, c->w - 39, C_TEXT, "%d%% %s", pct, b < 0 ? "left" : "right");
  else
    put(c->y++, vx + 25, c->w - 39, C_DIM, "center");
}

static void volume_rows(Cursor *c, AuEntry *e) {
  level_row(c, e);
  if (!e->has_vol) {
    kv(c, "Volume", C_DIM, "fixed (not adjustable)");
    return;
  }
  if (row_ok(c)) {
    int vx = label(c, "Volume");
    int pct = au_percent(e);
    double db = pa_sw_volume_to_dB(pa_cvolume_max(&e->vol));
    hit_slider(c->y, vx, DBAR_W, HIT_DVOL, 0, vx, DBAR_W);
    vol_bar(c->y, vx, DBAR_W, pct, e->mute);
    if (db <= PA_DECIBEL_MININFTY)
      putf(c->y++, vx + DBAR_W + 1, c->w - 15 - DBAR_W, C_TEXT, "%d%%  -∞ dB", pct);
    else
      putf(c->y++, vx + DBAR_W + 1, c->w - 15 - DBAR_W, C_TEXT, "%d%%  %+.1f dB", pct, db);
  }
  kv(c, "Mute", e->mute ? C_RED : C_DIM, e->mute ? "✖ muted" : "– no");
  balance_row(c, e);
  if (e->vol.channels < 2)
    return;
  section(c, "Channels");
  int focus = ui_channel_focus();
  for (int i = 0; i < e->vol.channels && row_ok(c); i++) {
    gboolean f = i == focus;
    put(c->y, c->x, 1, C_BLUE, f ? "›" : " ");
    put(c->y, c->x + 1, 12, f ? C_TEXT : C_SUB, pa_channel_position_to_pretty_string(e->map.map[i]));
    int vx = c->x + 14, pct = au_channel_percent(e, i);
    hit_slider(c->y, vx, DBAR_W, HIT_DCH, i, vx, DBAR_W);
    vol_bar(c->y, vx, DBAR_W, pct, e->mute);
    putf(c->y++, vx + DBAR_W + 1, c->w - 15 - DBAR_W, f ? C_TEXT : C_SUB, "%d%%", pct);
  }
}

#define EQ_W 25 /* band slider: 12 cells each way = 1 dB per cell */

static void eq_rows(Cursor *c) {
  const char *preset = eq_preset_match();
  g_autofree char *title = g_strdup_printf("Equalizer · %s", preset ? preset : "custom");
  section(c, title);
  int focus = ui_eq_focus();
  for (int b = 0; b < EQ_BANDS && row_ok(c); b++) {
    gboolean f = b == focus;
    float g = eq_gain(b);
    int f_hz = eq_freqs[b];
    put(c->y, c->x, 1, C_BLUE, f ? "›" : " ");
    if (f_hz >= 1000)
      putf(c->y, c->x + 1, 12, f ? C_TEXT : C_SUB, "%6d kHz", f_hz / 1000);
    else
      putf(c->y, c->x + 1, 12, f ? C_TEXT : C_SUB, "%6d Hz", f_hz);
    int vx = c->x + 14, mid = EQ_W / 2;
    int pos = mid + (int)lroundf(g * mid / EQ_MAX_DB);
    hit_slider(c->y, vx, EQ_W, HIT_EQ, b, vx, EQ_W);
    for (int i = 0; i < EQ_W; i++) {
      gboolean lit = (i > mid && i <= pos) || (i < mid && i >= pos);
      put(c->y, vx + i, 1, i == pos && pos != mid ? C_BLUE : i == mid ? C_DIM : lit ? (g > 0 ? C_GREEN : C_PEACH) : C_BORDER,
          i == pos && pos != mid ? "●" : i == mid ? "┼" : lit ? "━" : "─");
    }
    putf(c->y++, vx + EQ_W + 1, c->w - 15 - EQ_W, f ? C_TEXT : C_SUB, "%+.1f dB", g);
  }
  if (eq_limiter() && eq_limiter_available()) {
    g_autofree char *lim = g_strdup_printf("on · ceiling %.1f dB · release %.0f ms", eq_limit_db(), eq_release_s() * 1000);
    kv(c, "Limiter", C_TEXT, lim);
  } else {
    kv(c, "Limiter", C_DIM, eq_limiter_available() ? "off (e menu)" : "not installed (swh-plugins)");
  }
  kv(c, "Keys", C_DIM, "[ ] band · +/- 1 dB · e menu");
}

static void options_rows(Cursor *c, AuEntry *e, const char *title) {
  if (!e->options->len)
    return;
  section(c, title);
  for (guint i = 0; i < e->options->len && row_ok(c); i++) {
    AuOption *o = e->options->pdata[i];
    gboolean act = e->active && g_str_equal(o->name, e->active);
    g_autofree char *s = g_strdup_printf("%s %s%s", act ? "●" : "○", o->desc, o->available ? "" : "  (unavailable)");
    put(c->y++, c->x + 1, c->w - 1, act ? C_GREEN : o->available ? C_TEXT : C_DIM, s);
  }
}

static void draw_details(int y, int x, int h, int w) {
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, " Details ", C_BLUE);
  AuEntry *e = ui_selected();
  if (!e) {
    put(y + 2, x + 3, w - 6, C_DIM, "Select an entry");
    scrolls[SC_DETAILS].view = 0;
    return;
  }
  Scroll *s = &scrolls[SC_DETAILS];
  if (det_kind != (int)e->kind || det_index != e->index) { /* new selection starts at the top */
    det_kind = e->kind;
    det_index = e->index;
    s->top = 0;
  }
  s->y = y + 1, s->x = x, s->w = w, s->bar_x = x + w - 1, s->view = h - 2;
  scroll_set(s, s->top); /* len is from the last frame */
  Cursor c = {.y = y + 1, .x = x + 2, .w = w - 4, .bottom = G_MAXINT};
  clip_top = y + 1, clip_bot = y + h - 1, y_shift = s->top;
  bg(C_BG);
  bold(TRUE);
  put(c.y++, c.x, c.w, C_TEXT, e->label);
  bold(FALSE);

  if (e->role) {
    kv(&c, "Covers", C_TEXT, e->name);
    kv(&c, "Stored in", C_SUB, "stream-restore (same as GNOME's \"Alert sounds\")");
    section(&c, "Volume");
    volume_rows(&c, e);
  } else if (e->kind <= AU_RECORDING) {
    kv(&c, "Media", C_TEXT, e->name);
    const char *dev = au_device_label(e);
    kv(&c, e->kind == AU_PLAYBACK ? "Output" : "Input", C_TEXT, dev ? dev : "?");
    kv(&c, "State", e->corked ? C_DIM : C_GREEN, e->corked ? "‖ paused" : "▶ running");
    section(&c, "Volume");
    volume_rows(&c, e);
    section(&c, "Process");
    if (e->binary) {
      g_autofree char *p = e->pid ? g_strdup_printf("%s  (pid %s)", e->binary, e->pid) : g_strdup(e->binary);
      kv(&c, "Binary", C_TEXT, p);
    }
  } else if (e->kind != AU_CARD) {
    if (e->desc && g_strcmp0(e->desc, e->label) != 0)
      kv(&c, "Device", C_SUB, e->desc); /* own name under the alias */
    kv(&c, "Name", C_SUB, e->name);
    kv(&c, "Default", au_is_default(e) ? C_GREEN : C_DIM, au_is_default(e) ? "● default" : "○ no");
    AuEntry *card = au_find(AU_CARD, e->device);
    if (card)
      kv(&c, "Card", C_TEXT, card->label);
    section(&c, "Volume");
    volume_rows(&c, e);
    options_rows(&c, e, "Ports");
    if (g_strcmp0(e->name, EQ_SINK) == 0)
      eq_rows(&c);
  } else {
    if (e->desc && g_strcmp0(e->desc, e->label) != 0)
      kv(&c, "Device", C_SUB, e->desc);
    kv(&c, "Name", C_SUB, e->name);
    kv(&c, "Profile", C_TEXT, au_option_desc(e, e->active));
    if (e->bluez)
      kv(&c, "Codec", e->codec ? C_TEXT : C_DIM, e->codec ? e->codec : "– (Enter → Bluetooth codec…)");
    options_rows(&c, e, "Profiles");
  }
  section(&c, "Technical");
  g_autofree char *idx = g_strdup_printf("#%u", e->index);
  kv(&c, "Index", C_SUB, idx);
  kv(&c, "Driver", C_SUB, e->driver);
  s->len = c.y - (y + 1);
  clip_top = G_MININT, clip_bot = G_MAXINT, y_shift = 0;
  scrollbar(SC_DETAILS);
}

/* ---------- header, log, footer ---------- */

static void draw_header(int cols) {
  fill(0, 0, 1, cols, C_SURF);
  bg(C_SURF);
  bold(TRUE);
  int x = put(0, 1, cols, C_BLUE, " ♪ Audio Manager ") + 1;
  bold(FALSE);
  x += put(0, x, cols - x, C_DIM, "v" APP_VERSION " ");
  for (guint i = 0; i < G_N_ELEMENTS(view_names); i++) {
    g_autofree char *v = g_strdup_printf(" %s ", view_names[i]);
    if ((int)i == view) {
      bold(TRUE);
      x += put(0, x, cols - x, C_MAUVE, v);
      bold(FALSE);
    } else {
      x += put_link(0, x, cols - x, C_SUB, C_SURF, v, '1' + i); /* keys 1-5 pick a view */
    }
  }
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autofree char *clock = g_date_time_format(now, "%H:%M:%S ");
  const char *srv = au_server();
  g_autofree char *status = srv ? g_strdup_printf("● %s   ", srv) : g_strdup("○ not connected   ");
  int sw = text_w(status), rw = text_w(clock);
  if (x + sw + rw < cols)
    put(0, cols - rw - sw, sw, srv ? C_GREEN : C_RED, status);
  if (x + rw < cols)
    put(0, cols - rw, rw, C_SUB, clock);
}

static void draw_log(int y, int x, int h, int w) {
  bg(C_BG);
  box(y, x, h, w, C_BORDER, C_BG, " Events ", C_BLUE);
  GQueue *q = app_logs();
  int lines = h - 2;
  Scroll *s = &scrolls[SC_LOG];
  s->len = q->length, s->view = lines, s->y = y + 1, s->x = x, s->w = w, s->bar_x = x + w - 1;
  scroll_set(s, s->follow ? s->len : s->top); /* follow: newest at the bottom */
  GList *l = g_queue_peek_nth_link(q, s->top);
  static const char *glyph[] = {"·", "✔", "⚠", "✖"};
  static const uint32_t col[] = {C_SUB, C_GREEN, C_YELLOW, C_RED};
  for (int row = 0; l && row < lines; l = l->next, row++) {
    LogEntry *e = l->data;
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(e->time / G_USEC_PER_SEC);
    g_autofree char *ts = g_date_time_format(t, "%H:%M:%S");
    int yy = y + 1 + row;
    put(yy, x + 2, 8, C_DIM, ts);
    put(yy, x + 11, 1, col[e->level], glyph[e->level]);
    put(yy, x + 13, w - 15, e->level == LOG_INFO ? C_TEXT : col[e->level], e->msg);
  }
  scrollbar(SC_LOG);
}

#define FOOTER_ROWS 3

/* all shortcuts as a table: each column holds three related keys */
static void draw_footer(int y, int cols) {
  static const struct { const char *key, *label; uint32_t code; } keys[][FOOTER_ROWS] = {
    {{"⏎", "menu", NCKEY_ENTER},     {"m", "mute", 'm'},           {"d", "default/move", 'd'}},
    {{"+", "louder", '+'},           {"-", "quieter", '-'},        {"c", "channel", 'c'}},
    {{"<", "left", '<'},             {">", "right", '>'},          {"p", "port/profile", 'p'}},
    {{"↑↓", "select", 0},            {"⇥", "view", NCKEY_TAB},     {"/", "search", '/'}},
    {{"e", "equalizer", 'e'},        {"P", "presets", 'P'},        {"v", "virtual", 'v'}},
    {{"J", "details ↓", 'J'},        {"K", "details ↑", 'K'},      {"n", "rename", 'n'}},
    {{"o", "settings", 'o'},         {"?", "help", '?'},           {"q", "quit", 'q'}},
  };
  enum { NCOLS = G_N_ELEMENTS(keys) };
  int width[NCOLS], total = 0, shown = 0;
  for (int c = 0; c < NCOLS; c++) {
    width[c] = 0;
    for (int r = 0; r < FOOTER_ROWS; r++)
      if (keys[c][r].key)
        width[c] = MAX(width[c], text_w(keys[c][r].key) + 1 + text_w(keys[c][r].label));
    if (1 + total + width[c] + 2 * shown > cols - 1)
      break; /* narrow terminal: drop trailing columns */
    total += width[c];
    shown++;
  }
  /* spread the spare room evenly between the columns */
  int gap = shown > 1 ? MAX(2, (cols - 2 - total) / (shown - 1)) : 2;

  fill(y, 0, FOOTER_ROWS, cols, C_SURF);
  bg(C_SURF);
  for (int c = 0, x = 1; c < shown; x += width[c] + gap, c++)
    for (int r = 0; r < FOOTER_ROWS; r++) {
      if (!keys[c][r].key)
        continue;
      int ew = text_w(keys[c][r].key) + 1 + text_w(keys[c][r].label);
      gboolean hov = keys[c][r].code && hovered(y + r, x - 1, 1, ew + 2);
      if (keys[c][r].code)
        hit_add(y + r, x - 1, 1, ew + 2, HIT_KEY, keys[c][r].code);
      if (hov)
        fill(y + r, x - 1, 1, ew + 2, C_SEL);
      bg(hov ? C_SEL : C_SURF);
      bold(TRUE);
      int kw = put(y + r, x, cols - x, C_BLUE, keys[c][r].key);
      bold(FALSE);
      put(y + r, x + kw + 1, cols - x - kw - 1, hov ? C_TEXT : C_SUB, keys[c][r].label);
      bg(C_SURF);
    }
}

/* ---------- modals ---------- */

static GPtrArray *wrap(const char *text, int width) {
  GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
  g_auto(GStrv) paras = g_strsplit(text ? text : "", "\n", -1);
  for (char **p = paras; text && *p; p++) {
    g_auto(GStrv) words = g_strsplit(*p, " ", -1);
    GString *line = g_string_new(NULL);
    for (char **w = words; *w; w++) {
      if (line->len && text_w(line->str) + 1 + text_w(*w) > width) {
        g_ptr_array_add(out, g_string_free(line, FALSE));
        line = g_string_new(NULL);
      }
      if (line->len)
        g_string_append_c(line, ' ');
      g_string_append(line, *w);
    }
    g_ptr_array_add(out, g_string_free(line, FALSE));
  }
  return out;
}

static void draw_modal(Modal *m, int rows, int cols) {
  int w = MAX(40, text_w(m->title) + 6);
  for (guint i = 0; m->items && i < m->items->len; i++)
    w = MAX(w, text_w(m->items->pdata[i]) + 8);
  g_auto(GStrv) paras = g_strsplit(m->text ? m->text : "", "\n", -1);
  for (char **p = paras; *p; p++)
    w = MAX(w, MIN(72, text_w(*p) + 6));
  w = MIN(w, cols - 4);
  g_autoptr(GPtrArray) lines = wrap(m->text, w - 6);
  int items = m->items ? (int)m->items->len : 0;
  int h = 2 + 1 + lines->len + (lines->len && (items || m->kind == M_PROMPT) ? 1 : 0) + items +
          (m->kind == M_PROMPT ? 2 : 0) + 2;
  h = MIN(h, rows - 2);
  int y = (rows - h) / 2, x = (cols - w) / 2;

  fill(y, x, h, w, C_SURF);
  hit_add(y, x, h, w, HIT_MODAL, 0);
  g_autofree char *title = g_strdup_printf(" %s ", m->title);
  box(y, x, h, w, C_BLUE, C_SURF, title, C_BLUE);
  bg(C_SURF);
  int yy = y + 2;
  for (guint i = 0; i < lines->len && yy < y + h - 2; i++)
    put(yy++, x + 3, w - 6, C_TEXT, lines->pdata[i]);
  if (lines->len && (items || m->kind == M_PROMPT))
    yy++;

  int first = 0, room = y + h - 2 - yy;
  if (items > room)
    first = CLAMP(m->sel - room + 1, 0, items - room);
  for (int i = first; i < items && yy < y + h - 2; i++, yy++) {
    gboolean s = i == m->sel;
    hit_add(yy, x + 2, 1, w - 4, HIT_ITEM, i);
    if (s) {
      fill(yy, x + 2, 1, w - 4, C_SEL);
      bold(TRUE);
    }
    bg(s ? C_SEL : C_SURF);
    put(yy, x + 3, 2, C_BLUE, s ? "›" : " ");
    put(yy, x + 5, w - 8, s ? C_TEXT : C_SUB, m->items->pdata[i]);
    bold(FALSE);
  }
  if (m->kind == M_PROMPT) {
    fill(yy, x + 3, 1, w - 6, C_BG);
    bg(C_BG);
    const char *in = m->input->str;
    int iw = text_w(in), avail = w - 8;
    const char *shown = in;
    while (iw > avail) { /* keep the tail visible */
      iw -= char_w(g_utf8_get_char(shown));
      shown = g_utf8_next_char(shown);
    }
    int n = put(yy, x + 4, avail, C_TEXT, shown);
    put(yy, x + 4 + n, 1, C_BLUE, "▏");
  }
  bg(C_SURF);
  const char *hint = m->kind == M_MENU ? "↑↓/click select  ⏎ ok  q cancel"
                   : m->kind == M_PROMPT ? "⏎ ok  esc cancel" : "any key closes";
  put(y + h - 2, x + w - text_w(hint) - 3, w - 4, C_DIM, hint);
}

static Modal *modal_new(ModalKind kind, const char *title, const char *text, const char *tag) {
  if (!modals)
    modals = g_ptr_array_new();
  Modal *m = g_new0(Modal, 1);
  m->kind = kind;
  m->title = g_strdup(title);
  m->text = g_strdup(text);
  m->tag = g_strdup(tag);
  g_ptr_array_add(modals, m);
  app_dirty();
  return m;
}

static void modal_free(Modal *m) {
  if (m->free_ud)
    m->free_ud(m->ud);
  g_free(m->title);
  g_free(m->text);
  g_free(m->tag);
  if (m->items)
    g_ptr_array_unref(m->items);
  if (m->input)
    g_string_free(m->input, TRUE);
  g_free(m);
}

/* removes m from the stack, runs its callback, frees it */
static void modal_close(Modal *m, int idx, const char *text) {
  if (m->kind == M_MENU && idx >= (int)m->items->len)
    idx = -1; /* stale click from before the menu changed */
  g_ptr_array_remove(modals, m);
  if (m->kind == M_MENU && m->mcb)
    m->mcb(idx, m->ud);
  else if (m->kind == M_PROMPT && m->pcb)
    m->pcb(text, m->ud);
  modal_free(m);
  app_dirty();
}

void ui_menu(const char *title, const char *text, char **items, int sel, const char *tag,
             MenuCb cb, gpointer ud, GDestroyNotify free_ud) {
  Modal *m = modal_new(M_MENU, title, text, tag);
  m->items = g_ptr_array_new_with_free_func(g_free);
  for (char **i = items; i && *i; i++)
    g_ptr_array_add(m->items, g_strdup(*i));
  m->sel = CLAMP(sel, 0, MAX(0, (int)m->items->len - 1));
  m->mcb = cb;
  m->ud = ud;
  m->free_ud = free_ud;
}

void ui_prompt(const char *title, const char *text, const char *initial, gboolean numeric,
               const char *tag, PromptCb cb, gpointer ud, GDestroyNotify free_ud) {
  Modal *m = modal_new(M_PROMPT, title, text, tag);
  m->input = g_string_new(initial);
  m->numeric = numeric;
  m->pcb = cb;
  m->ud = ud;
  m->free_ud = free_ud;
}

void ui_info(const char *title, const char *text, const char *tag) {
  modal_new(M_INFO, title, text, tag);
}

gboolean ui_set_text(const char *tag, const char *text) {
  for (guint i = 0; modals && i < modals->len; i++) {
    Modal *m = modals->pdata[i];
    if (m->tag && g_str_equal(m->tag, tag)) {
      g_free(m->text);
      m->text = g_strdup(text);
      app_dirty();
      return TRUE;
    }
  }
  return FALSE;
}

void ui_close_tag(const char *tag) {
  for (guint i = modals ? modals->len : 0; i > 0; i--) {
    Modal *m = modals->pdata[i - 1];
    if (m->tag && g_str_equal(m->tag, tag)) {
      modal_close(m, -1, NULL);
      i = modals->len + 1; /* stack may have changed in the callback */
    }
  }
}

gboolean ui_modal_active(void) {
  return modals && modals->len > 0;
}

void ui_modal_input(const ncinput *ni) {
  Modal *m = modals->pdata[modals->len - 1];
  uint32_t k = ni->id;
  gboolean enter = k == NCKEY_ENTER || k == '\n' || k == '\r';
  gboolean esc = k == NCKEY_ESC;

  switch (m->kind) {
  case M_INFO:
    modal_close(m, -1, NULL); /* any key */
    break;
  case M_MENU: {
    int n = m->items->len;
    if (k == NCKEY_UP || k == 'k')
      m->sel = (m->sel + n - 1) % MAX(n, 1);
    else if (k == NCKEY_DOWN || k == 'j' || k == NCKEY_TAB)
      m->sel = (m->sel + 1) % MAX(n, 1);
    else if (k == NCKEY_HOME)
      m->sel = 0;
    else if (k == NCKEY_END)
      m->sel = MAX(0, n - 1);
    else if (k >= '1' && k <= '9' && (int)(k - '1') < n)
      modal_close(m, k - '1', NULL);
    else if (enter && n)
      modal_close(m, m->sel, NULL);
    else if (esc || k == 'q' || k == NCKEY_LEFT || k == NCKEY_BACKSPACE || k == 0x7f)
      modal_close(m, -1, NULL);
    break;
  }
  case M_PROMPT:
    if (enter) {
      g_autofree char *t = g_strdup(m->input->str);
      modal_close(m, 0, t);
    } else if (esc || (ncinput_ctrl_p(ni) && (k == 'c' || k == 'C'))) {
      modal_close(m, -1, NULL);
    } else if (k == NCKEY_BACKSPACE || k == 0x7f || k == 0x08) {
      if (m->input->len) {
        const char *prev = g_utf8_find_prev_char(m->input->str, m->input->str + m->input->len);
        g_string_truncate(m->input, prev ? (gsize)(prev - m->input->str) : 0);
      }
    } else if (!nckey_synthesized_p(k) && k >= 0x20 && !ncinput_ctrl_p(ni)) {
      if (!m->numeric || g_ascii_isdigit(k))
        g_string_append_unichar(m->input, k);
    }
    break;
  }
  app_dirty();
}

/* ---------- mouse ---------- */

static gboolean same_hit(const Hit *a, const Hit *b) {
  return a->kind == b->kind && a->value == b->value && a->y == b->y && a->x == b->x;
}

/* sets volume or balance from a column on the slider being dragged; outside
 * the bar it clamps, so dragging past the ends gives 0% / 150% / full L/R */
static void slide_to(int x) {
  AuEntry *e = au_find(slide_kind, slide_index);
  const Hit *h = &slide_hit;
  if (!e)
    return;
  gboolean ok;
  if (h->kind == HIT_EQ) {
    int cell = CLAMP(x - h->bar_x, 0, h->bar_w - 1), mid = h->bar_w / 2;
    eq_focus = h->value;
    eq_set_gain(h->value, (float)(cell - mid) * EQ_MAX_DB / mid);
    return;
  }
  if (h->kind == HIT_DBAL) {
    int cell = CLAMP(x - h->bar_x, 0, h->bar_w - 1), mid = h->bar_w / 2;
    ok = au_set_balance(e, roundf((float)(cell - mid) / mid * 10) / 10);
  } else {
    /* cell i covers up to (i+1)/w of the full range; left of the bar is silence */
    int pct = x < h->bar_x ? 0 : MIN(x - h->bar_x + 1, h->bar_w) * AU_MAX_PERCENT / h->bar_w;
    pct = (pct + 2) / 5 * 5;
    ok = h->kind == HIT_DCH ? au_set_channel(e, h->value, pct) : au_set_volume(e, pct);
  }
  if (ok)
    smart_remember(e, NULL);
}

uint32_t ui_mouse(const ncinput *ni) {
  mouse_y = ni->y;
  mouse_x = ni->x;
  const Hit *h = hit_at(mouse_y, mouse_x);
  Modal *m = ui_modal_active() ? modals->pdata[modals->len - 1] : NULL;

  /* notcurses reports plain motion as NCKEY_MOTION/release, and motion with
   * a held button as repeated button presses: treat those as motion too */
  gboolean button = ni->id >= NCKEY_BUTTON1 && ni->id <= NCKEY_BUTTON3;
  if (button && ni->evtype == NCTYPE_RELEASE) {
    button_down = sliding = FALSE;
    sb_drag = NULL;
    return 0;
  }
  /* A held button repeats presses while moving. If a release got lost (button
   * let go outside the window) the next real click comes much later: don't
   * treat that as a drag of whatever was held before. */
  gint64 now = g_get_monotonic_time();
  if (button && now - last_button > G_USEC_PER_SEC) {
    button_down = sliding = FALSE;
    sb_drag = NULL;
  }
  if (button)
    last_button = now;
  gboolean drag = button && button_down;
  if (button)
    button_down = TRUE;
  if (drag && sliding) {
    slide_to(mouse_x);
    return 0;
  }
  if (!m && ni->id == NCKEY_BUTTON1 && (sb_drag || (!drag && h && h->kind == HIT_SCROLL))) {
    if (!sb_drag)
      sb_drag = &scrolls[h->value]; /* keeps tracking when the pointer leaves the bar */
    if (sb_drag == &scrolls[SC_LIST]) { /* the list follows its selection */
      g_autoptr(GPtrArray) list = visible();
      int r = CLAMP(mouse_y - sb_drag->y, 0, sb_drag->view - 1);
      select_idx(list, sb_drag->view > 1 ? r * ((int)list->len - 1) / (sb_drag->view - 1) : 0);
    } else {
      scroll_set(sb_drag, scroll_pos(sb_drag, mouse_y));
    }
    app_dirty();
    return 0;
  }

  if (ni->id == NCKEY_MOTION || drag) {
    if (m && m->kind == M_MENU && h && h->kind == HIT_ITEM && m->sel != h->value)
      m->sel = h->value; /* hover selects menu items */
    if (have_hover != (h != NULL) || (h && !same_hit(h, &last_hover)))
      app_dirty();
    have_hover = h != NULL;
    if (h)
      last_hover = *h;
    return 0;
  }

  if (ni->id == NCKEY_SCROLL_UP || ni->id == NCKEY_SCROLL_DOWN) {
    int delta = ni->id == NCKEY_SCROLL_UP ? -1 : 1;
    if (!m && h && h->kind == HIT_VOL)
      return select_entry(h->value) ? (delta < 0 ? '+' : '-') : 0;
    if (!m && h && h->kind == HIT_DVOL)
      return delta < 0 ? '+' : '-';
    if (!m && h && h->kind == HIT_EQ) {
      eq_focus = h->value; /* the wheel steps this band */
      return delta < 0 ? '+' : '-';
    }
    if (!m && h && h->kind == HIT_DCH) {
      AuEntry *e = ui_selected();
      if (e)
        ui_set_channel_focus(e, h->value); /* the wheel steps this channel */
      return e ? (delta < 0 ? '+' : '-') : 0;
    }
    if (!m && h && h->kind == HIT_DBAL)
      return delta < 0 ? '>' : '<';
    Scroll *s = m ? NULL : scroll_at(mouse_y, mouse_x);
    if (s && s != &scrolls[SC_LIST]) { /* the list keeps moving its selection */
      scroll_set(s, s->top + delta * 2);
      app_dirty();
      return 0;
    }
    if (!m)
      return delta < 0 ? NCKEY_UP : NCKEY_DOWN;
    if (m->kind == M_MENU && m->items->len) {
      m->sel = (m->sel + delta + (int)m->items->len) % (int)m->items->len;
      app_dirty();
    }
    return 0;
  }

  gboolean left = ni->id == NCKEY_BUTTON1, right = ni->id == NCKEY_BUTTON3;
  if (m) {
    if (!left)
      return 0;
    if (h && h->kind == HIT_ITEM)
      modal_close(m, h->value, NULL);
    else if (!h || m->kind == M_INFO)
      modal_close(m, -1, NULL); /* click outside cancels */
    return 0;
  }
  if (!h || !(left || right))
    return 0;

  if (h->kind == HIT_KEY)
    return left ? (uint32_t)h->value : 0;
  if (h->kind == HIT_ROW || h->kind == HIT_VOL) {
    if (!select_entry(h->value))
      return 0; /* vanished since the last frame */
    if (right)
      return ' '; /* entry menu */
  }
  if (left && (h->kind == HIT_VOL || h->kind == HIT_DVOL || h->kind == HIT_DBAL || h->kind == HIT_DCH ||
               h->kind == HIT_EQ) &&
      mouse_x >= h->bar_x && mouse_x < h->bar_x + h->bar_w) {
    AuEntry *e = ui_selected();
    if (e) {
      sliding = TRUE;
      slide_hit = *h;
      slide_kind = e->kind;
      slide_index = e->index;
      slide_to(mouse_x);
    }
  }
  return 0;
}

/* ---------- lifecycle & render ---------- */

gboolean ui_init(void) {
  struct notcurses_options o = {.flags = NCOPTION_SUPPRESS_BANNERS};
  nc = notcurses_core_init(&o, NULL);
  if (!nc)
    return FALSE;
  P = notcurses_stdplane(nc);
  uint64_t ch = 0;
  ncchannels_set_fg_rgb(&ch, C_TEXT);
  ncchannels_set_bg_rgb(&ch, C_BG);
  ncplane_set_base(P, " ", 0, ch);
  notcurses_mice_enable(nc, NCMICE_MOVE_EVENT | NCMICE_BUTTON_EVENT);
  hits = g_array_new(FALSE, FALSE, sizeof(Hit));
  return TRUE;
}

void ui_stop(void) {
  if (nc)
    notcurses_stop(nc);
  nc = NULL;
}

int ui_input_fd(void) { return notcurses_inputready_fd(nc); }

int ui_next_input(ncinput *ni) {
  uint32_t id = notcurses_get_nblock(nc, ni);
  return id == (uint32_t)-1 ? -1 : id != 0;
}

gboolean ui_animating(void) { return au_metering(); }

void ui_render(void) {
  unsigned rows, cols;
  ncplane_dim_yx(P, &rows, &cols);
  ncplane_set_styles(P, NCSTYLE_NONE);
  bg(C_BG);
  ncplane_erase(P);
  g_array_set_size(hits, 0);
  mouse_inert = ui_modal_active();

  if (rows < 20 || cols < 72) {
    put(rows / 2, 2, cols - 4, C_YELLOW, "Terminal too small (need 72×20)");
    notcurses_render(nc);
    return;
  }
  int log_h = MAX(6, (int)rows / 4);
  int main_h = rows - 1 - FOOTER_ROWS - log_h;
  int left_w = CLAMP((int)cols * 11 / 20, 44, (int)cols - 38);

  draw_header(cols);
  draw_list(1, 0, main_h, left_w);
  draw_details(1, left_w, main_h, cols - left_w);
  draw_log(1 + main_h, 0, log_h, cols);
  draw_footer(rows - FOOTER_ROWS, cols);
  if (ui_modal_active()) {
    g_array_set_size(hits, 0); /* only the modal is clickable */
    mouse_inert = FALSE;
  }
  for (guint i = 0; modals && i < modals->len; i++)
    draw_modal(modals->pdata[i], rows, cols);
  notcurses_render(nc);
}
