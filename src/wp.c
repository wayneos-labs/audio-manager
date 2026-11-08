#include "wp.h"
#include "app.h"
#include "audio.h"
#include "config.h"
#include <errno.h>
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <string.h>

#define RULES_FILE "51-audio-manager.lua"
#define DEFAULTS_DELAY_MS 3000 /* WirePlumber needs a moment to bring devices back */

gboolean wp_can_rename(const char *name) {
  return name && (g_str_has_prefix(name, "alsa_") || g_str_has_prefix(name, "bluez_"));
}

static void lua_str(GString *s, const char *v) {
  g_string_append_c(s, '"');
  for (const char *p = v; *p; p++) {
    if (*p == '"' || *p == '\\')
      g_string_append_c(s, '\\');
    if (*p == '\n')
      g_string_append(s, "\\n");
    else
      g_string_append_c(s, *p);
  }
  g_string_append_c(s, '"');
}

/* one rule: cards match device.name, nodes node.name */
static void add_rule(GString *s, const char *monitor, const char *name, const char *alias) {
  gboolean card = strstr(name, "_card.") != NULL;
  const char *key = card ? "device" : "node";
  g_string_append_printf(s, "table.insert(%s.rules, {\n  matches = { { { \"%s.name\", \"equals\", ", monitor, key);
  lua_str(s, name);
  g_string_append_printf(s, " } } },\n  apply_properties = { [\"%s.description\"] = ", key);
  lua_str(s, alias);
  g_string_append(s, " },\n})\n");
}

static void write_rules(const char *dir, const char *monitor, const char *prefix) {
  g_autofree char *path = g_build_filename(g_get_user_config_dir(), "wireplumber", dir, RULES_FILE, NULL);
  GString *s = g_string_new("-- Written by audio-manager: device names chosen there (n).\n"
                            "-- Read when WirePlumber starts; delete this file to undo.\n");
  gsize empty = s->len;
  GHashTableIter it;
  gpointer name, alias;
  GHashTable *all = config_aliases();
  g_hash_table_iter_init(&it, all);
  while (g_hash_table_iter_next(&it, &name, &alias))
    if (g_str_has_prefix(name, prefix))
      add_rule(s, monitor, name, alias);
  if (s->len == empty) {
    if (g_unlink(path) != 0 && errno != ENOENT)
      app_log(LOG_ERR, "Removing %s failed: %s", path, g_strerror(errno));
  } else {
    g_autofree char *d = g_path_get_dirname(path);
    g_autoptr(GError) err = NULL;
    if (g_mkdir_with_parents(d, 0755) != 0 || !g_file_set_contents(path, s->str, -1, &err))
      app_log(LOG_ERR, "Saving %s failed: %s", path, err ? err->message : g_strerror(errno));
  }
  g_string_free(s, TRUE);
}

void wp_write_aliases(void) {
  write_rules("main.lua.d", "alsa_monitor", "alsa_");
  write_rules("bluetooth.lua.d", "bluez_monitor", "bluez_");
}

/* ---------- restart ---------- */

typedef struct {
  char *out, *in; /* default output / input names before the restart */
} Defaults;

static gboolean restore_defaults(gpointer data) {
  Defaults *d = data;
  const char *names[] = {d->out, d->in};
  for (int k = 0; k < 2; k++) {
    AuEntry *e = names[k] ? au_find_name(k ? AU_INPUT : AU_OUTPUT, names[k]) : NULL;
    if (e && !au_is_default(e))
      au_set_default(e);
  }
  app_log(LOG_OK, "WirePlumber restarted · device names updated");
  g_free(d->out);
  g_free(d->in);
  g_free(d);
  return G_SOURCE_REMOVE;
}

static void restarted(GObject *src, GAsyncResult *res, gpointer data) {
  g_autoptr(GError) err = NULL;
  if (!g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &err)) {
    app_log(LOG_ERR, "Restarting WirePlumber failed: %s", err->message);
    Defaults *d = data;
    g_free(d->out);
    g_free(d->in);
    g_free(d);
    return;
  }
  g_timeout_add(DEFAULTS_DELAY_MS, restore_defaults, data);
}

void wp_restart(void) {
  g_autoptr(GError) err = NULL;
  g_autoptr(GSubprocess) p = g_subprocess_new(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
                                              &err, "systemctl", "--user", "restart", "wireplumber.service", NULL);
  if (!p) {
    app_log(LOG_ERR, "systemctl: %s", err->message);
    return;
  }
  Defaults *d = g_new0(Defaults, 1);
  AuEntry *out = au_default(AU_OUTPUT), *in = au_default(AU_INPUT);
  d->out = out ? g_strdup(out->name) : NULL;
  d->in = in ? g_strdup(in->name) : NULL;
  app_log(LOG_INFO, "Restarting WirePlumber…");
  g_subprocess_wait_check_async(p, NULL, restarted, d);
}
