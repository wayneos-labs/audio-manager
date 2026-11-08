#pragma once
#include <glib.h>

typedef struct {
  gboolean auto_switch;
  gboolean remember_apps;
} Config;

typedef struct {
  const char *key;
  const char *label;
  gboolean *value;
  gboolean def;
} ConfigOpt;

/* remembered per app ("play:<app id>" / "rec:<app id>") */
typedef struct {
  int percent;
  gboolean mute;
  float balance;
  char *device; /* sink/source name, NULL = leave as is */
} AppMem;

extern Config cfg;
extern const ConfigOpt config_opts[];
extern const int config_nopts;

void config_load(void);
void config_save(void);
const AppMem *config_app(const char *key);
/* stores and saves shortly after (key repeat would otherwise write per step) */
void config_app_set(const char *key, int percent, gboolean mute, float balance, const char *device);
void config_flush(void); /* writes a pending save now */
/* device/card display names chosen by the user ([aliases]) */
const char *config_alias(const char *name);
GHashTable *config_aliases(void); /* name → alias, borrowed */
gboolean config_set_alias(const char *name, const char *alias); /* NULL/"" removes; FALSE if name unusable */
