#include "config.h"
#include "app.h"

Config cfg;
static GHashTable *apps;    /* key → AppMem */
static GHashTable *aliases; /* device/card name → alias */
static guint save_id;

const ConfigOpt config_opts[] = {
  {"auto_switch",   "Switch to newly plugged-in devices",   &cfg.auto_switch,   TRUE},
  {"remember_apps", "Remember volume and device per app",   &cfg.remember_apps, TRUE},
};
const int config_nopts = G_N_ELEMENTS(config_opts);

static void mem_free(AppMem *m) {
  g_free(m->device);
  g_free(m);
}

static char *config_path(void) {
  return g_build_filename(g_get_user_config_dir(), "audio-manager", "config.ini", NULL);
}

void config_load(void) {
  g_autofree char *path = config_path();
  g_autoptr(GKeyFile) kf = g_key_file_new();
  gboolean have = g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);

  for (int i = 0; i < config_nopts; i++) {
    const ConfigOpt *o = &config_opts[i];
    g_autoptr(GError) err = NULL;
    gboolean v = have ? g_key_file_get_boolean(kf, "settings", o->key, &err) : o->def;
    *o->value = err ? o->def : v;
  }

  if (!apps)
    apps = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)mem_free);
  if (!aliases)
    aliases = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  g_hash_table_remove_all(aliases); /* reloads must drop removed ones */
  g_auto(GStrv) akeys = have ? g_key_file_get_keys(kf, "aliases", NULL, NULL) : NULL;
  for (char **k = akeys; k && *k; k++) {
    char *v = g_key_file_get_string(kf, "aliases", *k, NULL);
    if (v && *v)
      g_hash_table_replace(aliases, g_strdup(*k), v);
    else
      g_free(v);
  }
  g_auto(GStrv) groups = have ? g_key_file_get_groups(kf, NULL) : NULL;
  for (char **g = groups; g && *g; g++) {
    if (!g_str_has_prefix(*g, "app ") || !g_key_file_has_key(kf, *g, "volume", NULL))
      continue;
    AppMem *m = g_new0(AppMem, 1);
    m->percent = g_key_file_get_integer(kf, *g, "volume", NULL);
    m->mute = g_key_file_get_boolean(kf, *g, "mute", NULL);
    m->balance = g_key_file_get_double(kf, *g, "balance", NULL);
    m->device = g_key_file_get_string(kf, *g, "device", NULL);
    g_hash_table_replace(apps, g_strdup(*g + 4), m);
  }
}

void config_save(void) {
  g_autofree char *path = config_path();
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GKeyFile) kf = g_key_file_new();

  for (int i = 0; i < config_nopts; i++)
    g_key_file_set_boolean(kf, "settings", config_opts[i].key, *config_opts[i].value);

  GHashTableIter it;
  gpointer key, val;
  g_hash_table_iter_init(&it, aliases);
  while (g_hash_table_iter_next(&it, &key, &val))
    g_key_file_set_string(kf, "aliases", key, val);

  g_hash_table_iter_init(&it, apps);
  while (g_hash_table_iter_next(&it, &key, &val)) {
    AppMem *m = val;
    g_autofree char *group = g_strconcat("app ", key, NULL);
    g_key_file_set_integer(kf, group, "volume", m->percent);
    g_key_file_set_boolean(kf, group, "mute", m->mute);
    char bal[G_ASCII_DTOSTR_BUF_SIZE];
    g_key_file_set_value(kf, group, "balance", g_ascii_formatd(bal, sizeof bal, "%.2f", m->balance));
    if (m->device)
      g_key_file_set_string(kf, group, "device", m->device);
  }

  g_autoptr(GError) err = NULL;
  if (g_mkdir_with_parents(dir, 0700) != 0 || !g_key_file_save_to_file(kf, path, &err))
    app_log(LOG_ERR, "Saving config failed: %s", err ? err->message : dir);
}

const AppMem *config_app(const char *key) {
  return key ? g_hash_table_lookup(apps, key) : NULL;
}

static gboolean save_later(gpointer ud) {
  (void)ud;
  save_id = 0;
  config_save();
  return G_SOURCE_REMOVE;
}

void config_app_set(const char *key, int percent, gboolean mute, float balance, const char *device) {
  AppMem *m = g_new0(AppMem, 1);
  m->percent = percent;
  m->mute = mute;
  m->balance = balance;
  m->device = g_strdup(device);
  g_hash_table_replace(apps, g_strdup(key), m);
  if (save_id)
    g_source_remove(save_id);
  save_id = g_timeout_add(1000, save_later, NULL);
}

void config_flush(void) {
  if (save_id) {
    g_source_remove(save_id);
    save_later(NULL);
  }
}

const char *config_alias(const char *name) {
  return name && aliases ? g_hash_table_lookup(aliases, name) : NULL;
}

gboolean config_set_alias(const char *name, const char *alias) {
  for (const char *p = name; p && *p; p++)
    if (*p == '=' || *p == '[' || *p == ']' || (guchar)*p < 0x20)
      return FALSE; /* not usable as an ini key */
  if (alias && *alias)
    g_hash_table_replace(aliases, g_strdup(name), g_strdup(alias));
  else
    g_hash_table_remove(aliases, name);
  config_save();
  return TRUE;
}

GHashTable *config_aliases(void) { return aliases; }
