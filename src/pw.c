#include "pw.h"
#include "app.h"
#include <gio/gio.h>
#include <stdlib.h>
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
