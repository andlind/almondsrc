#ifndef ALMOND_API_AUDIT_H
#define ALMOND_API_AUDIT_H

#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>
#include <openssl/crypto.h>

#include "api.h"
#include "logger.h"

enum { API_AUDIT_USER_SIZE = 128 };

/* Each record contains a display name followed by the token as its last field. */
static bool authenticate_api_token(const char *path, struct json_object *value,
                                   char *user, size_t user_size)
{
    if (!value || !json_object_is_type(value, json_type_string))
        return false;
    const char *token = json_object_get_string(value);
    const size_t token_length = (size_t)json_object_get_string_len(value);
    if (!token_length)
        return false;

    FILE *file = fopen(path, "r");
    if (!file) {
        writeLog("Could not read the API token file.", 1, 0);
        return false;
    }

    char *line = NULL;
    size_t capacity = 0;
    ssize_t length;
    bool matched = false;
    while ((length = getline(&line, &capacity, file)) >= 0) {
        if (memchr(line, '\0', (size_t)length))
            continue;

        char *name = line;
        char *end = line + length;
        while (name < end && isspace((unsigned char)*name))
            ++name;
        if (name == end || *name == '#')
            continue;
        while (end > name && isspace((unsigned char)end[-1]))
            --end;

        char *secret = end;
        while (secret > name && !isspace((unsigned char)secret[-1]))
            --secret;
        if (secret == name || (size_t)(end - secret) != token_length ||
            CRYPTO_memcmp(secret, token, token_length) != 0)
            continue;

        char *name_end = secret;
        while (name_end > name && isspace((unsigned char)name_end[-1]))
            --name_end;
        *name_end = '\0';
        snprintf(user, user_size, "%s", name);
        matched = true;
        break;
    }
    free(line);
    fclose(file);
    return matched;
}

