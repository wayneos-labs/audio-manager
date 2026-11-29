#include "app.h"
#include "audio.h"
#include "config.h"
#include "eq.h"
#include "preset.h"
#include "pw.h"
#include "smart.h"
#include "tray.h"
#include "wp.h"
#include "ui.h"
#include <gio/gio.h>
#include <glib-unix.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

#define MAX_LOG 300

static GMainLoop *loop;
static GQueue logs = G_QUEUE_INIT;
static gboolean dirty = TRUE;
static FILE *log_file;

/* events.log next to other user state; rotated once it exceeds 1 MiB */
static const char *log_tag = "";

void log_open(const char *mode) {
  if (g_str_equal(mode, "tray"))
    log_tag = "tray: ";
  g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "audio-manager", NULL);
  g_autofree char *path = g_build_filename(dir, "events.log", NULL);
  g_autofree char *old = g_strconcat(path, ".1", NULL);
  GStatBuf st;
  if (g_mkdir_with_parents(dir, 0700) != 0)
    return;
  if (g_stat(path, &st) == 0 && st.st_size > (1 << 20))
    g_rename(path, old);
  log_file = g_fopen(path, "a");
  if (log_file) {
    setvbuf(log_file, NULL, _IOLBF, 0);
    fprintf(log_file, "---- session start (pid %d, %s) ----\n", (int)getpid(), mode);
  }
}

/* ---------- app services ---------- */

void app_log(LogLevel level, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  LogEntry *e = g_new0(LogEntry, 1);
  e->time = g_get_real_time();
  e->level = level;
  e->msg = g_strdup_vprintf(fmt, ap);
  va_end(ap);
  if (log_file) {
    static const char *names[] = {"INFO", "OK", "WARN", "ERROR"};
    g_autoptr(GDateTime) t = g_date_time_new_from_unix_local(e->time / G_USEC_PER_SEC);
    g_autofree char *ts = g_date_time_format(t, "%F %T");
    fprintf(log_file, "%s %-5s %s%s\n", ts, names[level], log_tag, e->msg);
  }
  g_queue_push_tail(&logs, e);
  while (logs.length > MAX_LOG) {
    LogEntry *old = g_queue_pop_head(&logs);
    g_free(old->msg);
    g_free(old);
  }
  dirty = TRUE;
}

GQueue *app_logs(void) { return &logs; }
static void (*dirty_fn)(void);
void app_on_dirty(void (*fn)(void)) { dirty_fn = fn; }

void app_dirty(void) {
  dirty = TRUE;
  if (dirty_fn)
    dirty_fn();
}
void app_quit(void) { g_main_loop_quit(app_main_loop()); }

GMainLoop *app_main_loop(void) {
  if (!loop)
    loop = g_main_loop_new(NULL, FALSE);
  return loop;
}

/* ---------- generic action menu context ---------- */

typedef struct {
  AuKind kind;
  guint32 index;   /* entry the menu acts on */
  GArray *acts;    /* int action ids, parallel to the menu items */
  GPtrArray *args; /* optional string per item (port, profile, device index) */
  char *extra;     /* state carried into a follow-up menu */
} MenuCtx;

static MenuCtx *ctx_new(const AuEntry *e) {
  MenuCtx *c = g_new0(MenuCtx, 1);
  c->kind = e->kind;
  c->index = e->index;
  c->acts = g_array_new(FALSE, FALSE, sizeof(int));
  c->args = g_ptr_array_new_with_free_func(g_free);
  return c;
}

/* menu not tied to an entry */
static MenuCtx *ctx_plain(const char *extra) {
  MenuCtx *c = g_new0(MenuCtx, 1);
  c->kind = AU_NKINDS;
  c->acts = g_array_new(FALSE, FALSE, sizeof(int));
  c->args = g_ptr_array_new_with_free_func(g_free);
  c->extra = g_strdup(extra);
  return c;
}

static void ctx_free(MenuCtx *c) {
  g_free(c->extra);
  g_array_unref(c->acts);
  g_ptr_array_unref(c->args);
  g_free(c);
}

static void ctx_add(MenuCtx *c, GPtrArray *labels, int act, const char *arg, const char *fmt, ...) G_GNUC_PRINTF(5, 6);
static void ctx_add(MenuCtx *c, GPtrArray *labels, int act, const char *arg, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  g_ptr_array_add(labels, g_strdup_vprintf(fmt, ap));
  va_end(ap);
  g_array_append_val(c->acts, act);
  g_ptr_array_add(c->args, g_strdup(arg));
}

static void ctx_show(MenuCtx *c, GPtrArray *labels, const char *title, const char *text, int sel, MenuCb cb) {
  g_ptr_array_add(labels, NULL);
  ui_menu(title, text, (char **)labels->pdata, sel, NULL, cb, c, (GDestroyNotify)ctx_free);
  g_ptr_array_unref(labels);
}

/* entry the menu was opened for, if it still exists */
static AuEntry *ctx_entry(MenuCtx *c) { return au_find(c->kind, c->index); }

/* ---------- virtual devices ---------- */

/* value of key=... in module arguments (quoted values not needed here) */
/* value of key=... in module arguments; plain, "double" or 'single' quoted */
static char *mod_arg(const char *args, const char *key) {
  g_autofree char *needle = g_strconcat(key, "=", NULL);
  for (const char *p = strstr(args, needle); p; p = strstr(p + 1, needle))
    if (p == args || p[-1] == ' ') {
      p += strlen(needle);
      if (*p == '"' || *p == '\'') {
        const char *end = strchr(p + 1, *p);
        return end ? g_strndup(p + 1, end - p - 1) : g_strdup(p + 1);
      }
      return g_strndup(p, strcspn(p, " "));
    }
  return NULL;
}

/* device names go into module arguments in double quotes */
static gboolean arg_safe(const char *s) {
  return s && !strpbrk(s, "\"'\\");
}

static const char *label_of(AuKind k, const char *name) {
  AuEntry *e = au_find_name(k, name);
  return e ? e->label : name ? name : "?";
}

