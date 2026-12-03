#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#define HASH_NONFATAL_OOM 1
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <json-c/json.h>
#include "uthash.h"
#include "plugins.h"
#include "collect.h"
#include "heal.h"
#include "logger.h"
#include "main.h"

typedef struct {
    PluginItem **items;
    PluginItem *by_name;
    struct json_object *labels;
    int count;
} PluginSet;

extern char *pluginDir;
extern volatile sig_atomic_t is_stopping;
int check_plugin_exists(const char *directory, const char *command);

static void free_item(PluginItem *item)
{
    free(item->name);
    free(item->description);
    free(item->command);
    free(item->output.retString);
    free(item);
}

static void free_set(PluginSet *set)
{
    PluginItem *item, *next;
    HASH_ITER(hh, set->by_name, item, next) {
        HASH_DEL(set->by_name, item);
        free_item(item);
    }
    free(set->items);
    json_object_put(set->labels);
    *set = (PluginSet){0};
}

static char *trim_declaration(char *text)
{
    while (isspace((unsigned char)*text))
        ++text;
    size_t length = strlen(text);
    while (length && isspace((unsigned char)text[length - 1]))
        text[--length] = '\0';
    return text;
}

static void declaration_error(const char *path, size_t line, const char *reason)
{
    char message[512];
    snprintf(message, sizeof message, "%s:%zu: %s", path, line, reason);
    writeLog(message, LOG_ERROR, 0);
}

static struct json_object *parse_labels(const char *text)
{
    if (!*text)
        return json_object_new_string("none");
    size_t length = strlen(text);
    if (*text != '{' || length >= INT_MAX)
        return NULL;

    struct json_tokener *parser = json_tokener_new();
    if (!parser)
        return NULL;
    json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
    struct json_object *labels = json_tokener_parse_ex(parser, text, (int)length + 1);
    bool valid = json_tokener_get_error(parser) == json_tokener_success &&
                 json_object_is_type(labels, json_type_object);
    json_tokener_free(parser);
    if (valid)
        return labels;
    json_object_put(labels);
    return NULL;
}

static bool add_field(struct json_object *object, const char *key, struct json_object *value)
{
    if (!value)
        return false;
    if (object && json_object_object_add(object, key, value) == 0)
        return true;
    json_object_put(value);
    return false;
}

static bool append_labels(PluginSet *set, const PluginItem *item, const char *text)
{
    struct json_object *entry = json_object_new_object();
    if (!entry || !add_field(entry, "id", json_object_new_int(item->id)) ||
        !add_field(entry, "service", json_object_new_string(item->name)) ||
        !add_field(entry, "labels", parse_labels(text)) ||
        json_object_array_add(set->labels, entry) != 0) {
        json_object_put(entry);
        return false;
    }
    return true;
}

