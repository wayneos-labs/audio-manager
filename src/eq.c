#include "eq.h"
#include "app.h"
#include "audio.h"
#include "smart.h"
#include <errno.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <math.h>
#include <string.h>

#define CONF_FILE "50-audio-manager-eq.conf"
#define SAVE_DELAY_MS 800

const int eq_freqs[EQ_BANDS] = {31, 63, 125, 250, 500, 1000, 2000, 4000, 8000, 16000};

const char *const eq_preset_names[] = {"Flat", "Bass boost", "Treble boost", "Vocal", "Loudness", "Bass cut"};
const int eq_npresets = G_N_ELEMENTS(eq_preset_names);
static const float presets[][EQ_BANDS] = {
  {0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
  {6, 5, 4, 2, 0, 0, 0, 0, 0, 0},
  {0, 0, 0, 0, 0, 1, 2, 4, 5, 6},
  {-2, -2, -1, 0, 2, 4, 4, 2, 0, -1},
  {5, 4, 2, 0, -1, -1, 0, 2, 4, 5},
  {-6, -5, -4, -2, 0, 0, 0, 0, 0, 0},
};

static gboolean enabled;
static gboolean limiter = TRUE; /* look-ahead limiter after the EQ, if installed */
static float limit_db = -1.0f;  /* ceiling */
static float release_s = 0.08f; /* how fast the gain comes back after a peak */
static float gains[EQ_BANDS];
static char *target;     /* output chosen by the user (kept even while it is unplugged) */
static char *run_target; /* output this run plays into: target, or a stand-in while it is missing */
static guint appear_id;  /* watchdog: did the EQ output show up after (re)starting? */
static guint save_id;

/* ---------- state file ---------- */

static char *state_path(void) {
  return g_build_filename(g_get_user_config_dir(), "audio-manager", "equalizer.ini", NULL);
}

static char *conf_path(void) {
  return g_build_filename(g_get_user_config_dir(), "pipewire", "filter-chain.conf.d", CONF_FILE, NULL);
}

void eq_load(void) {
  g_autofree char *path = state_path();
  g_autoptr(GKeyFile) kf = g_key_file_new();
  if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
    return;
  enabled = g_key_file_get_boolean(kf, "equalizer", "enabled", NULL);
  if (g_key_file_has_key(kf, "equalizer", "limiter", NULL))
    limiter = g_key_file_get_boolean(kf, "equalizer", "limiter", NULL);
  if (g_key_file_has_key(kf, "equalizer", "limit_db", NULL))
    limit_db = CLAMP((float)g_key_file_get_double(kf, "equalizer", "limit_db", NULL), EQ_LIMIT_MIN, 0);
  if (g_key_file_has_key(kf, "equalizer", "release_s", NULL))
    release_s = CLAMP((float)g_key_file_get_double(kf, "equalizer", "release_s", NULL), EQ_RELEASE_MIN, EQ_RELEASE_MAX);
  g_free(target);
  target = g_key_file_get_string(kf, "equalizer", "output", NULL);
  gsize n = 0;
  g_autofree double *g = g_key_file_get_double_list(kf, "equalizer", "gains", &n, NULL);
  for (gsize i = 0; g && i < n && i < EQ_BANDS; i++)
    gains[i] = CLAMP((float)g[i], -EQ_MAX_DB, EQ_MAX_DB);
}

static void save_state(void) {
  g_autofree char *path = state_path();
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GKeyFile) kf = g_key_file_new();
  double g[EQ_BANDS];
  for (int i = 0; i < EQ_BANDS; i++)
    g[i] = roundf(gains[i] * 10) / 10;
  g_key_file_set_boolean(kf, "equalizer", "enabled", enabled);
  g_key_file_set_boolean(kf, "equalizer", "limiter", limiter);
  char num[G_ASCII_DTOSTR_BUF_SIZE];
  g_key_file_set_value(kf, "equalizer", "limit_db", g_ascii_formatd(num, sizeof num, "%.1f", limit_db));
  g_key_file_set_value(kf, "equalizer", "release_s", g_ascii_formatd(num, sizeof num, "%.3f", release_s));
  if (target)
    g_key_file_set_string(kf, "equalizer", "output", target);
  g_key_file_set_double_list(kf, "equalizer", "gains", g, EQ_BANDS);
  g_autoptr(GError) err = NULL;
  if (g_mkdir_with_parents(dir, 0700) != 0 || !g_key_file_save_to_file(kf, path, &err))
    app_log(LOG_ERR, "Saving the equalizer failed: %s", err ? err->message : dir);
}

/* ---------- filter-chain config ---------- */

/* swh-plugins' look-ahead limiter (stereo LADSPA plugin, package swh-plugins) */
#define LIMITER_SO "/usr/lib/ladspa/fast_lookahead_limiter_1913.so"