/* human description of one of our module types, NULL for others */
static char *mod_desc(const AuModule *m) {
  if (g_str_equal(m->name, "module-combine-sink")) {
    g_autofree char *slaves = mod_arg(m->args, "slaves");
    g_auto(GStrv) parts = slaves ? g_strsplit(slaves, ",", -1) : NULL;
    int n = parts ? (int)g_strv_length(parts) : 0;
    return n ? g_strdup_printf("Combined output (%d outputs)", n) : g_strdup("Combined output");
  }
  if (g_str_equal(m->name, "module-loopback")) {
    g_autofree char *src = mod_arg(m->args, "source"), *sink = mod_arg(m->args, "sink");
    return g_strdup_printf("Loopback %s → %s", src ? label_of(AU_INPUT, src) : "default input",
                           sink ? label_of(AU_OUTPUT, sink) : "default output");
  }
  if (g_str_equal(m->name, "module-echo-cancel")) {
    g_autofree char *src = mod_arg(m->args, "source_master");
    return g_strdup_printf("Noise suppression on %s", src ? label_of(AU_INPUT, src) : "default input");
  }
  return NULL;
}

/* labels go into module arguments: keep them free of quotes */
static char *clean(const char *s) {
  char *r = g_strdup(s);
  g_strdelimit(r, "'\"\\", ' ');
  return r;
}

static void create_combined(void) {
  GPtrArray *outs = au_list(AU_OUTPUT);
  GString *slaves = g_string_new(NULL);
  int n = 0;
  for (guint i = 0; i < outs->len; i++) {
    AuEntry *o = outs->pdata[i];
    if (o->device == PA_INVALID_INDEX || !arg_safe(o->name))
      continue; /* hardware outputs only */
    g_string_append_printf(slaves, "%s%s", n++ ? "," : "", o->name);
  }
  if (n < 2) {
    app_log(LOG_WARN, "A combined output needs at least two outputs");
    g_string_free(slaves, TRUE);
    return;
  }
  g_autofree char *name = g_strdup_printf("am_combined_%" G_GINT64_FORMAT, g_get_real_time() / G_USEC_PER_SEC);
  g_autofree char *args = g_strdup_printf("sink_name=%s sink_properties='device.description=\"Combined output\"' "
                                          "slaves=\"%s\"", name, slaves->str);
  g_string_free(slaves, TRUE);
  if (au_load_module("module-combine-sink", args, "combined output", TRUE)) {
    smart_expect_default(name);
  }
}

static void loopback_sink_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  g_autofree char *args = g_strdup_printf("source=\"%s\" sink=\"%s\" latency_msec=50 "
                                          "source_output_properties='media.name=\"Loopback\"' "
                                          "sink_input_properties='media.name=\"Loopback\"'",
                                          c->extra, (char *)c->args->pdata[idx]);
  g_autofree char *what = g_strdup_printf("loopback %s → %s", label_of(AU_INPUT, c->extra),
                                          label_of(AU_OUTPUT, c->args->pdata[idx]));
  au_load_module("module-loopback", args, what, TRUE);
}

/* lists outputs or inputs (monitors too when asked) as a pick menu */
static void device_pick(AuKind k, gboolean monitors, const char *title, const char *text, const char *extra,
                        MenuCb cb) {
  MenuCtx *c = ctx_plain(extra);
  GPtrArray *l = g_ptr_array_new();
  GPtrArray *devs = au_list(k);
  for (guint i = 0; i < devs->len; i++) {
    AuEntry *d = devs->pdata[i];
    if ((d->monitor && !monitors) || !arg_safe(d->name))
      continue;
    ctx_add(c, l, 0, d->name, "%s%s%s", d->label, d->monitor ? "  (monitor)" : "", au_is_default(d) ? "  (default)" : "");
  }
  if (!l->len) {
    app_log(LOG_WARN, "No %s available", k == AU_OUTPUT ? "outputs" : "inputs");
    g_ptr_array_unref(l);
    ctx_free(c);
    return;
  }
  ctx_show(c, l, title, text, 0, cb);
}

static void loopback_source_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  g_autofree char *text = g_strdup_printf("Play %s on:", label_of(AU_INPUT, c->args->pdata[idx]));
  device_pick(AU_OUTPUT, FALSE, "Loopback · output", text, c->args->pdata[idx], loopback_sink_cb);
}

static void ns_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  const char *src = c->args->pdata[idx];
  AuEntry *mic = au_find_name(AU_INPUT, src), *out = NULL;
  for (guint i = 0; i < au_list(AU_OUTPUT)->len; i++)
    if (au_is_default(au_list(AU_OUTPUT)->pdata[i]))
      out = au_list(AU_OUTPUT)->pdata[i];
  g_autofree char *label = clean(mic ? mic->label : src);
  g_autofree char *name = g_strdup_printf("am_ns_%" G_GINT64_FORMAT, g_get_real_time() / G_USEC_PER_SEC);
  /* webrtc processing = echo cancellation + noise suppression; the sink is its echo reference */
  g_autofree char *args = g_strdup_printf(
      "source_master=\"%s\"%s%s%s aec_method=webrtc source_name=%s sink_name=%s_ref "
      "source_properties='device.description=\"%s (noise suppressed)\"' "
      "sink_properties='device.description=\"Noise suppression reference\"'",
      src, out && arg_safe(out->name) ? " sink_master=\"" : "", out && arg_safe(out->name) ? out->name : "",
      out && arg_safe(out->name) ? "\"" : "", name, name, label);
  g_autofree char *what = g_strdup_printf("noise suppression on %s", mic ? mic->label : src);
  if (au_load_module("module-echo-cancel", args, what, TRUE)) {
    smart_expect_default(name);
  }
}

enum { V_COMBINE, V_LOOPBACK, V_NS, V_REMOVE, V_FORGET };

