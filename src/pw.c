#include "pw.h"
#include "app.h"
#include <gio/gio.h>
#include <stdlib.h>
#include <errno.h>
#include <glib/gstdio.h>
#include <string.h>

typedef struct {
  PwSettingsCb cb;
  gpointer ud;
} Fetch;

/* value of key in lines like: update: id:0 key:'clock.rate' value:'48000' type:'' */
static char *meta_value(const char *out, const char *key) {
  g_autofree char *needle = g_strdup_printf("key:'%s' value:'", key);
  const char *p = strstr(out, needle);
  if (!p)
    return NULL;
  p += strlen(needle);
  const char *end = strchr(p, '\'');
  return end ? g_strndup(p, end - p) : NULL;
}

static int meta_int(const char *out, const char *key) {
  g_autofree char *v = meta_value(out, key);
  return v ? atoi(v) : 0;
}

static void fetch_done(GObject *src, GAsyncResult *res, gpointer data) {
  Fetch *f = data;
  g_autofree char *out = NULL;
  g_autoptr(GError) err = NULL;
  if (!g_subprocess_communicate_utf8_finish(G_SUBPROCESS(src), res, &out, NULL, &err) ||
      !g_subprocess_get_successful(G_SUBPROCESS(src)) || !strstr(out, "clock.rate")) {
    app_log(LOG_ERR, "Reading PipeWire settings failed%s%s", err ? ": " : "", err ? err->message : "");
    f->cb(NULL, f->ud);
  } else {
    PwSettings s = {
      .rate = meta_int(out, "clock.rate"),
      .force_rate = meta_int(out, "clock.force-rate"),
      .quantum = meta_int(out, "clock.quantum"),
      .min_quantum = meta_int(out, "clock.min-quantum"),
      .max_quantum = meta_int(out, "clock.max-quantum"),
      .force_quantum = meta_int(out, "clock.force-quantum"),
      .allowed = meta_value(out, "clock.allowed-rates"),
    };
    f->cb(&s, f->ud);
    g_free(s.allowed);
  }
  g_free(f);
}

void pw_settings_fetch(PwSettingsCb cb, gpointer ud) {
  g_autoptr(GError) err = NULL;
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "pw-metadata", "-n", "settings", NULL);
  if (!p) {
    app_log(LOG_ERR, "pw-metadata: %s", err->message);
    cb(NULL, ud);
    return;
  }
  Fetch *f = g_new0(Fetch, 1);
  f->cb = cb;
  f->ud = ud;
  g_subprocess_communicate_utf8_async(p, NULL, NULL, fetch_done, f);
}

static void set_done(GObject *src, GAsyncResult *res, gpointer data) {
  g_autofree char *key = data;
  g_autoptr(GError) err = NULL;
  if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &err))
    app_log(LOG_ERR, "Setting %s failed: %s", key, err->message);
}

void pw_settings_set(const char *key, int value) {
  g_autoptr(GError) err = NULL;
  char v[16];
  g_snprintf(v, sizeof v, "%d", value);
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "pw-metadata", "-n", "settings", "0", key, v, NULL);
  if (!p) {
    app_log(LOG_ERR, "pw-metadata: %s", err->message);
    return;
  }
  g_subprocess_wait_check_async(p, NULL, set_done, g_strdup(key));
}

/* ---------- persistent defaults ---------- */

#define PERSIST_FILE "50-audio-manager.conf"

static char *persist_path(void) {
  return g_build_filename(g_get_user_config_dir(), "pipewire", "pipewire.conf.d", PERSIST_FILE, NULL);
}

const char *pw_persist_path_display(void) {
  return "~/.config/pipewire/pipewire.conf.d/" PERSIST_FILE;
}

/* number after "key =" in our own file */
static int conf_int(const char *text, const char *key) {
  g_autofree char *needle = g_strconcat(key, " =", NULL);
  const char *p = strstr(text, needle);
  return p ? atoi(p + strlen(needle)) : 0;
}

void pw_persist_load(int *rate, int *quantum) {
  g_autofree char *path = persist_path();
  g_autofree char *text = NULL;
  *rate = *quantum = 0;
  if (!g_file_get_contents(path, &text, NULL, NULL))
    return;
  *rate = conf_int(text, "default.clock.rate");
  *quantum = conf_int(text, "default.clock.quantum");
}

gboolean pw_persist_save(int rate, int quantum) {
  g_autofree char *path = persist_path();
  if (!rate && !quantum) {
    if (g_unlink(path) != 0 && errno != ENOENT)
      app_log(LOG_ERR, "Removing %s failed: %s", path, g_strerror(errno));
    return FALSE;
  }
  GString *s = g_string_new("# Written by audio-manager (settings: sample rate / buffer size).\n"
                            "# Read when PipeWire starts; delete this file to undo.\n"
                            "context.properties = {\n");
  if (rate)
    g_string_append_printf(s, "    default.clock.rate = %d\n    default.clock.allowed-rates = [ %d ]\n", rate, rate);
  if (quantum)
    g_string_append_printf(s, "    default.clock.quantum = %d\n", quantum);
  g_string_append(s, "}\n");
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GError) err = NULL;
  gboolean ok = g_mkdir_with_parents(dir, 0755) == 0 && g_file_set_contents(path, s->str, -1, &err);
  if (!ok)
    app_log(LOG_ERR, "Saving %s failed: %s", path, err ? err->message : g_strerror(errno));
  g_string_free(s, TRUE);
  return ok;
}

