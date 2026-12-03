#ifndef ALMOND_PLUGINS_H
#define ALMOND_PLUGINS_H

#include <stdbool.h>
#include <stddef.h>
#include <json-c/json.h>
#include "data.h"

#ifndef MAX_PLUGINS
#define MAX_PLUGINS 256
#endif

extern bool enableCollector;
extern bool collector_metadata;
extern char *pluginDeclarationFile;
extern size_t pluginoutput_size;
extern int g_plugin_count;
extern PluginItem **g_plugins;
extern PluginItem *g_plugin_map;
extern struct json_object *plugin_labels;
extern int decCount;

int countDeclarations(char *file_name);
void run_plugin(PluginItem *item);
int init_plugins(void);
/* The caller serializes access to the live collection during reload. */
int reload_plugins(bool preserve_state);
int validate_plugin_declarations(const char *path, int *count);
void destroy_plugins(void);
size_t getPluginCount(void);
PluginItem *getPluginItem(size_t index);

#endif