/* ud: "index\tname\targs\tdescription" as shown in the menu */
static void remove_checked(GPtrArray *mods, gpointer ud) {
  g_autofree char *want = ud;
  g_auto(GStrv) f = g_strsplit(want, "\t", 4);
  if (!mods || g_strv_length(f) != 4)
    return;
  guint32 index = (guint32)g_ascii_strtoull(f[0], NULL, 10);
  for (guint i = 0; i < mods->len; i++) {
    AuModule *m = mods->pdata[i];
    if (m->index == index && g_str_equal(m->name, f[1]) && g_str_equal(m->args, f[2])) {
      au_unload_module(index, f[3]);
      pw_virtual_forget(m->name, m->args);
      return;
    }
  }
  pw_virtual_forget(f[1], f[2]); /* gone already: don't bring it back on restart */
  app_log(LOG_WARN, "%s is already gone", f[3]);
}

static void virtual_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  switch (g_array_index(c->acts, int, idx)) {
  case V_COMBINE: create_combined(); break;
  case V_LOOPBACK:
    device_pick(AU_INPUT, TRUE, "Loopback · input", "Hear this input live (monitors = what an output plays):",
                NULL, loopback_source_cb);
    break;
  case V_NS:
    device_pick(AU_INPUT, FALSE, "Noise suppression",
                "Creates a cleaned-up copy of this microphone and makes it the default input.", NULL, ns_cb);
    break;
  case V_FORGET: {
    g_auto(GStrv) f = g_strsplit(c->args->pdata[idx], "\t", 3);
    pw_virtual_forget(f[0], f[1]);
    app_log(LOG_OK, "Forgot saved %s", f[2]);
    break;
  }
  case V_REMOVE:
    /* module ids get reused: check it is still the one the menu showed */
    au_modules_fetch(remove_checked, g_strdup(c->args->pdata[idx]));
    break;
  }
}

static void virtual_show(GPtrArray *mods, gpointer ud) {
  (void)ud;
  if (!mods) {
    app_log(LOG_ERR, "Cannot list virtual devices (not connected?)");
    return;
  }
  MenuCtx *c = ctx_plain(NULL);
  GPtrArray *l = g_ptr_array_new();
  ctx_add(c, l, V_COMBINE, NULL, "＋ Combined output  (play on all outputs at once)");
  ctx_add(c, l, V_LOOPBACK, NULL, "＋ Loopback  (hear an input on an output)…");
  ctx_add(c, l, V_NS, NULL, "＋ Noise-suppressed microphone…");
  for (guint i = 0; i < mods->len; i++) {
    AuModule *m = mods->pdata[i];
    g_autofree char *desc = mod_desc(m);
    if (!desc)
      continue;
    g_autofree char *arg = g_strdup_printf("%u\t%s\t%s\t%s", m->index, m->name, m->args, desc);
    ctx_add(c, l, V_REMOVE, arg, "✖ Remove %s%s", desc,
            pw_virtual_saved(m->name, m->args) ? "" : "  (until PipeWire restarts)");
  }
  /* saved but not loaded (failed at start, or unloaded elsewhere) */
  g_autoptr(GPtrArray) saved = pw_virtual_list();
  for (guint i = 0; i < saved->len; i++) {
    g_auto(GStrv) f = g_strsplit(saved->pdata[i], " ", 2);
    if (!f[0] || !f[1])
      continue;
    gboolean loaded = FALSE;
    for (guint j = 0; j < mods->len && !loaded; j++) {
      AuModule *m = mods->pdata[j];
      loaded = g_str_equal(m->name, f[0]) && g_str_equal(m->args, f[1]);
    }
    if (loaded)
      continue;
    AuModule tmp = {0, f[0], f[1]};
    g_autofree char *desc = mod_desc(&tmp);
    g_autofree char *arg = g_strdup_printf("%s\t%s\t%s", f[0], f[1], desc ? desc : f[0]);
    ctx_add(c, l, V_FORGET, arg, "✖ Forget saved %s  (not loaded)", desc ? desc : f[0]);
  }
  ctx_show(c, l, "Virtual devices", "New ones are kept across restarts (~/.config/pipewire/pipewire-pulse.conf.d).",
           0, virtual_cb);
}

/* ---------- volume, mute, balance ---------- */

#define VOL_STEP 5
#define BAL_STEP 0.1f

static void step_volume(AuEntry *e, int dir) {
  int band = ui_eq_focus();
  if (band >= 0) { /* equalizer output selected with a band picked: 1 dB steps */
    eq_set_gain(band, eq_gain(band) + dir);
    return;
  }
  int ch = ui_channel_focus();
  gboolean ok;
  if (ch >= 0) { /* one channel; same 5% grid as the whole volume */
    int cur = au_channel_percent(e, ch);
    ok = au_set_channel(e, ch, dir > 0 ? (cur / VOL_STEP + 1) * VOL_STEP
                                       : ((cur + VOL_STEP - 1) / VOL_STEP - 1) * VOL_STEP);
  } else {
    ok = au_step_volume(e, dir * VOL_STEP);
  }
  if (ok)
    smart_remember(e, NULL);
}

static void step_balance(AuEntry *e, int dir) {
  if (!au_can_balance(e))
    return;
  float b = roundf((au_balance(e) + dir * BAL_STEP) * 10) / 10; /* stay on the 10% grid */
  if (au_set_balance(e, b))
    smart_remember(e, NULL);
}

static void toggle_mute(AuEntry *e) {
  if (au_set_mute(e, !e->mute)) {
    app_log(LOG_INFO, "%s %s", e->label, e->mute ? "muted" : "unmuted");
    smart_remember(e, NULL);
  }
}

/* ---------- default, move, port, profile ---------- */

static void set_default(AuEntry *e) {
  if (au_is_default(e))
    return;
  if (au_set_default(e))
    app_log(LOG_OK, "Default %s → %s", e->kind == AU_OUTPUT ? "output" : "input", e->label);
}

static void move_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  AuEntry *e = ctx_entry(c);
  if (idx < 0 || !e)
    return;
  guint32 dev = (guint32)g_ascii_strtoull(c->args->pdata[idx], NULL, 10);
  AuEntry *d = au_find(e->kind == AU_PLAYBACK ? AU_OUTPUT : AU_INPUT, dev);
  if (d && au_move(e, dev)) {
    app_log(LOG_OK, "%s → %s", e->label, d->label);
    smart_remember(e, d);
  }
}

