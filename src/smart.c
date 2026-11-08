#include "smart.h"
#include "app.h"
#include "config.h"
#include "eq.h"

static char *pending_default;
static gboolean paused;
static gint64 suspend_until; /* no hotplug auto-switch before this (monotonic µs) */

void smart_set_paused(gboolean p) { paused = p; }

void smart_expect_default(const char *name) {
  g_free(pending_default);
  pending_default = g_strdup(name);
}

/* ---------- per-app memory ---------- */

/* becomes an ini group name: no brackets or control characters allowed */
static char *app_key(const AuEntry *e) {
  char *k = g_strconcat(e->kind == AU_PLAYBACK ? "play:" : "rec:", e->app_id, NULL);
  for (char *p = k; *p; p++)
    if (*p == '[' || *p == ']' || (guchar)*p < 0x20)
      *p = '_';
  return k;
}

static AuKind dev_kind(const AuEntry *stream) {
  return stream->kind == AU_PLAYBACK ? AU_OUTPUT : AU_INPUT;
}

void smart_remember(const AuEntry *e, const AuEntry *dev) {
  if (!cfg.remember_apps || e->kind > AU_RECORDING || !e->app_id)
    return;
  if (!dev)
    dev = au_find(dev_kind(e), e->device);
  g_autofree char *key = app_key(e);
  config_app_set(key, au_percent(e), e->mute, au_balance(e), dev ? dev->name : NULL);
}

/* a new stream appeared: re-apply what the user last set for this app */
static void restore_app(AuEntry *e) {
  g_autofree char *key = app_key(e);
  const AppMem *m = cfg.remember_apps && e->app_id ? config_app(key) : NULL;
  if (!m)
    return;
  if (e->has_vol) {
    au_set_volume(e, m->percent);
    if (au_can_balance(e))
      au_set_balance(e, m->balance);
    if (e->mute != m->mute)
      au_set_mute(e, m->mute);
  }
  AuEntry *dev = au_find_name(dev_kind(e), m->device);
  /* with the equalizer as default, apps belong on it, not on the hardware
   * output it plays into */
  AuEntry *def = au_default(AU_OUTPUT);
  if (e->kind == AU_PLAYBACK && def && g_strcmp0(def->name, EQ_SINK) == 0)
    dev = NULL;
  if (dev && dev->index != e->device)
    au_move(e, dev->index);
  app_log(LOG_INFO, "Restored %s: %d%%%s%s%s", e->label, m->percent, m->mute ? " muted" : "",
          dev ? " on " : "", dev ? dev->label : "");
}

/* ---------- new entries ---------- */

void smart_cancel_default(const char *name) {
  if (pending_default && g_strcmp0(pending_default, name) == 0)
    g_clear_pointer(&pending_default, g_free);
}

void smart_suspend(int seconds) {
  suspend_until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;
}

void smart_new_entry(AuEntry *e) {
  /* only the process the user is working in pushes EQ state: a paused tray
   * would send what it read at its last reload */
  if (!paused && e->kind == AU_OUTPUT && g_strcmp0(e->name, EQ_SINK) == 0)
    eq_sink_ready();
  if (pending_default && e->name && g_str_equal(e->name, pending_default)) {
    g_clear_pointer(&pending_default, g_free);
    if (au_set_default(e))
      app_log(LOG_OK, "Default %s → %s", e->kind == AU_OUTPUT ? "output" : "input", e->label);
    return;
  }
  if (paused)
    return;
  if (e->kind == AU_PLAYBACK || e->kind == AU_RECORDING) {
    restore_app(e);
    return;
  }
  /* Real hotplug only: the device's card must itself have just appeared.
   * A profile switch or a Bluetooth A2DP<->HFP flip recreates the sink of an
   * existing card, and right after (re)connecting WirePlumber is still
   * bringing devices up and restoring its own default. Virtual sinks have no
   * card at all. */
  if (!cfg.auto_switch || (e->kind != AU_OUTPUT && e->kind != AU_INPUT) || e->device == PA_INVALID_INDEX ||
      au_is_default(e) || !au_settled() || !au_card_is_new(e->device) ||
      g_get_monotonic_time() < suspend_until)
    return;
  if (au_set_default(e))
    app_log(LOG_OK, "Switched to new %s: %s", e->kind == AU_OUTPUT ? "output" : "input", e->label);
}