gboolean eq_limiter_available(void) {
  return g_file_test(LIMITER_SO, G_FILE_TEST_EXISTS);
}

static gboolean limiter_active(void) {
  return limiter && eq_limiter_available();
}

/* Two 10-band chains (left bL1…bL10, right bR1…bR10, so the stereo limiter
 * can follow), shelves at the ends and octave-wide peaks in between. */
static void write_conf(void) {
  g_autofree char *path = conf_path();
  /* SPA-JSON string: escape quotes and backslashes of a hand-edited name */
  const char *t = run_target ? run_target : target;
  g_autofree char *out = NULL;
  if (t) {
    GString *e = g_string_new(NULL);
    for (const char *p = t; *p; p++) {
      if (*p == '"' || *p == '\\')
        g_string_append_c(e, '\\');
      g_string_append_c(e, *p);
    }
    out = g_string_free(e, FALSE);
  }
  gboolean lim = limiter_active();
  GString *s = g_string_new("# Written by audio-manager (equalizer: e). Run by filter-chain.service.\n"
                            "context.modules = [\n"
                            "    { name = libpipewire-module-filter-chain\n"
                            "        args = {\n"
                            "            node.description = \"Equalizer\"\n"
                            "            media.name = \"Equalizer\"\n"
                            "            filter.graph = {\n"
                            "                nodes = [\n");
  const char ch[] = {'L', 'R'};
  for (int c = 0; c < 2; c++)
    for (int i = 0; i < EQ_BANDS; i++) {
      const char *type = i == 0 ? "bq_lowshelf" : i == EQ_BANDS - 1 ? "bq_highshelf" : "bq_peaking";
      char gain[G_ASCII_DTOSTR_BUF_SIZE];
      g_ascii_formatd(gain, sizeof gain, "%.1f", gains[i]);
      g_string_append_printf(s, "                    { type = builtin name = b%c%d label = %s "
                                "control = { \"Freq\" = %d.0 \"Q\" = 1.41 \"Gain\" = %s } }\n",
                             ch[c], i + 1, type, eq_freqs[i], gain);
    }
  if (lim) {
    char db[G_ASCII_DTOSTR_BUF_SIZE], rel[G_ASCII_DTOSTR_BUF_SIZE];
    g_string_append_printf(s, "                    { type = ladspa name = lim plugin = \"" LIMITER_SO "\" "
                              "label = fastLookaheadLimiter control = { \"Input gain (dB)\" = 0.0 "
                              "\"Limit (dB)\" = %s \"Release time (s)\" = %s } }\n",
                           g_ascii_formatd(db, sizeof db, "%.1f", limit_db),
                           g_ascii_formatd(rel, sizeof rel, "%.3f", release_s));
  }
  g_string_append(s, "                ]\n                links = [\n");
  for (int c = 0; c < 2; c++)
    for (int i = 1; i < EQ_BANDS; i++)
      g_string_append_printf(s, "                    { output = \"b%c%d:Out\" input = \"b%c%d:In\" }\n",
                             ch[c], i, ch[c], i + 1);
  if (lim)
    g_string_append_printf(s, "                    { output = \"bL%d:Out\" input = \"lim:Input 1\" }\n"
                              "                    { output = \"bR%d:Out\" input = \"lim:Input 2\" }\n",
                           EQ_BANDS, EQ_BANDS);
  g_string_append_printf(s, "                ]\n"
                            "                inputs = [ \"bL1:In\" \"bR1:In\" ]\n"
                            "                outputs = [ %s ]\n"
                            "            }\n",
                         lim ? "\"lim:Output 1\" \"lim:Output 2\"" : "\"bL10:Out\" \"bR10:Out\"");
  g_string_append_printf(s,
                         "            audio.channels = 2\n"
                         "            audio.position = [ FL FR ]\n"
                         "            capture.props = { node.name = \"%s\" media.class = Audio/Sink }\n"
                         "            playback.props = { node.name = \"%s.output\" node.passive = true%s%s%s }\n"
                         "        }\n"
                         "    }\n"
                         "]\n",
                         EQ_SINK, EQ_SINK, out ? " target.object = \"" : "", out ? out : "", out ? "\"" : "");
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GError) err = NULL;
  if (g_mkdir_with_parents(dir, 0755) != 0 || !g_file_set_contents(path, s->str, -1, &err))
    app_log(LOG_ERR, "Saving %s failed: %s", path, err ? err->message : g_strerror(errno));
  g_string_free(s, TRUE);
}

static gboolean save_now(gpointer ud) {
  (void)ud;
  save_id = 0;
  save_state();
  if (enabled)
    write_conf(); /* next filter-chain start uses the same gains */
  return G_SOURCE_REMOVE;
}