static void move_menu(AuEntry *e) {
  if (e->role)
    return; /* System sounds follow the default output */
  GPtrArray *devs = au_list(e->kind == AU_PLAYBACK ? AU_OUTPUT : AU_INPUT);
  MenuCtx *c = ctx_new(e);
  GPtrArray *l = g_ptr_array_new();
  int sel = 0;
  for (guint i = 0; i < devs->len; i++) {
    AuEntry *d = devs->pdata[i];
    if (d->monitor && e->kind != AU_RECORDING) /* recording from a monitor = what an output plays */
      continue;
    gboolean cur = d->index == e->device;
    if (cur)
      sel = l->len;
    g_autofree char *arg = g_strdup_printf("%u", d->index);
    ctx_add(c, l, 0, arg, "%s %s%s", cur ? "●" : "○", d->label,
            d->monitor ? "  (what it plays)" : au_is_default(d) ? "  (default)" : "");
  }
  if (!l->len) {
    app_log(LOG_WARN, "No %s to move to", e->kind == AU_PLAYBACK ? "output" : "input");
    g_ptr_array_unref(l);
    ctx_free(c);
    return;
  }
  ctx_show(c, l, e->kind == AU_PLAYBACK ? "Play on" : "Record from", e->label, sel, move_cb);
}

static void option_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  AuEntry *e = ctx_entry(c);
  if (idx < 0 || !e)
    return;
  const char *name = c->args->pdata[idx];
  g_autofree char *desc = g_strdup(au_option_desc(e, name));
  if (au_set_option(e, name))
    app_log(LOG_OK, "%s: %s → %s", e->label, e->kind == AU_CARD ? "profile" : "port", desc);
}

/* port menu for outputs/inputs, profile menu for cards */
static void option_menu(AuEntry *e) {
  if (e->kind == AU_PLAYBACK || e->kind == AU_RECORDING)
    return;
  if (!e->options->len) {
    app_log(LOG_WARN, "%s has no %s to choose from", e->label, e->kind == AU_CARD ? "profiles" : "ports");
    return;
  }
  MenuCtx *c = ctx_new(e);
  GPtrArray *l = g_ptr_array_new();
  int sel = 0;
  for (guint i = 0; i < e->options->len; i++) {
    AuOption *o = e->options->pdata[i];
    gboolean act = e->active && g_str_equal(o->name, e->active);
    if (act)
      sel = i;
    ctx_add(c, l, 0, o->name, "%s %s%s", act ? "●" : "○", o->desc, o->available ? "" : "  (unavailable)");
  }
  ctx_show(c, l, e->kind == AU_CARD ? "Card profile" : "Port", e->label, sel, option_cb);
}

/* d: default for devices, destination for streams */
static void device_action(AuEntry *e) {
  if (e->kind == AU_PLAYBACK || e->kind == AU_RECORDING)
    move_menu(e);
  else if (e->kind != AU_CARD)
    set_default(e);
}

/* ---------- rename (alias) ---------- */

static void gnome_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx == 0)
    wp_restart();
  else if (idx == 1)
    app_log(LOG_INFO, "Names show in GNOME after the next login");
}

static void rename_cb(const char *text, gpointer ud) {
  MenuCtx *c = ud;
  AuEntry *e = ctx_entry(c);
  if (!text || !e)
    return;
  g_autofree char *alias = g_strstrip(g_strdup(text));
  const char *cur = config_alias(e->name);
  /* Unchanged input is a no-op. Once WirePlumber applies an alias the
   * device reports it as its own description, so "same as e->desc" can't
   * mean "reset" — only an empty name does. */
  if (*alias ? g_strcmp0(alias, cur ? cur : e->desc) == 0 : !cur)
    return;
  const char *set = *alias ? alias : NULL;
  if (!config_set_alias(e->name, set)) {
    app_log(LOG_WARN, "%s can't be renamed (unusual device name)", e->label);
    return;
  }
  g_autofree char *old = g_strdup(e->label);
  au_relabel();
  if (set)
    app_log(LOG_OK, "%s → %s", old, set);
  else
    app_log(LOG_OK, "%s: alias removed%s", old, wp_can_rename(e->name) ? " (own name returns once WirePlumber restarts)" : "");
  if (!wp_can_rename(e->name))
    return; /* virtual devices: only shown here */
  wp_write_aliases();
  char *items[] = {"Apply now  (restarts WirePlumber · sound drops for a moment)", "Later  (at next login)", NULL};
  ui_menu("Show in GNOME too?", "The new name is saved for WirePlumber, which GNOME and all other apps "
          "use. It reads names only when it starts.", items, 0, NULL, gnome_cb, NULL, NULL);
}

static void rename_entry(AuEntry *e) {
  if (e->kind < AU_OUTPUT || e->monitor || !e->desc)
    return; /* devices and cards only */
  const char *cur = config_alias(e->name);
  g_autofree char *text = cur ? g_strdup("New name (empty = remove the alias and use the device's own name):")
                              : g_strdup_printf("New name (empty or unchanged = keep \"%s\"):", e->desc);
  MenuCtx *c = ctx_new(e);
  ui_prompt("Rename", text, e->label, FALSE, NULL, rename_cb, c, (GDestroyNotify)ctx_free);
}

/* ---------- entry menu ---------- */

/* ---------- Bluetooth codec ---------- */

static void codec_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  AuEntry *card = ctx_entry(c);
  if (idx >= 0 && card)
    au_set_codec(card, c->args->pdata[idx]);
}

static void codec_show(GPtrArray *codecs, gpointer ud) {
  AuEntry *card = au_find(AU_CARD, GPOINTER_TO_UINT(ud));
  if (!card)
    return;
  if (!codecs || !codecs->len) {
    app_log(LOG_WARN, "%s: no codecs to choose from (needs an audio profile such as A2DP)", card->label);
    return;
  }
  MenuCtx *c = ctx_new(card);
  GPtrArray *l = g_ptr_array_new();
  int sel = 0;
  for (guint i = 0; i < codecs->len; i++) {
    AuOption *o = codecs->pdata[i];
    gboolean act = g_strcmp0(o->name, card->codec) == 0;
    if (act)
      sel = i;
    ctx_add(c, l, 0, o->name, "%s %s", act ? "●" : "○", o->desc);
  }
  ctx_show(c, l, "Bluetooth codec", card->label, sel, codec_cb);
}