static const char *add_declaration(PluginSet *set, char *line, bool check_executable)
{
    if (set->count == MAX_PLUGINS)
        return "Too many plugin declarations.";

    char *end = strchr(line, ']');
    if (*line != '[' || !end || end == line + 1)
        return "Expected a nonempty [service_name].";
    *end = '\0';
    char *name = line + 1;
    if (strchr(name, '['))
        return "Invalid service name.";

    char *fields[4];
    char *cursor = end + 1;
    for (size_t i = 0; i < 3; ++i) {
        char *separator = strchr(cursor, ';');
        if (!separator)
            return "Expected description;command;active;interval.";
        *separator = '\0';
        fields[i] = trim_declaration(cursor);
        cursor = separator + 1;
    }
    fields[3] = trim_declaration(cursor);
    if (!*fields[0] || !*fields[1])
        return "Description and command are required.";
    if (strcmp(fields[2], "0") != 0 && strcmp(fields[2], "1") != 0)
        return "Active must be 0 or 1.";

    char *remaining;
    errno = 0;
    long interval = strtol(fields[3], &remaining, 10);
    if (remaining == fields[3] || errno == ERANGE || interval <= 0 || interval > INT_MAX / 60)
        return "Expected a positive interval in minutes.";
    char *labels = trim_declaration(remaining);
    if (*labels && *labels != '{')
        return "Expected a JSON object after the interval.";

    PluginItem *existing;
    HASH_FIND_STR(set->by_name, name, existing);
    if (existing)
        return "Duplicate service name.";

    bool active = fields[2][0] == '1';
    if (check_executable && active && !check_plugin_exists(pluginDir, fields[1]))
        return "Active plugin is missing or is not executable.";

    PluginItem *item = calloc(1, sizeof *item);
    if (!item)
        return "Could not allocate plugin declaration.";
    item->id = set->count;
    item->name = strdup(name);
    item->description = strdup(fields[0]);
    item->command = strdup(fields[1]);
    item->output.retString = strdup("");
    if (!item->name || !item->description || !item->command || !item->output.retString) {
        free_item(item);
        return "Could not allocate plugin fields.";
    }
    item->active = active;
    item->interval = (int)interval;
    item->touched = true;
    item->statusChanged[0] = '0';
    item->output.retCode = 3;
    item->output.prevRetCode = 3;

    if (!append_labels(set, item, labels)) {
        free_item(item);
        return "Invalid labels JSON or failure allocating labels.";
    }
    HASH_ADD_KEYPTR(hh, set->by_name, item->name, strlen(item->name), item);
    if (!item->hh.tbl) {
        free_item(item);
        return "Could not allocate the plugin name index.";
    }
    set->items[set->count++] = item;
    return NULL;
}

static int read_declarations(const char *path, bool check_executable, PluginSet *set)
{
    FILE *file = path ? fopen(path, "re") : NULL;
    if (!file) {
        declaration_error(path ? path : "plugins.conf", 0, "Could not open plugin declarations.");
        return -1;
    }

    struct stat before, after;
    if (fstat(fileno(file), &before) != 0) {
        fclose(file);
        declaration_error(path, 0, "Could not read plugin file metadata.");
        return -1;
    }

    char *buffer = NULL;
    size_t capacity = 0;
    size_t line = 0;
    const char *error = NULL;
    set->items = calloc(MAX_PLUGINS, sizeof *set->items);
    set->labels = json_object_new_array();
    if (!set->items || !set->labels)
        error = "Could not allocate the new plugin set.";

    while (!error) {
        errno = 0;
        ssize_t length = getline(&buffer, &capacity, file);
        if (length < 0) {
            if (ferror(file) || errno)
                error = "Could not read plugin declarations.";
            break;
        }
        ++line;
        if (memchr(buffer, '\0', (size_t)length)) {
            error = "Unexpected NUL byte.";
            break;
        }
        char *text = trim_declaration(buffer);
        if (*text && *text != '#')
            error = add_declaration(set, text, check_executable);
    }
    free(buffer);
    if (!error && (fstat(fileno(file), &after) != 0 ||
                   before.st_size != after.st_size ||
                   before.st_mtim.tv_sec != after.st_mtim.tv_sec ||
                   before.st_mtim.tv_nsec != after.st_mtim.tv_nsec))
        error = "Plugin file changed while being read.";
    if (fclose(file) != 0 && !error)
        error = "Could not close plugin declarations.";
    if (error) {
        declaration_error(path, line, error);
        free_set(set);
        return -1;
    }
    if (set->count == 0) {
        free(set->items);
        set->items = NULL;
    } else {
        PluginItem **items = realloc(set->items, (size_t)set->count * sizeof *set->items);
        if (items)
            set->items = items;
    }
    return 0;
}

static bool same_executable(const char *left, const char *right)
{
    size_t length = strcspn(left, " \t");
    return length == strcspn(right, " \t") && memcmp(left, right, length) == 0;
}

