#include "preset.h"
#include "app.h"
#include "audio.h"
#include <stdlib.h>
#include <string.h>

#define PROFILE_SETTLE_MS 1500 /* profile switches recreate sinks/sources */

static char *presets_path(void) {
  return g_build_filename(g_get_user_config_dir(), "audio-manager", "presets.ini", NULL);
}

static GKeyFile *load(void) {
  GKeyFile *kf = g_key_file_new();
  g_autofree char *path = presets_path();
  g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
  return kf;
}

static gboolean store(GKeyFile *kf) {
  g_autofree char *path = presets_path();
  g_autofree char *dir = g_path_get_dirname(path);
  g_autoptr(GError) err = NULL;
  if (g_mkdir_with_parents(dir, 0700) == 0 && g_key_file_save_to_file(kf, path, &err))
    return TRUE;
  app_log(LOG_ERR, "Saving presets failed: %s", err ? err->message : dir);
  return FALSE;
}

/* names and device names become ini group names / keys */
static gboolean ini_safe(const char *s) {
  if (!s || !*s)
    return FALSE;
  for (const char *p = s; *p; p++)
    if (*p == '[' || *p == ']' || *p == '=' || (guchar)*p < 0x20)
      return FALSE;
  return TRUE;
}

static char *group(const char *name) {
  return g_strconcat("preset ", name, NULL);
}

static gint name_cmp(gconstpointer a, gconstpointer b) {
  return g_utf8_collate(*(char *const *)a, *(char *const *)b);
}

GStrv preset_names(void) {
  g_autoptr(GKeyFile) kf = load();
  g_auto(GStrv) groups = g_key_file_get_groups(kf, NULL);
  GPtrArray *out = g_ptr_array_new();
  for (char **g = groups; g && *g; g++)
    if (g_str_has_prefix(*g, "preset "))
      g_ptr_array_add(out, g_strdup(*g + 7));
  g_ptr_array_sort(out, name_cmp);
  g_ptr_array_add(out, NULL);
  return (GStrv)g_ptr_array_free(out, FALSE);
}

static void save_devices(GKeyFile *kf, const char *grp, AuKind k, const char *prefix) {
  GPtrArray *l = au_list(k);
  for (guint i = 0; i < l->len; i++) {
    AuEntry *e = l->pdata[i];
    if (e->monitor || !e->has_vol || !ini_safe(e->name))
      continue;
    g_autofree char *key = g_strconcat(prefix, e->name, NULL);
    char bal[G_ASCII_DTOSTR_BUF_SIZE];
    g_ascii_formatd(bal, sizeof bal, "%.2f", au_balance(e));
    g_autofree char *val = g_strdup_printf("%d;%d;%s;%s", au_percent(e), e->mute, bal, e->active ? e->active : "");
    g_key_file_set_string(kf, grp, key, val);
  }
}

gboolean preset_save(const char *name) {
  if (!au_ready()) {
    app_log(LOG_WARN, "Not connected to the sound server");
    return FALSE;
  }
  if (!ini_safe(name)) {
    app_log(LOG_WARN, "Preset names can't be empty or contain [ ] =");
    return FALSE;
  }
  g_autoptr(GKeyFile) kf = load();
  g_autofree char *grp = group(name);
  g_key_file_remove_group(kf, grp, NULL);
  AuEntry *out = au_default(AU_OUTPUT), *in = au_default(AU_INPUT);
  if (out)
    g_key_file_set_string(kf, grp, "default.output", out->name);
  if (in)
    g_key_file_set_string(kf, grp, "default.input", in->name);
  GPtrArray *cards = au_list(AU_CARD);
  for (guint i = 0; i < cards->len; i++) {
    AuEntry *c = cards->pdata[i];
    if (c->active && ini_safe(c->name)) {
      g_autofree char *key = g_strconcat("card.", c->name, NULL);
      g_key_file_set_string(kf, grp, key, c->active);
    }
  }
  save_devices(kf, grp, AU_OUTPUT, "out.");
  save_devices(kf, grp, AU_INPUT, "in.");
  if (!store(kf))
    return FALSE;
  app_log(LOG_OK, "Preset \"%s\" saved", name);
  return TRUE;
}