static void codec_menu(AuEntry *card) {
  au_codecs_fetch(card, codec_show, GUINT_TO_POINTER(card->index));
}

enum { A_DEFAULT, A_MOVE, A_OPTION, A_MUTE, A_RESET, A_CENTER, A_CODEC, A_RENAME };

static void entry_menu_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  AuEntry *e = ctx_entry(c);
  if (idx < 0 || !e)
    return;
  switch (g_array_index(c->acts, int, idx)) {
  case A_DEFAULT: set_default(e); break;
  case A_MOVE: move_menu(e); break;
  case A_OPTION: option_menu(e); break;
  case A_CODEC: codec_menu(e); break;
  case A_RENAME: rename_entry(e); break;
  case A_MUTE: toggle_mute(e); break;
  case A_RESET:
    if (au_set_volume(e, 100))
      smart_remember(e, NULL);
    break;
  case A_CENTER:
    if (au_set_balance(e, 0))
      smart_remember(e, NULL);
    break;
  }
}

static void entry_menu(AuEntry *e) {
  MenuCtx *c = ctx_new(e);
  GPtrArray *l = g_ptr_array_new();
  gboolean stream = e->kind == AU_PLAYBACK || e->kind == AU_RECORDING;
  if (stream && !e->role)
    ctx_add(c, l, A_MOVE, NULL, e->kind == AU_PLAYBACK ? "Play on…" : "Record from…");
  if ((e->kind == AU_OUTPUT || e->kind == AU_INPUT) && !au_is_default(e))
    ctx_add(c, l, A_DEFAULT, NULL, "Set as default");
  if (e->kind == AU_CARD || e->options->len > 1)
    ctx_add(c, l, A_OPTION, NULL, e->kind == AU_CARD ? "Profile…" : "Port…");
  if (e->kind == AU_CARD && e->bluez)
    ctx_add(c, l, A_CODEC, NULL, "Bluetooth codec…");
  if (e->kind >= AU_OUTPUT && !e->monitor && e->desc)
    ctx_add(c, l, A_RENAME, NULL, "Rename…");
  if (e->has_vol) {
    ctx_add(c, l, A_MUTE, NULL, e->mute ? "Unmute" : "Mute");
    ctx_add(c, l, A_RESET, NULL, "Volume 100%%");
  }
  if (au_can_balance(e) && fabsf(au_balance(e)) > 0.005f)
    ctx_add(c, l, A_CENTER, NULL, "Center balance");
  if (!l->len) {
    g_ptr_array_unref(l);
    ctx_free(c);
    return;
  }
  ctx_show(c, l, e->label, NULL, 0, entry_menu_cb);
}

/* ---------- equalizer ---------- */

enum { E_TOGGLE, E_PRESET, E_TARGET, E_EDIT, E_LIMITER, E_CEILING, E_RELEASE };

static const float ceilings[] = {0.0f, -0.5f, -1.0f, -2.0f, -3.0f, -6.0f};
static const float releases[] = {0.01f, 0.03f, 0.08f, 0.15f, 0.3f, 0.6f, 1.2f};

static void ceiling_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx >= 0)
    eq_set_limit(ceilings[idx]);
}

static void release_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx >= 0)
    eq_set_release(releases[idx]);
}

/* pick-one menu of numbers formatted with fmt (one float), current marked ● */
static void number_menu(const char *title, const char *text, const float *vals, int n, float cur, float scale,
                        const char *fmt, MenuCb cb) {
  GPtrArray *l = g_ptr_array_new_with_free_func(g_free);
  int sel = 0;
  for (int i = 0; i < n; i++) {
    gboolean on = fabsf(vals[i] - cur) < 0.0005f;
    if (on)
      sel = i;
    g_autofree char *v = g_strdup_printf(fmt, vals[i] * scale);
    g_ptr_array_add(l, g_strdup_printf("%s %s", on ? "●" : "○", v));
  }
  g_ptr_array_add(l, NULL);
  ui_menu(title, text, (char **)l->pdata, sel, NULL, cb, NULL, NULL);
  g_ptr_array_unref(l);
}

static void eq_preset_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx >= 0)
    eq_apply_preset(idx);
}

static void eq_target_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx >= 0)
    eq_set_target(c->args->pdata[idx]);
}

static void eq_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  switch (g_array_index(c->acts, int, idx)) {
  case E_TOGGLE: eq_enable(!eq_enabled()); break;
  case E_LIMITER: eq_set_limiter(!eq_limiter() || !eq_limiter_available()); break;
  case E_CEILING:
    number_menu("Limiter ceiling", "Peaks are held below this level. Lower = more headroom, quieter peaks.",
                ceilings, G_N_ELEMENTS(ceilings), eq_limit_db(), 1, "%.1f dB", ceiling_cb);
    break;
  case E_RELEASE:
    number_menu("Limiter release", "How fast the volume comes back after a peak. Short = louder but can "
                "pump, long = smoother.", releases, G_N_ELEMENTS(releases), eq_release_s(), 1000, "%.0f ms", release_cb);
    break;
  case E_PRESET: {
    g_autofree char **items = g_new0(char *, eq_npresets + 1);
    const char *cur = eq_preset_match();
    int sel = 0;
    for (int i = 0; i < eq_npresets; i++) {
      items[i] = (char *)eq_preset_names[i];
      if (g_strcmp0(cur, eq_preset_names[i]) == 0)
        sel = i;
    }
    ui_menu("Equalizer preset", NULL, items, sel, NULL, eq_preset_cb, NULL, NULL);
    break;
  }
  case E_TARGET: {
    MenuCtx *t = ctx_plain(NULL);
    GPtrArray *l = g_ptr_array_new();
    GPtrArray *outs = au_list(AU_OUTPUT);
    for (guint i = 0; i < outs->len; i++) {
      AuEntry *o = outs->pdata[i];
      if (g_strcmp0(o->name, EQ_SINK) == 0)
        continue;
      ctx_add(t, l, 0, o->name, "%s %s", g_strcmp0(o->name, eq_target()) == 0 ? "●" : "○", o->label);
    }
    ctx_show(t, l, "Equalizer plays into", NULL, 0, eq_target_cb);
    break;
  }
  case E_EDIT:
    if (!ui_select_name(AU_OUTPUT, EQ_SINK))
      app_log(LOG_WARN, "The equalizer output is not there yet");
    break;
  }
}