static void preserve_result(PluginItem *item, PluginItem *old)
{
    free(item->output.retString);
    item->output = old->output;
    old->output.retString = NULL;
    item->nextRun = old->nextRun;
    memcpy(item->lastRunTimestamp, old->lastRunTimestamp, sizeof item->lastRunTimestamp);
    memcpy(item->nextRunTimestamp, old->nextRunTimestamp, sizeof item->nextRunTimestamp);
    memcpy(item->lastChangeTimestamp, old->lastChangeTimestamp, sizeof item->lastChangeTimestamp);
    memcpy(item->statusChanged, old->statusChanged, sizeof item->statusChanged);
    memcpy(item->statusChangedAt, old->statusChangedAt, sizeof item->statusChangedAt);
    item->statusInitialized = old->statusInitialized;
    item->statusChangedValue = old->statusChangedValue;
    item->statusChangedAtEpoch = old->statusChangedAtEpoch;
    item->statusDuration = old->statusDuration;
    memcpy(item->history, old->history, sizeof item->history);
    item->historyCount = old->historyCount;
    item->alert_last_sent_state = old->alert_last_sent_state;
    item->alert_state_initialized = old->alert_state_initialized;
    item->alert_slack_sent = old->alert_slack_sent;
    item->alert_email_sent = old->alert_email_sent;
    item->alert_ilert_sent = old->alert_ilert_sent;
    item->alert_prometheus_sent = old->alert_prometheus_sent;
    item->alert_pagerduty_sent = old->alert_pagerduty_sent;
    item->alert_opsgenie_sent = old->alert_opsgenie_sent;
    item->heal_attempted = old->heal_attempted;
}

static int replace_plugins(bool preserve_state, bool initial_load)
{
    PluginSet next = {0};
    if (read_declarations(pluginDeclarationFile, true, &next) != 0)
        return -1;

    bool run_now[MAX_PLUGINS] = {false};
    PluginSet previous = {g_plugins, g_plugin_map, plugin_labels, g_plugin_count};
    if (!initial_load)
        heal_invalidate_checks();
    for (int i = 0; i < next.count; ++i) {
        PluginItem *item = next.items[i];
        PluginItem *old = NULL;
        if (preserve_state)
            HASH_FIND_STR(previous.by_name, item->name, old);
        if (old && same_executable(item->command, old->command))
            preserve_result(item, old);
        else
            run_now[i] = !initial_load && item->active;
    }

    g_plugins = next.items;
    g_plugin_map = next.by_name;
    plugin_labels = next.labels;
    g_plugin_count = decCount = next.count;
    free_set(&previous);

    for (int i = 0; i < next.count && !is_stopping; ++i) {
        if (run_now[i])
            run_plugin(next.items[i]);
    }
    return 0;
}

int init_plugins(void)
{
    return replace_plugins(false, true);
}

int reload_plugins(bool preserve_state)
{
    return replace_plugins(preserve_state, false);
}

int validate_plugin_declarations(const char *path, int *count)
{
    PluginSet set = {0};
    int result = read_declarations(path, true, &set);
    if (result == 0 && count)
        *count = set.count;
    free_set(&set);
    return result;
}

struct json_object *read_labels(const char *path)
{
    PluginSet set = {0};
    if (read_declarations(path, false, &set) != 0)
        return NULL;
    struct json_object *labels = set.labels;
    set.labels = NULL;
    free_set(&set);
    return labels;
}

void destroy_plugins(void)
{
    PluginSet set = {g_plugins, g_plugin_map, plugin_labels, g_plugin_count};
    g_plugins = NULL;
    g_plugin_map = NULL;
    plugin_labels = NULL;
    g_plugin_count = decCount = 0;
    free_set(&set);
}

size_t getPluginCount(void)
{
    return (size_t)g_plugin_count;
}

PluginItem *getPluginItem(size_t index)
{
    return index < getPluginCount() ? g_plugins[index] : NULL;
}