/* Log the selected API operation, using fixed labels instead of request fields. */
static const char *api_audit_operation(int action)
{
    static const char *const operations[] = {
        [API_READ] = "plugin.read",
        [API_MONITOR] = "plugin.monitor",
        [API_RUN] = "plugin.run",
        [API_EXECUTE_AND_READ] = "plugin.execute-and-read",
        [API_GET_METRICS] = "metrics.read",
        [API_READ_ALL] = "plugins.read-all",
        [API_DRY_RUN] = "plugin.dry-run",
        [API_EXECUTE_GARDENER] = "gardener.run",
        [API_ENABLE_TIMETUNER] = "timetuner.enable",
        [API_DISABLE_TIMETUNER] = "timetuner.disable",
        [API_ENABLE_GARDENER] = "gardener.enable",
        [API_DISABLE_GARDENER] = "gardener.disable",
        [API_ENABLE_CLEARCACHE] = "clearcache.enable",
        [API_DISABLE_CLEARCACHE] = "clearcache.disable",
        [API_ENABLE_QUICKSTART] = "quickstart.enable",
        [API_DISABLE_QUICKSTART] = "quickstart.disable",
        [API_ENABLE_STANDALONE] = "standalone.enable",
        [API_DISABLE_STANDALONE] = "standalone.disable",
        [API_ENABLE_PUSH] = "push.enable",
        [API_DISABLE_PUSH] = "push.disable",
        [API_ENABLE_METRICS_PUSH] = "metricspush.enable",
        [API_DISABLE_METRICS_PUSH] = "metricspush.disable",
        [API_ENABLE_COLLECTOR] = "collector.enable",
        [API_DISABLE_COLLECTOR] = "collector.disable",
        [API_COLLECTOR_METADATA] = "collector.metadata",
        [API_COLLECTOR_METRICS] = "collector.metrics",
        [API_COLLECTOR_SYSTEM] = "collector.system",
        [API_COLLECTOR_VERBOSE] = "collector.verbose",
        [API_COLLECTOR_STATE] = "collector.state",
        [API_SET_SCHEDULER_TYPE] = "set.scheduler",
        [API_SET_PLUGINOUTPUT] = "set.pluginoutput",
        [API_SET_SAVEONEXIT] = "set.saveonexit",
        [API_SET_SLEEP] = "set.sleep",
        [API_SET_HOSTNAME] = "set.hostname",
        [API_SET_METRICSPREFIX] = "set.metricsprefix",
        [API_SET_JSONFILENAME] = "set.jsonfilename",
        [API_SET_METRICSFILENAME] = "set.metricsfilename",
        [API_SET_MAINTENANCE_STATUS] = "plugin.maintenance",
        [API_SET_PUSH_URL] = "set.pushurl",
        [API_SET_PUSH_PORT] = "set.pushport",
        [API_SET_PUSH_INTERVAL] = "set.pushinterval",
        [API_GET_PLUGINOUTPUT] = "get.pluginoutput",
        [API_GET_SLEEP] = "get.sleep",
        [API_GET_SAVEONEXIT] = "get.saveonexit",
        [API_GET_HOSTNAME] = "get.hostname",
        [API_GET_METRICSPREFIX] = "get.metricsprefix",
        [API_GET_JSONFILENAME] = "get.jsonfilename",
        [API_GET_METRICSFILENAME] = "get.metricsfilename",
        [API_GET_PLUGIN_RELOAD_TS] = "check.pluginconfigts",
        [API_GET_SCHEDULER] = "get.scheduler",
        [API_GET_PUSH_URL] = "get.pushurl",
        [API_GET_PUSH_PORT] = "get.pushport",
        [API_GET_PUSH_INTERVAL] = "get.pushinterval",
        [API_GET_INVENTORY_FULL] = "inventory.full",
        [API_GET_INVENTORY_CHANGES] = "inventory.changes",
        [API_GET_INVENTORY] = "inventory.read",
        [API_CHECK_PLUGIN_CONFIG] = "check.pluginconfig",
        [API_RELOAD_ALMOND] = "reload.almond",
        [API_RELOAD_CONFIG_HARD] = "reload.plugins.hard",
        [API_RELOAD_CONFIG_SOFT] = "reload.plugins.soft",
        [API_ALMOND_VERSION] = "almond.version",
        [API_ALMOND_STATUS] = "almond.status",
        [API_ALMOND_PLUGINSTATUS] = "almond.plugins",
        [API_ALMOND_METRICS] = "almond.metrics",
#ifdef API_SET_KAFKATAG
        [API_SET_KAFKATAG] = "set.kafkatag",
        [API_SET_KAFKA_START_ID] = "set.kafkastartid",
        [API_SET_KAFKATOPIC] = "set.kafkatopic",
        [API_GET_KAFKATAG] = "get.kafkatag",
        [API_GET_KAFKATOPIC] = "get.kafkatopic",
        [API_GET_KAFKA_START_ID] = "get.kafkastartid",
#endif
    };
    if (action < 0 || (size_t)action >= sizeof(operations) / sizeof(operations[0]))
        return NULL;
    return operations[action];
}

static void audit_api_request(const char *user, bool jwt, int action, int plugin_id)
{
    const char *operation = api_audit_operation(action);
    if (!user || !operation)
        return;

    char identity[API_AUDIT_USER_SIZE];
    size_t pos = 0;
    for (; user[pos] && pos + 1 < sizeof(identity); ++pos) {
        const unsigned char ch = (unsigned char)user[pos];
        identity[pos] = ch < 32 || ch == 127 || ch == '\'' || ch == '\\' ? '_' : (char)ch;
    }
    identity[pos] = '\0';

    const char *source = jwt ? "IAM" : "token";
    char message[256];
    if (plugin_id > 0) {
        snprintf(message, sizeof(message), "User '%s' requested API '%s' (%s, plugin ID %d).",
                 identity, operation, source, plugin_id);
    } else {
        snprintf(message, sizeof(message), "User '%s' requested API '%s' (%s).",
                 identity, operation, source);
    }
    writeLog(message, 0, 0);
}

#endif