static void eq_menu(void) {
  AuEntry *out = eq_target() ? au_find_name(AU_OUTPUT, eq_target()) : NULL;
  const char *preset = eq_preset_match();
  MenuCtx *c = ctx_plain(NULL);
  GPtrArray *l = g_ptr_array_new();
  ctx_add(c, l, E_TOGGLE, NULL, "%s  Equalizer", eq_enabled() ? "[✓]" : "[ ]");
  ctx_add(c, l, E_PRESET, NULL, "Preset: %s…", preset ? preset : "custom");
  gboolean lim = eq_limiter() && eq_limiter_available();
  ctx_add(c, l, E_LIMITER, NULL, "%s  Limiter  %s", lim ? "[✓]" : "[ ]",
          eq_limiter_available() ? "(no clipping from boosts)" : "(needs: sudo apt install swh-plugins)");
  if (lim) {
    ctx_add(c, l, E_CEILING, NULL, "    Ceiling: %.1f dB…", eq_limit_db());
    ctx_add(c, l, E_RELEASE, NULL, "    Release: %.0f ms…", eq_release_s() * 1000);
  }
  ctx_add(c, l, E_TARGET, NULL, "Plays into: %s…", out ? out->label : eq_target() ? eq_target() : "default output");
  if (eq_enabled())
    ctx_add(c, l, E_EDIT, NULL, "Edit bands  (Outputs › Equalizer, [ ] and +/-, or drag)");
  ctx_show(c, l, "Equalizer", "10 bands, ±12 dB. Switching it on adds an \"Equalizer\" output and makes it the "
           "default; it runs in PipeWire's filter-chain service and stays across restarts.", 0, eq_cb);
}

/* ---------- presets ---------- */

enum { P_SAVE, P_APPLY, P_DELETE };

static void preset_save_cb(const char *text, gpointer ud) {
  (void)ud;
  if (text)
    preset_save(g_strstrip((char *)text));
}

static void preset_delete_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx >= 0)
    preset_delete(c->args->pdata[idx]);
}

static void presets_cb(int idx, gpointer ud) {
  MenuCtx *c = ud;
  if (idx < 0)
    return;
  switch (g_array_index(c->acts, int, idx)) {
  case P_SAVE:
    ui_prompt("Save preset", "Name for the current defaults, volumes, ports and card profiles\n"
              "(an existing preset with that name is replaced):", "", FALSE, NULL, preset_save_cb, NULL, NULL);
    break;
  case P_APPLY:
    preset_apply(c->args->pdata[idx]);
    break;
  case P_DELETE: {
    g_auto(GStrv) names = preset_names();
    MenuCtx *d = ctx_plain(NULL);
    GPtrArray *l = g_ptr_array_new();
    for (char **n = names; *n; n++)
      ctx_add(d, l, 0, *n, "%s", *n);
    ctx_show(d, l, "Delete preset", NULL, 0, preset_delete_cb);
    break;
  }
  }
}

static void presets_menu(void) {
  g_auto(GStrv) names = preset_names();
  MenuCtx *c = ctx_plain(NULL);
  GPtrArray *l = g_ptr_array_new();
  for (char **n = names; *n; n++)
    ctx_add(c, l, P_APPLY, *n, "▶ %s", *n);
  ctx_add(c, l, P_SAVE, NULL, "＋ Save current as…");
  if (*names)
    ctx_add(c, l, P_DELETE, NULL, "✖ Delete…");
  ctx_show(c, l, "Presets", *names ? "Apply a saved setup:" : "No presets yet.", 0, presets_cb);
}

/* ---------- settings ---------- */

static void settings_menu(int sel);

/* PipeWire clock settings as last read for the settings menu */
static PwSettings pws;
static gboolean have_pws;
static int saved_rate, saved_quantum; /* in our pipewire.conf.d file, 0 = not set */

static const int rates[] = {44100, 48000, 88200, 96000, 176400, 192000};

static double ms(int quantum, int rate) {
  return rate ? quantum * 1000.0 / rate : 0;
}

/* fixed = forced right now, or saved for future PipeWire starts */
static int fixed_rate(void) { return pws.force_rate ? pws.force_rate : saved_rate; }
static int fixed_quantum(void) { return pws.force_quantum ? pws.force_quantum : saved_quantum; }
static int eff_rate(void) { return fixed_rate() ? fixed_rate() : pws.rate; }

/* applies now (runtime force) and saves for the next PipeWire start */
static void fix_clock(int rate, int quantum) {
  saved_rate = rate;
  saved_quantum = quantum;
  if (pw_persist_save(rate, quantum))
    app_log(LOG_INFO, "Saved to %s", pw_persist_path_display());
}

static void rate_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx < 0)
    return;
  int v = idx ? rates[idx - 1] : 0;
  gboolean was_saved = saved_rate != 0;
  pw_settings_set("clock.force-rate", v);
  fix_clock(v, saved_quantum);
  if (v)
    app_log(LOG_OK, "Sample rate fixed at %d Hz", v);
  else
    app_log(LOG_OK, "Sample rate back to automatic%s", was_saved ? " (fully after the next PipeWire restart)" : "");
}