void eq_flush(void) {
  if (save_id) {
    g_source_remove(save_id);
    save_now(NULL);
  }
}

static void save_later(void) {
  if (save_id)
    g_source_remove(save_id);
  save_id = g_timeout_add(SAVE_DELAY_MS, save_now, NULL);
}

/* ---------- processes ---------- */

static void cmd_done(GObject *src, GAsyncResult *res, gpointer what) {
  g_autoptr(GError) err = NULL;
  if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &err))
    app_log(LOG_ERR, "%s failed: %s", (char *)what, err->message);
  g_free(what);
}

static void run(const char *what, const char *const *argv) {
  g_autoptr(GError) err = NULL;
  g_autoptr(GSubprocess) p = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_SILENCE |
                                                     G_SUBPROCESS_FLAGS_STDERR_SILENCE, &err);
  if (!p) {
    app_log(LOG_ERR, "%s failed: %s", what, err->message);
    return;
  }
  g_subprocess_wait_check_async(p, NULL, cmd_done, g_strdup(what));
}

/* systemctl only reports that the unit started: if the filter graph fails to
 * load (bad config, missing plugin) the EQ output just never appears */
static gboolean appear_check(gpointer ud) {
  (void)ud;
  appear_id = 0;
  if (enabled && !au_find_name(AU_OUTPUT, EQ_SINK)) {
    smart_cancel_default(EQ_SINK);
    app_log(LOG_ERR, "The Equalizer output did not appear · see: journalctl --user -u filter-chain");
  }
  return G_SOURCE_REMOVE;
}

static void watch_appear(void) {
  if (appear_id)
    g_source_remove(appear_id);
  appear_id = g_timeout_add_seconds(10, appear_check, NULL);
}

/* filter-chain.service reads its conf.d only at start; restarting it only
 * affects filters, not other sound */
static void restart_service(void) {
  const char *enable[] = {"systemctl", "--user", "enable", "filter-chain.service", NULL};
  const char *restart[] = {"systemctl", "--user", "restart", "filter-chain.service", NULL};
  run("Enabling filter-chain.service", enable); /* so it also starts at login */
  run("Restarting filter-chain.service", restart);
}

/* All gains go out in one pw-cli call, and only one runs at a time: parallel
 * calls could finish out of order and leave an older value applied. */
static gboolean live_running, live_again;

static void live_send(void);

static void live_done(GObject *src, GAsyncResult *res, gpointer ud) {
  (void)ud;
  g_autoptr(GError) err = NULL;
  if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &err))
    app_log(LOG_ERR, "Changing the equalizer failed: %s", err->message);
  live_running = FALSE;
  if (live_again)
    live_send();
}

static void live_send(void) {
  live_again = FALSE;
  if (!enabled || !au_find_name(AU_OUTPUT, EQ_SINK))
    return; /* the config written on start carries the gains */
  GString *props = g_string_new("{ params = [");
  for (int i = 0; i < EQ_BANDS; i++) {
    char gain[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(gain, sizeof gain, "%.2f", gains[i]);
    g_string_append_printf(props, " \"bL%d:Gain\" %s \"bR%d:Gain\" %s", i + 1, gain, i + 1, gain);
  }
  if (limiter_active()) {
    char db[G_ASCII_DTOSTR_BUF_SIZE], rel[G_ASCII_DTOSTR_BUF_SIZE];
    g_string_append_printf(props, " \"lim:Limit (dB)\" %s \"lim:Release time (s)\" %s",
                           g_ascii_formatd(db, sizeof db, "%.1f", limit_db),
                           g_ascii_formatd(rel, sizeof rel, "%.3f", release_s));
  }
  g_string_append(props, " ] }");
  g_autoptr(GError) err = NULL;
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "pw-cli", "set-param", EQ_SINK, "Props", props->str, NULL);
  g_string_free(props, TRUE);
  if (!p) {
    app_log(LOG_ERR, "pw-cli: %s", err->message);
    return;
  }
  live_running = TRUE;
  g_subprocess_wait_check_async(p, NULL, live_done, NULL);
}

static void live_update(void) {
  if (live_running)
    live_again = TRUE; /* sent with the latest values once the running call ends */
  else
    live_send();
}

/* ---------- public ---------- */

gboolean eq_enabled(void) { return enabled; }
const char *eq_target(void) { return target; }
float eq_gain(int band) { return band >= 0 && band < EQ_BANDS ? gains[band] : 0; }

void eq_set_gain(int band, float db) {
  if (band < 0 || band >= EQ_BANDS)
    return;
  gains[band] = CLAMP(roundf(db * 2) / 2, -EQ_MAX_DB, EQ_MAX_DB); /* 0.5 dB steps */
  live_update();
  save_later();
  app_dirty();
}

