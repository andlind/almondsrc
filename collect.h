#ifndef ALMOND_COLLECTOR_STRUCTURES_HEADER
#define ALMOND_COLLECTOR_STRUCTURES_HEADER

#include <stdbool.h>
#include <stdio.h>
#include <json-c/json.h>

struct json_object *create_labels_json(void);
struct json_object *read_labels(const char *path);
struct json_object *get_system_info(bool verbose);
struct json_object *parse_perfdata(const char *output);
int write_plugin_metrics(FILE *file, const char *prefix, const char *hostname,
                         const char *name, const char *description,
                         const char *output, int status, bool perfdata);

#endif