static void rate_menu(void) {
  int fixed = fixed_rate();
  GPtrArray *l = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(l, g_strdup_printf("%s Auto  (default %d Hz)", fixed ? "○" : "●", pws.rate));
  int sel = 0;
  for (guint i = 0; i < G_N_ELEMENTS(rates); i++) {
    if (rates[i] == fixed)
      sel = i + 1;
    g_ptr_array_add(l, g_strdup_printf("%s %d Hz", rates[i] == fixed ? "●" : "○", rates[i]));
  }
  g_ptr_array_add(l, NULL);
  g_autofree char *text = g_strdup_printf("Applied now and kept across restarts (%s).\n"
                                          "Allowed rates for automatic switching: %s",
                                          pw_persist_path_display(), pws.allowed ? pws.allowed : "?");
  ui_menu("Sample rate", text, (char **)l->pdata, sel, NULL, rate_cb, NULL, NULL);
  g_ptr_array_unref(l);
}

/* buffer sizes offered: powers of two between min and max quantum */
static int quantum_at(int i) {
  int v = 16;
  while (v < pws.min_quantum)
    v *= 2;
  return v << i;
}

static void quantum_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx < 0)
    return;
  int v = idx ? quantum_at(idx - 1) : 0;
  gboolean was_saved = saved_quantum != 0;
  pw_settings_set("clock.force-quantum", v);
  fix_clock(saved_rate, v);
  if (v)
    app_log(LOG_OK, "Buffer size fixed at %d samples · %.1f ms", v, ms(v, eff_rate()));
  else
    app_log(LOG_OK, "Buffer size back to automatic%s", was_saved ? " (fully after the next PipeWire restart)" : "");
}

static void quantum_menu(void) {
  int rate = eff_rate(), fixed = fixed_quantum();
  GPtrArray *l = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(l, g_strdup_printf("%s Auto  (default %d · %.1f ms)", fixed ? "○" : "●", pws.quantum,
                                     ms(pws.quantum, rate)));
  int sel = 0;
  for (int i = 0; quantum_at(i) <= MAX(pws.max_quantum, 16); i++) {
    int q = quantum_at(i);
    if (q == fixed)
      sel = i + 1;
    g_ptr_array_add(l, g_strdup_printf("%s %5d samples  %6.1f ms", q == fixed ? "●" : "○", q, ms(q, rate)));
  }
  g_ptr_array_add(l, NULL);
  ui_menu("Buffer size (quantum)",
          "Smaller = lower latency, more risk of crackling. Applied now and kept across restarts.",
          (char **)l->pdata, sel, NULL, quantum_cb, NULL, NULL);
  g_ptr_array_unref(l);
}

static void settings_cb(int idx, gpointer ud) {
  (void)ud;
  if (idx < 0)
    return;
  if (idx >= config_nopts) {
    if (have_pws)
      (idx == config_nopts ? rate_menu : quantum_menu)();
    return;
  }
  *config_opts[idx].value = !*config_opts[idx].value;
  config_save();
  settings_menu(idx);
}

static void settings_show(const PwSettings *s, gpointer ud) {
  g_free(pws.allowed);
  have_pws = s != NULL;
  pws = s ? *s : (PwSettings){0};
  pws.allowed = s ? g_strdup(s->allowed) : NULL;
  pw_persist_load(&saved_rate, &saved_quantum);

  GPtrArray *l = g_ptr_array_new_with_free_func(g_free);
  for (int i = 0; i < config_nopts; i++)
    g_ptr_array_add(l, g_strdup_printf("%s  %s", *config_opts[i].value ? "[✓]" : "[ ]", config_opts[i].label));
  int rate = eff_rate();
  int q = fixed_quantum() ? fixed_quantum() : pws.quantum;
  if (!have_pws) {
    g_ptr_array_add(l, g_strdup("⇄  Sample rate: unavailable (pw-metadata failed)"));
    g_ptr_array_add(l, g_strdup("⇄  Buffer size: unavailable"));
  } else {
    g_ptr_array_add(l, g_strdup_printf("⇄  Sample rate: %s (%d Hz)", fixed_rate() ? "fixed" : "auto", rate));
    g_ptr_array_add(l, g_strdup_printf("⇄  Buffer size: %s (%d · %.1f ms)", fixed_quantum() ? "fixed" : "auto", q,
                                       ms(q, rate)));
  }
  g_ptr_array_add(l, NULL);
  ui_menu("Settings", "Saved to ~/.config/audio-manager/config.ini", (char **)l->pdata, GPOINTER_TO_INT(ud), NULL,
          settings_cb, NULL, NULL);
  g_ptr_array_unref(l);
}

static void settings_menu(int sel) {
  pw_settings_fetch(settings_show, GINT_TO_POINTER(sel));
}

static void search_cb(const char *text, gpointer ud) {
  (void)ud;
  if (text)
    ui_set_search(text);
}

static void show_help(void) {
  ui_info("Help",
          "+/→  louder    -/←  quieter    m  mute    (5% steps, up to 150%)\n"
          "⏎/␣  menu      d  default output/input · move app to another device\n"
          "p  port (outputs/inputs) · profile (cards)     </>  balance left/right\n"
          "c  pick one channel for +/- (cycles; details show › on it), again = all\n"
          "1-5  jump to a view    Shift+⇥  previous view\n"
          "v  virtual devices: combined output, loopback, noise-suppressed mic\n"
          "P  presets: save / apply defaults, volumes, ports and card profiles\n"
          "n  rename an output, input or card (empty name = its own name again)\n"
          "e  equalizer: on/off, preset, output · on the Equalizer output: [ ] band, +/- 1 dB\n"
          "Apps get their last volume, mute, balance and device back (settings: o)\n"
          "↑↓/jk  select        PgUp/PgDn  page       g/G  first/last\n"
          "⇥  next view (playback · recording · outputs · inputs · cards)\n"
          "/  search    Esc  clear search    o  settings    q  quit\n"
          "J/K  scroll the details · mouse wheel scrolls details and events · scrollbars can be dragged\n"
          "Mouse: click selects, right-click opens the menu. Click or drag a volume bar\n"
          "or the balance track (details) to set it; the wheel over them steps it,\n"
          "elsewhere it scrolls. Header, footer and list title are clickable.\n"
          "Shift+drag selects text.",
          NULL);
}

/* ---------- input & loop ---------- */