void eq_apply_preset(int idx) {
  if (idx < 0 || idx >= eq_npresets)
    return;
  for (int i = 0; i < EQ_BANDS; i++)
    gains[i] = presets[idx][i];
  live_update();
  save_later();
  app_log(LOG_OK, "Equalizer preset: %s", eq_preset_names[idx]);
  app_dirty();
}

const char *eq_preset_match(void) {
  for (int p = 0; p < eq_npresets; p++) {
    int i = 0;
    while (i < EQ_BANDS && fabsf(gains[i] - presets[p][i]) < 0.01f)
      i++;
    if (i == EQ_BANDS)
      return eq_preset_names[p];
  }
  return NULL;
}

/* the EQ must play into a real output, never into itself */
/* this run's output: the chosen one if present, otherwise a stand-in */
static const char *pick_target(void) {
  AuEntry *def = au_default(AU_OUTPUT);
  if (target && au_find_name(AU_OUTPUT, target))
    return target;
  if (def && g_strcmp0(def->name, EQ_SINK) != 0)
    return def->name;
  GPtrArray *l = au_list(AU_OUTPUT);
  for (guint i = 0; i < l->len; i++) {
    AuEntry *e = l->pdata[i];
    if (e->device != PA_INVALID_INDEX)
      return e->name;
  }
  return target;
}

void eq_enable(gboolean on) {
  if (on == enabled)
    return;
  g_autofree char *path = conf_path();
  if (on) {
    const char *t = pick_target();
    g_free(run_target);
    run_target = g_strdup(t);
    if (!target) /* first use: remember it as the choice */
      target = g_strdup(t);
    enabled = TRUE;
    write_conf();
    smart_expect_default(EQ_SINK); /* everything plays through the EQ */
    watch_appear();
    AuEntry *out = run_target ? au_find_name(AU_OUTPUT, run_target) : NULL;
    app_log(LOG_OK, "Equalizer on · plays into %s%s", out ? out->label : "the default output",
            g_strcmp0(run_target, target) ? " (chosen output not present)" : "");
  } else {
    smart_cancel_default(EQ_SINK);
    if (appear_id)
      g_source_remove(appear_id);
    appear_id = 0;
    /* hand the default back before the EQ output disappears */
    const char *back = run_target ? run_target : target;
    AuEntry *eq = au_find_name(AU_OUTPUT, EQ_SINK), *out = back ? au_find_name(AU_OUTPUT, back) : NULL;
    if (eq && au_is_default(eq) && out)
      au_set_default(out);
    enabled = FALSE;
    if (g_unlink(path) != 0 && errno != ENOENT)
      app_log(LOG_ERR, "Removing %s failed: %s", path, g_strerror(errno));
    app_log(LOG_OK, "Equalizer off");
  }
  save_state();
  restart_service();
  app_dirty();
}

void eq_set_target(const char *sink) {
  if (!sink || g_strcmp0(sink, EQ_SINK) == 0 || (g_strcmp0(sink, target) == 0 && g_strcmp0(sink, run_target) == 0))
    return;
  g_free(target);
  target = g_strdup(sink);
  g_free(run_target);
  run_target = g_strdup(sink);
  save_state();
  if (enabled) {
    write_conf();
    restart_service();
    watch_appear();
  }
  AuEntry *out = au_find_name(AU_OUTPUT, sink);
  app_log(LOG_OK, "Equalizer plays into %s", out ? out->label : sink);
}

gboolean eq_limiter(void) { return limiter; }

void eq_set_limiter(gboolean on) {
  if (on && !eq_limiter_available()) {
    app_log(LOG_WARN, "The limiter needs swh-plugins:  sudo apt install swh-plugins");
    return;
  }
  limiter = on;
  save_state();
  if (enabled) {
    write_conf();
    restart_service();
    watch_appear();
  }
  if (on)
    app_log(LOG_OK, "Equalizer limiter on · ceiling %.1f dB · release %.0f ms", limit_db, release_s * 1000);
  else
    app_log(LOG_OK, "Equalizer limiter off");
  app_dirty();
}

float eq_limit_db(void) { return limit_db; }
float eq_release_s(void) { return release_s; }

void eq_set_limit(float db) {
  limit_db = CLAMP(roundf(db * 10) / 10, EQ_LIMIT_MIN, 0);
  live_update();
  save_later();
  app_log(LOG_OK, "Limiter ceiling %.1f dB", limit_db);
  app_dirty();
}

void eq_set_release(float s) {
  release_s = CLAMP(s, EQ_RELEASE_MIN, EQ_RELEASE_MAX);
  live_update();
  save_later();
  app_log(LOG_OK, "Limiter release %.0f ms", release_s * 1000);
  app_dirty();
}

/* the EQ output (re)appeared: changes made while filter-chain was starting
 * could not be sent, so send the full current state */
void eq_sink_ready(void) {
  live_update();
}