/* second phase, after card profiles had time to recreate their devices */
typedef struct Apply Apply;
#define PORT_SETTLE_MS 600 /* WirePlumber restores a port's own volume after a switch */

struct Apply {
  char *name;
  gboolean again; /* second pass after port switches: volumes only matter now */
};

static gboolean apply_devices(gpointer data) {
  Apply *a = data;
  g_autofree char *name = a->name;
  gboolean again = a->again;
  g_free(a);
  gboolean ports = FALSE;
  g_autoptr(GKeyFile) kf = load();
  g_autofree char *grp = group(name);
  g_auto(GStrv) keys = g_key_file_get_keys(kf, grp, NULL, NULL);
  int missing = 0;
  for (char **k = keys; k && *k; k++) {
    gboolean out = g_str_has_prefix(*k, "out."), in = g_str_has_prefix(*k, "in.");
    if (!out && !in)
      continue;
    AuEntry *e = au_find_name(out ? AU_OUTPUT : AU_INPUT, *k + (out ? 4 : 3));
    g_autofree char *val = g_key_file_get_string(kf, grp, *k, NULL);
    g_auto(GStrv) f = g_strsplit(val ? val : "", ";", 4);
    if (!e || g_strv_length(f) != 4) {
      missing++;
      continue;
    }
    if (*f[3] && g_strcmp0(e->active, f[3]) != 0 && !again)
      ports |= au_set_option(e, f[3]);
    au_set_volume(e, atoi(f[0]));
    if (au_can_balance(e))
      au_set_balance(e, (float)g_ascii_strtod(f[2], NULL));
    if (e->mute != (atoi(f[1]) != 0))
      au_set_mute(e, atoi(f[1]) != 0);
  }
  const char *def_keys[] = {"default.output", "default.input"};
  for (int i = 0; i < 2; i++) {
    g_autofree char *dev = g_key_file_get_string(kf, grp, def_keys[i], NULL);
    AuEntry *e = dev ? au_find_name(i ? AU_INPUT : AU_OUTPUT, dev) : NULL;
    if (e && !au_is_default(e))
      au_set_default(e);
    else if (dev && !e)
      missing++;
  }
  if (ports) { /* set the volumes once more after WirePlumber's port restore */
    Apply *b = g_new0(Apply, 1);
    b->name = g_steal_pointer(&name);
    b->again = TRUE;
    g_timeout_add(PORT_SETTLE_MS, apply_devices, b);
    return G_SOURCE_REMOVE;
  }
  if (missing)
    app_log(LOG_WARN, "Preset \"%s\" applied · %d saved device%s not present", name, missing, missing == 1 ? "" : "s");
  else
    app_log(LOG_OK, "Preset \"%s\" applied", name);
  return G_SOURCE_REMOVE;
}

static Apply *apply_new(const char *name) {
  Apply *a = g_new0(Apply, 1);
  a->name = g_strdup(name);
  return a;
}

gboolean preset_apply(const char *name) {
  if (!au_ready()) {
    app_log(LOG_WARN, "Not connected to the sound server");
    return FALSE;
  }
  g_autoptr(GKeyFile) kf = load();
  g_autofree char *grp = group(name);
  g_auto(GStrv) keys = g_key_file_get_keys(kf, grp, NULL, NULL);
  if (!keys) {
    app_log(LOG_WARN, "Preset \"%s\" not found", name);
    return FALSE;
  }
  int switched = 0;
  for (char **k = keys; *k; k++) {
    if (!g_str_has_prefix(*k, "card."))
      continue;
    AuEntry *c = au_find_name(AU_CARD, *k + 5);
    g_autofree char *profile = g_key_file_get_string(kf, grp, *k, NULL);
    if (c && profile && g_strcmp0(c->active, profile) != 0 && au_set_option(c, profile))
      switched++;
  }
  if (switched)
    g_timeout_add(PROFILE_SETTLE_MS, apply_devices, apply_new(name));
  else
    apply_devices(apply_new(name));
  return TRUE;
}

gboolean preset_delete(const char *name) {
  g_autoptr(GKeyFile) kf = load();
  g_autofree char *grp = group(name);
  if (!g_key_file_remove_group(kf, grp, NULL) || !store(kf))
    return FALSE;
  app_log(LOG_INFO, "Preset \"%s\" deleted", name);
  return TRUE;
}