static void handle_key(const ncinput *ni) {
  uint32_t k = ni->id;
  if (ncinput_ctrl_p(ni) && (k == 'c' || k == 'C' || k == 'q' || k == 'Q')) {
    app_quit();
    return;
  }
  switch (k) {
  case 'q': app_quit(); return;
  case NCKEY_UP: case 'k': ui_move(-1); return;
  case NCKEY_DOWN: case 'j': ui_move(1); return;
  case NCKEY_PGUP: ui_move(-10); return;
  case 'J': ui_scroll_details(1); return;
  case 'K': ui_scroll_details(-1); return;
  case NCKEY_PGDOWN: ui_move(10); return;
  case NCKEY_HOME: case 'g': ui_move(-100000); return;
  case NCKEY_END: case 'G': ui_move(100000); return;
  case 'o': settings_menu(0); return;
  case 'v': au_modules_fetch(virtual_show, NULL); return;
  case 'P': presets_menu(); return;
  case 'e': eq_menu(); return;
  case NCKEY_TAB: ui_cycle_view(ncinput_shift_p(ni) ? -1 : 1); return;
  case '1': case '2': case '3': case '4': case '5': ui_set_view(k - '1'); return;
  case '/': ui_prompt("Search", "Filter by name:", "", FALSE, NULL, search_cb, NULL, NULL); return;
  case NCKEY_ESC: ui_set_search(NULL); return;
  case '?': show_help(); return;
  }

  AuEntry *e = ui_selected();
  if (!e)
    return;
  switch (k) {
  case '+': case '=': case NCKEY_RIGHT: step_volume(e, 1); break;
  case '-': case NCKEY_LEFT: step_volume(e, -1); break;
  case 'm': toggle_mute(e); break;
  case 'c': ui_cycle_channel(); break;
  case 'n': rename_entry(e); break;
  case '[': ui_cycle_eq(-1); break;
  case ']': ui_cycle_eq(1); break;
  case '<': case ',': step_balance(e, -1); break;
  case '>': case '.': step_balance(e, 1); break;
  case 'd': device_action(e); break;
  case 'p': option_menu(e); break;
  case NCKEY_ENTER: case '\n': case '\r': case ' ': entry_menu(e); break;
  }
}

static void dispatch(const ncinput *ni) {
  if (ui_modal_active())
    ui_modal_input(ni);
  else
    handle_key(ni);
}

static gboolean on_input(gint fd, GIOCondition cond, gpointer ud) {
  (void)fd; (void)cond; (void)ud;
  ncinput ni;
  int got;
  while ((got = ui_next_input(&ni)) > 0) {
    /* before the release filter: hover motion arrives as a "release" event */
    if (nckey_mouse_p(ni.id)) {
      uint32_t key = ui_mouse(&ni);
      if (key) {
        ncinput syn = {.id = key};
        dispatch(&syn);
      }
      continue;
    }
    if (ni.evtype == NCTYPE_RELEASE)
      continue;
    if (ni.id == NCKEY_EOF) { /* terminal went away */
      app_quit();
      break;
    }
    if (ni.id == NCKEY_RESIZE) {
      dirty = TRUE;
      continue;
    }
    /* notcurses 3.0.7 never delivers a lone Esc: it merges it into the next
     * key as Alt+key. Split it back into Esc followed by the key. */
    if (ni.alt && ni.id != NCKEY_ESC) {
      ncinput esc = {.id = NCKEY_ESC};
      dispatch(&esc);
      ni.alt = false;
    }
    dispatch(&ni);
  }
  if (got < 0) { /* the fd would stay readable: don't spin */
    app_log(LOG_ERR, "Reading terminal input failed");
    app_quit();
    return G_SOURCE_REMOVE;
  }
  if (dirty) {
    dirty = FALSE;
    ui_render();
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_tick(gpointer ud) {
  (void)ud;
  static int n;
  if (dirty || ui_animating() || ++n % 10 == 0) {
    dirty = FALSE;
    ui_render();
  }
  return G_SOURCE_CONTINUE;
}

static gboolean on_signal(gpointer ud) {
  (void)ud;
  app_quit();
  return G_SOURCE_CONTINUE;
}

int main(int argc, char **argv) {
  if (argc > 1 && g_str_equal(argv[1], "--tray"))
    return tray_main();
  if (argc > 1) {
    printf("Usage: %s [--tray]\n\nInteractive audio mixer for PipeWire. Press ? inside for help.\n"
           "  --tray  run in the background with a top-bar indicator\n"
           "Config: ~/.config/audio-manager/config.ini\n", argv[0]);
    return g_str_equal(argv[1], "-h") || g_str_equal(argv[1], "--help") ? 0 : 2;
  }

  log_open("tui");
  config_load();
  eq_load();

  /* OSC 0: terminal window title */
  fputs("\033]0;" APP_WINDOW_TITLE "\007", stdout);
  fflush(stdout);
  if (!ui_init()) {
    fprintf(stderr, "Failed to initialize the terminal (notcurses)\n");
    return 1;
  }
  app_log(LOG_INFO, "Audio Manager started · press ? for help");
  au_set_alias_fn(config_alias);
  au_init(smart_new_entry);
  /* tells a running tray to pause its automation while we are open */
  guint ui_name = g_bus_own_name(G_BUS_TYPE_SESSION, APP_UI_NAME, G_BUS_NAME_OWNER_FLAGS_NONE,
                                 NULL, NULL, NULL, NULL, NULL);

  app_main_loop();
  g_unix_fd_add(ui_input_fd(), G_IO_IN, on_input, NULL);
  g_timeout_add(100, on_tick, NULL);
  g_unix_signal_add(SIGTERM, on_signal, NULL);
  g_unix_signal_add(SIGHUP, on_signal, NULL);
  g_unix_signal_add(SIGINT, on_signal, NULL); /* else notcurses' handler exits without saving */
  ui_render();
  g_main_loop_run(loop);

  config_flush(); /* before releasing the name: the tray reloads the config when it vanishes */
  eq_flush();
  g_bus_unown_name(ui_name);
  au_stop();
  ui_stop();
  g_main_loop_unref(loop);
  if (log_file)
    fclose(log_file);
  return 0;
}
