#define _GNU_SOURCE
#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <json-c/json.h>

#include "api.h"
#include "configuration.h"
#include "data.h"
#include "logger.h"
#include "main.h"
#include "api_request_state.h"
#include "plugins.h"
#include "prometheus_metrics.h"
#include "uthash.h"
#include "utils.h"
#include "version.h"

#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
# ifdef USE_AVRO
#  include "mod_avro.h"
# else
#  include "mod_kafka.h"
# endif
# include "kafkaapi.h"
#endif

/* The scheduler and its plugin workers use the same mutex. */
extern pthread_mutex_t mtx;
extern bool pluginResultToFile;
void writePluginResultToFile(int, int);
#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
extern bool enableKafkaExport;
void writeToKafkaTopic(int, int);
#endif

static const char *plugin_status_name(int status)
{
    switch (status) {
        case 0: return "OK";
        case 1: return "WARNING";
        case 2: return "CRITICAL";
        default: return "UNKNOWN";
    }
}

/* Called with mtx held. */
static PluginItem *api_plugin(int id)
{
    if (!g_plugins || id < 0 || id >= g_plugin_count)
        return NULL;
    return g_plugins[id];
}

static bool valid_flags(int flags)
{
    return flags >= 0 && flags <= 100;
}

static char *api_plugin_name(const PluginItem *item)
{
    char *name = strdup(item->name ? item->name : "");
    if (name) {
        removeChar(name, '[');
        removeChar(name, ']');
    }
    return name;
}

/* json-c owns the child after a successful insertion. */
static bool json_field(json_object *object, const char *key, json_object *value)
{
    if (!value)
        return false;
    if (object && json_object_object_add(object, key, value) == 0)
        return true;
    json_object_put(value);
    return false;
}

static bool json_text(json_object *object, const char *key, const char *value)
{
    return json_field(object, key, json_object_new_string(value ? value : ""));
}

static bool json_output(json_object *object, const char *key, const char *output)
{
    const char *text = output ? output : "";
    size_t length = strlen(text);
    while (length > 0 && isspace((unsigned char)text[length - 1]))
        --length;
    return length <= INT_MAX &&
        json_field(object, key, json_object_new_string_len(text, (int)length));
}

static void set_response(char *response)
{
    free(socket_message);
    socket_message = response;
}

static void reply_json(json_object *object)
{
    if (object) {
        const char *text = json_object_to_json_string_ext(object, JSON_C_TO_STRING_PRETTY);
        char *response;
        if (text && asprintf(&response, "%s\n", text) >= 0) {
            json_object_put(object);
            set_response(response);
            return;
        }
        json_object_put(object);
    }
    writeLog("Failed to build API response.", 2, 0);
    set_response(NULL);
    constructSocketMessage("almond", "Failed to prepare API response");
}

static void reply_text(const char *key, const char *value)
{
    json_object *object = json_object_new_object();
    if (!json_text(object, key, value)) {
        json_object_put(object);
        object = NULL;
    }
    reply_json(object);
}

static void invalid_check(void)
{
    reply_text("almond", "Invalid check - no such plugin or flag");
}

static bool add_status_history(json_object *object, const PluginItem *item)
{
    if (!json_text(object, "previousStatus", plugin_status_name(item->output.prevRetCode)) ||
        !json_field(object, "statusChanged", json_object_new_boolean(item->statusChanged[0] == '1')) ||
        !json_text(object, "statusChangedAt", item->statusChangedAt) ||
        !json_field(object, "statusDuration", json_object_new_int64(item->statusDuration)))
        return false;

    json_object *history = json_object_new_array();
    if (!history)
        return false;
    for (size_t i = 0; i < (size_t)item->historyCount && i < PLUGIN_HISTORY_SIZE; ++i) {
        json_object *entry = json_object_new_object();
        if (!json_text(entry, "state", plugin_status_name(item->history[i].statusCode)) ||
            !json_text(entry, "timestamp", item->history[i].timestamp) ||
            json_object_array_add(history, entry) != 0) {
            json_object_put(entry);
            json_object_put(history);
            return false;
        }
    }
    return json_field(object, "history", history);
}

static bool add_plugin_result(json_object *object, const PluginItem *item, const char *name,
                              const PluginOutput *output, const char *last_run, bool include_state)
{
    char code[32];
    snprintf(code, sizeof code, "%d", output->retCode);
    if (!json_text(object, "name", name) ||
        !json_text(object, "description", item->description) ||
        !json_text(object, "pluginStatus", plugin_status_name(output->retCode)) ||
        !json_text(object, "pluginStatusCode", code) ||
        !json_output(object, "pluginOutput", output->retString))
        return false;

    if (include_state &&
        (!json_text(object, "pluginStatusChanged", item->statusChanged) ||
         !json_text(object, "lastChange", item->lastChangeTimestamp) ||
         !add_status_history(object, item)))
        return false;

    return json_text(object, "lastRun", last_run) &&
        (!include_state || json_text(object, "nextScheduledRun", item->nextRunTimestamp));
}

static json_object *execution_response(const PluginItem *item, const char *name,
                                       const PluginOutput *output, int flags, bool dry_run,
                                       const char *last_run)
{
    json_object *root = json_object_new_object();
    if (!json_text(root, dry_run ? "dryExecutePlugin" : "executePlugin", name)) {
        json_object_put(root);
        return NULL;
    }

    json_object *result = json_object_new_object();
    bool added_result = flags == API_FLAGS_VERBOSE || flags == API_DRY_RUN
        ? add_plugin_result(result, item, name, output, last_run, !dry_run)
        : json_output(result, "returnString", output->retString);
    if (!added_result) {
        json_object_put(result);
        json_object_put(root);
        return NULL;
    }
    if (!json_field(root, "result", result)) {
        json_object_put(root);
        return NULL;
    }
    return root;
}

static char *plugin_command(const PluginItem *item, const char *args)
{
    if (!pluginDir || !item->command)
        return NULL;

    char *command;
    if (!args)
        return asprintf(&command, "%s/%s", pluginDir, item->command) >= 0 ? command : NULL;

    const char *program = item->command + strspn(item->command, " \t");
    size_t length = strcspn(program, " \t");
    if (length == 0 || length > INT_MAX)
        return NULL;
    return asprintf(&command, "%s/%.*s %s", pluginDir, (int)length, program, args) >= 0
        ? command : NULL;
}

static bool capture_plugin_output(const char *command, PluginOutput *output)
{
    /* Keep a terminated, bounded last line and drain the rest of stdout. */
    size_t capacity = pluginoutput_size;
    if (!command || capacity == 0)
        return false;

    char *buffer = malloc(capacity);
    if (!buffer)
        return false;

    TrackedPopen process = tracked_popen(command);
    if (!process.fp) {
        writeLog("Failed to start API plugin.", 2, 0);
        free(buffer);
        return false;
    }

    add_plugin_pid(process.pid);
    size_t length = 0;
    bool end_of_line = false;
    int ch;
    while ((ch = fgetc(process.fp)) != EOF) {
        if (end_of_line)
            length = 0;
        end_of_line = ch == '\n';
        if (!end_of_line && length < capacity - 1)
            buffer[length++] = (char)ch;
    }
    bool read_error = ferror(process.fp);
    int status = tracked_pclose(&process);
    remove_plugin_pid(process.pid);
    if (read_error || status < 0) {
        writeLog("Failed to read or collect API plugin result.", 2, 0);
        free(buffer);
        return false;
    }

    while (length > 0 && isspace((unsigned char)buffer[length - 1]))
        --length;
    buffer[length] = '\0';
    output->retString = buffer;
    output->retCode = status;
    return true;
}

static json_object *monitor_response(const char *description, const char *output, int code)
{
    json_object *object = json_object_new_object();
    if (!json_text(object, "plugin", description) ||
        !json_output(object, "output", output) ||
        !json_field(object, "returncode", json_object_new_int(code))) {
        json_object_put(object);
        return NULL;
    }
    return object;
}

typedef struct {
    char *metric;
    double warning;
    double critical;
    bool above;
} MonitorSettings;

static bool read_threshold(const char *token, const char *short_name, const char *long_name,
                           char **remaining, double *value)
{
    size_t short_len = strlen(short_name);
    size_t long_len = strlen(long_name);
    const char *number;
    if (strcmp(token, short_name) == 0 || strcmp(token, long_name) == 0)
        number = strtok_r(NULL, " \t", remaining);
    else if (strncmp(token, short_name, short_len) == 0)
        number = token + short_len;
    else if (strncmp(token, long_name, long_len) == 0 && token[long_len] == '=')
        number = token + long_len + 1;
    else
        return true;

    if (!number || !*number)
        return false;
    if (*number == '=')
        ++number;
    char *end;
    errno = 0;
    double parsed = strtod(number, &end);
    if (end == number || errno == ERANGE || !isfinite(parsed))
        return false;
    if (*end == '%')
        ++end;
    if (*end != '\0')
        return false;
    *value = parsed;
    return true;
}

static char *trim_setting(char *text)
{
    text += strspn(text, " \t\r\n");
    size_t length = strlen(text);
    while (length > 0 && isspace((unsigned char)text[length - 1]))
        --length;
    text[length] = '\0';
    return text;
}

static bool parse_monitor_settings(char *args, MonitorSettings *settings)
{
    char *separator = args ? strchr(args, ';') : NULL;
    if (!separator)
        return false;

    *separator = '\0';
    settings->metric = separator + 1;
    char *direction = strchr(settings->metric, ':');
    if (direction) {
        *direction++ = '\0';
        direction = trim_setting(direction);
        if (strcmp(direction, "above") == 0)
            settings->above = true;
        else if (*direction && strcmp(direction, "below") != 0)
            return false;
    }
    settings->metric = trim_setting(settings->metric);
    if (!*settings->metric)
        return false;

    char *remaining = NULL;
    for (char *option = strtok_r(args, " \t", &remaining); option;
         option = strtok_r(NULL, " \t", &remaining)) {
        if (strncmp(option, "-w", 2) == 0 || strncmp(option, "--warning", 9) == 0) {
            if (!read_threshold(option, "-w", "--warning", &remaining, &settings->warning))
                return false;
        } else if (strncmp(option, "-c", 2) == 0 || strncmp(option, "--critical", 10) == 0) {
            if (!read_threshold(option, "-c", "--critical", &remaining, &settings->critical))
                return false;
        }
    }
    return true;
}

/* Perfdata labels may be quoted when they contain spaces. */
static bool find_metric_value(const char *metrics, const char *name, double *value)
{
    size_t name_length = strlen(name);
    while (*metrics) {
        metrics += strspn(metrics, " \t\r\n");
        bool quoted = *metrics == '\'';
        const char *label = metrics + quoted;
        size_t length = strcspn(label, quoted ? "'" : "= \t\r\n");
        metrics = label + length;
        if (quoted && *metrics == '\'')
            ++metrics;
        if (*metrics == '=' && length == name_length && memcmp(label, name, length) == 0) {
            const char *start = metrics + 1;
            char *end;
            errno = 0;
            double parsed = strtod(start, &end);
            if (!isspace((unsigned char)*start) && end != start &&
                errno != ERANGE && isfinite(parsed)) {
                *value = parsed;
                return true;
            }
            return false;
        }
        metrics += strcspn(metrics, " \t\r\n");
    }
    return false;
}

static json_object *monitor_value_response(const PluginItem *item, const char *output,
                                           int id, char *settings_text)
{
    const char *metrics = output ? strchr(output, '|') : NULL;
    if (!metrics) {
        char message[80];
        snprintf(message, sizeof message, "Item with ID %d does not provide metrics.", id);
        json_object *object = json_object_new_object();
        if (!json_text(object, "customCheck", message)) {
            json_object_put(object);
            return NULL;
        }
        return object;
    }

    MonitorSettings settings = {0};
    if (!parse_monitor_settings(settings_text, &settings))
        return monitor_response(item->description, "UNKNOWN: Invalid custom check options", 3);

    char *description;
    if (asprintf(&description, "%s %s", item->description ? item->description : "",
                 settings.metric) < 0)
        return NULL;

    char message[512];
    int status = 3;
    double value;
    if (!find_metric_value(metrics + 1, settings.metric, &value)) {
        snprintf(message, sizeof message, "UNKNOWN: Metric '%s' not found or invalid. Metrics found = %s",
                 settings.metric, metrics + 1);
    } else {
        const char *direction = settings.above ? "above" : "below";
        bool critical = settings.above ? value > settings.critical : value < settings.critical;
        bool warning = settings.above ? value > settings.warning : value < settings.warning;
        status = critical ? 2 : warning ? 1 : 0;
        if (status == 0)
            snprintf(message, sizeof message, "OK: %s=%.2f", settings.metric, value);
        else
            snprintf(message, sizeof message, "%s: %s=%.2f %s %.15g",
                     plugin_status_name(status), settings.metric, value,
                     direction, critical ? settings.critical : settings.warning);
    }

    json_object *object = monitor_response(description, message, status);
    free(description);
    return object;
}

static void clear_monitor_arguments(void)
{
    free(customMonitorVals);
    customMonitorVals = NULL;
    free(api_args);
    api_args = NULL;
}

static void api_monitor(int id, bool hard, bool value_only)
{
    pthread_mutex_lock(&mtx);
    PluginItem *item = api_plugin(id);
    if (!item) {
        pthread_mutex_unlock(&mtx);
        clear_monitor_arguments();
        reply_text("monitor", "Error: Incorrect plugin id or name");
        return;
    }

    PluginOutput output = item->output;
    char *command = NULL;
    bool captured = false;
    if (hard) {
        command = plugin_command(item, NULL);
        captured = capture_plugin_output(command, &output);
    }

    json_object *response;
    if (hard && !captured)
        response = monitor_response(item->description, "Failed to run plugin", -1);
    else if (value_only)
        response = monitor_value_response(item, output.retString, id, customMonitorVals);
    else
        response = monitor_response(item->description, output.retString, output.retCode);
    pthread_mutex_unlock(&mtx);

    if (captured)
        free(output.retString);
    free(command);
    clear_monitor_arguments();
    reply_json(response);
}

void apiMonitorItem(int id, int flags)
{
    switch (flags) {
        case API_MONITOR_SOFT: apiMonitorSoftItem(id); break;
        case API_MONITOR_SOFT_VALUE: apiMonitorItemSoftValue(id); break;
        case API_MONITOR_HARD: apiMonitorHardItem(id); break;
        case API_MONITOR_HARD_VALUE: apiMonitorItemHardValue(id); break;
        default:
            clear_monitor_arguments();
            reply_text("monitor", "Error: Incorrect flag is set");
    }
}

void apiMonitorSoftItem(int id)
{
    api_monitor(id, false, false);
}

void apiMonitorHardItem(int id)
{
    api_monitor(id, true, false);
}

void apiMonitorItemSoftValue(int id)
{
    api_monitor(id, false, true);
}

void apiMonitorItemHardValue(int id)
{
    api_monitor(id, true, true);
}

void apiReadData(int id, int flags)
{
    pthread_mutex_lock(&mtx);
    const PluginItem *item = api_plugin(id);
    if (!item || !valid_flags(flags)) {
        pthread_mutex_unlock(&mtx);
        invalid_check();
        return;
    }

    char *name = api_plugin_name(item);
    json_object *response = json_object_new_object();
    bool added = name && (flags == API_FLAGS_VERBOSE
        ? add_plugin_result(response, item, name, &item->output, item->lastRunTimestamp, true)
        : json_output(response, name, item->output.retString));
    pthread_mutex_unlock(&mtx);

    free(name);
    if (!added) {
        json_object_put(response);
        response = NULL;
    }
    reply_json(response);
}

static void reschedule_plugin(const PluginItem *item)
{
    if (!timeScheduler)
        return;
    for (int i = 0; scheduler && i < decCount; ++i) {
        if (scheduler[i].id == item->id) {
            scheduler[i].timestamp = item->nextRun;
            break;
        }
    }
    rescheduleChecks();
}

static void format_time(char *buffer, size_t capacity, time_t timestamp, bool utc)
{
    struct tm tm;
    buffer[0] = '\0';
    if (utc ? gmtime_r(&timestamp, &tm) != NULL : localtime_r(&timestamp, &tm) != NULL)
        strftime(buffer, capacity, utc ? "%Y-%m-%dT%H:%M:%SZ" : "%Y-%m-%d %H:%M:%S", &tm);
}

/* Takes ownership of output->retString on a successful run. */
static void record_argument_run(PluginItem *item, const PluginOutput *output, time_t now)
{
    int previous = item->output.retCode;
    free(item->output.retString);
    item->output.retString = output->retString;
    item->output.retCode = output->retCode;
    item->output.prevRetCode = previous;

    item->statusChangedValue = item->statusInitialized && previous != output->retCode;
    item->statusChanged[0] = item->statusChangedValue ? '1' : '0';
    item->statusChanged[1] = '\0';
    if (item->statusChangedValue) {
        format_time(item->lastChangeTimestamp, sizeof item->lastChangeTimestamp, now, false);
    }
    if (!item->statusInitialized || item->statusChangedValue) {
        item->statusChangedAtEpoch = now;
        format_time(item->statusChangedAt, sizeof item->statusChangedAt, now, true);
    }
    item->statusDuration = now > item->statusChangedAtEpoch
        ? (long)difftime(now, item->statusChangedAtEpoch) : 0;
    item->statusInitialized = true;

    size_t retained = (size_t)item->historyCount;
    if (retained >= PLUGIN_HISTORY_SIZE)
        retained = PLUGIN_HISTORY_SIZE - 1;
    memmove(&item->history[1], &item->history[0], retained * sizeof item->history[0]);
    item->history[0].statusCode = output->retCode;
    format_time(item->history[0].timestamp, sizeof item->history[0].timestamp, now, true);
    item->historyCount = retained + 1;

    format_time(item->lastRunTimestamp, sizeof item->lastRunTimestamp, now, false);
    item->nextRun = now + (time_t)item->interval * 60;
    format_time(item->nextRunTimestamp, sizeof item->nextRunTimestamp, item->nextRun, false);
    reschedule_plugin(item);
    if (logPluginOutput) {
        char *log_line;
        if (asprintf(&log_line, "%s : %s", item->name ? item->name : "", output->retString) >= 0) {
            writeLog(log_line, 0, 0);
            free(log_line);
        }
    }
    if (pluginResultToFile)
        writePluginResultToFile(item->id, 0);
#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
    if (enableKafkaExport)
        writeToKafkaTopic(item->id, 0);
#endif
}

void apiDryRun(int id)
{
    pthread_mutex_lock(&mtx);
    const PluginItem *item = api_plugin(id);
    if (!item) {
        pthread_mutex_unlock(&mtx);
        invalid_check();
        return;
    }

    char *name = api_plugin_name(item);
    char *command = name ? plugin_command(item, NULL) : NULL;
    PluginOutput output = {0};
    bool captured = capture_plugin_output(command, &output);
    pthread_mutex_unlock(&mtx);

    json_object *response = json_object_new_object();
    if (!name || !json_text(response, "dryExecutePlugin", name) ||
        !json_output(response, "pluginOutput:", captured ? output.retString : "Failed to run plugin")) {
        json_object_put(response);
        response = NULL;
    }
    free(output.retString);
    free(command);
    free(name);
    reply_json(response);
}

static void api_run(int id, int flags, bool read_result)
{
    pthread_mutex_lock(&mtx);
    PluginItem *item = api_plugin(id);
    if (!item || !valid_flags(flags)) {
        pthread_mutex_unlock(&mtx);
        invalid_check();
        return;
    }

    char *name = api_plugin_name(item);
    json_object *response = NULL;
    if (name && (read_result || flags == API_FLAGS_VERBOSE)) {
        run_plugin(item);
        reschedule_plugin(item);
        if (read_result) {
            response = execution_response(item, name, &item->output, flags, false,
                                          item->lastRunTimestamp);
        } else {
            response = json_object_new_object();
            if (!json_text(response, "executePlugin", name) ||
                !json_output(response, "pluginOutput:", item->output.retString)) {
                json_object_put(response);
                response = NULL;
            }
        }
    } else if (name) {
        response = json_object_new_object();
        if (json_text(response, "executePlugin", name)) {
            char plugin_id[32];
            snprintf(plugin_id, sizeof plugin_id, "%d", id);
            setApiCmdFile("execute", plugin_id);
        } else {
            json_object_put(response);
            response = NULL;
        }
    }
    pthread_mutex_unlock(&mtx);
    free(name);
    reply_json(response);
}

void apiRunPlugin(int id, int flags)
{
    api_run(id, flags, false);
}

void apiRunAndRead(int id, int flags)
{
    api_run(id, flags, true);
}

void runPluginArgs(int id, int flags, int action)
{
    char *args = api_args;
    api_args = NULL;

    pthread_mutex_lock(&mtx);
    PluginItem *item = api_plugin(id);
    if (!item || !valid_flags(flags)) {
        pthread_mutex_unlock(&mtx);
        free(args);
        invalid_check();
        return;
    }

    char *name = api_plugin_name(item);
    char *command = name && args ? plugin_command(item, args) : NULL;
    PluginOutput output = {0};
    json_object *response = NULL;
    if (capture_plugin_output(command, &output)) {
        time_t now = time(NULL);
        bool dry_run = action == API_DRY_RUN;
        if (dry_run) {
            char last_run[32];
            format_time(last_run, sizeof last_run, now, false);
            response = execution_response(item, name, &output, flags, true, last_run);
            free(output.retString);
        } else {
            record_argument_run(item, &output, now);
            response = execution_response(item, name, &item->output, flags, false,
                                          item->lastRunTimestamp);
        }
    } else {
        response = json_object_new_object();
        if (!json_text(response, "failedToRun", command ? command : "Failed to prepare plugin command")) {
            json_object_put(response);
            response = NULL;
        }
    }
    pthread_mutex_unlock(&mtx);

    free(command);
    free(name);
    free(args);
    reply_json(response);
}

void apiGetMetrics(void)
{
    char *path;
    if (asprintf(&path, "%s/%s", storeDir, metricsFileName) < 0) {
        reply_text("return_info", "Could not read metrics file. No results found.");
        return;
    }
    apiReadFile(path, 2);
    free(path);
}

struct json_object *getInventory(int type)
{
    json_object *root = json_object_from_file(inventoryFileName);
    if (!root)
        return NULL;

    switch (type) {
        case 0:
            return root;
        case 1: {
            json_object *changes;
            json_object *result = json_object_object_get_ex(root, "changes", &changes)
                ? json_object_get(changes) : json_object_new_array();
            json_object_put(root);
            return result;
        }
        case 2:
            json_object_object_del(root, "changes");
            return root;
        default:
            json_object_put(root);
            return NULL;
    }
}

void apiGetInventory(int type)
{
    json_object *inventory = getInventory(type);
    if (inventory)
        reply_json(inventory);
    else
        reply_text("inventory", "Error: Could not read existing inventory");
}

static void reply_number_as_text(const char *key, intmax_t value)
{
    char number[sizeof(value) * CHAR_BIT + 2];
    snprintf(number, sizeof number, "%jd", value);
    reply_text(key, number);
}

void apiGetVars(int variable)
{
    switch (variable) {
#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
        case 1:
            reply_text("kafkatag", kafka_tag ? kafka_tag : "NULL");
            break;
#endif
        case 2: reply_text("metricsprefix", metricsOutputPrefix); break;
        case 3: reply_text("jsonfilename", jsonFileName); break;
        case 4: reply_text("metricsfilename", metricsFileName); break;
#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
        case 5: {
            const char *topic = useKafkaConfigFile ? getKafkaTopic() : kafka_topic;
            reply_text("kafkatopic", topic ? topic : "NULL");
            break;
        }
#endif
        case 6: reply_number_as_text("schedulersleep", schedulerSleep); break;
        case 7: reply_text("saveonexit", saveOnExit ? "true" : "false"); break;
        case 8: reply_text("pluginoutput", logPluginOutput ? "true" : "false"); break;
#if !defined(USE_MINIMAL) && !defined(ALMOND_API_MINIMAL_BUILD)
        case 9: reply_number_as_text("kafkastartid", kafka_start_id); break;
#endif
        case 10: reply_number_as_text("pluginslastchangets", tPluginFile); break;
        case 11: reply_text("scheduler", external_scheduler ? "external" : "internal"); break;
        case 12: reply_text("pushurl", push_url ? push_url : "NULL"); break;
        case 13: reply_number_as_text("pushport", push_port); break;
        case 14: reply_number_as_text("pushinterval", push_interval); break;
        default: reply_text("getvar", "No matching object found");
    }
}

void apiShowStatus(bool showAsMetrics)
{
    json_object *status = collectAlmondStatus(hostName, VERSION, decCount);
    if (!showAsMetrics) {
        reply_json(status);
        return;
    }
    char *response = writePrometheusMetrics(status);
    json_object_put(status);
    if (response)
        set_response(response);
    else
        reply_text("almond", "Error: Failed to create status response");
}

void apiShowPluginStatus(void)
{
    int counts[4] = {0};
    int number_of_checks = 0;
    pthread_mutex_lock(&mtx);
    for (int id = 0; id < g_plugin_count; ++id) {
        const PluginItem *item = api_plugin(id);
        if (!item)
            continue;
        int code = item->output.retCode;
        ++counts[code >= 0 && code <= 2 ? code : 3];
        ++number_of_checks;
    }
    pthread_mutex_unlock(&mtx);

    json_object *object = json_object_new_object();
    if (!json_field(object, "number_of_checks", json_object_new_int(number_of_checks)) ||
        !json_field(object, "ok", json_object_new_int(counts[0])) ||
        !json_field(object, "warning", json_object_new_int(counts[1])) ||
        !json_field(object, "critical", json_object_new_int(counts[2])) ||
        !json_field(object, "unknown", json_object_new_int(counts[3]))) {
        json_object_put(object);
        object = NULL;
    }
    reply_json(object);
}

void apiShowVersion(void)
{
    reply_text("version", VERSION);
}

void apiGetHostName(void)
{
    reply_text("hostname", hostName);
}

void apiCheckPluginConf(void)
{
    reply_text("pluginconfiguration",
               check_plugin_conf_file(pluginDeclarationFile) == 0 ? "true" : "false");
}

void apiReadFile(char *file_name, int type)
{
    FILE *file = fopen(file_name, "r");
    char *response = NULL;
    if (file) {
        if (fseek(file, 0, SEEK_END) == 0) {
            long length = ftell(file);
            if (length >= 0 && (uintmax_t)length < SIZE_MAX &&
                fseek(file, 0, SEEK_SET) == 0) {
                size_t size = (size_t)length;
                response = malloc(size + 1);
                if (response) {
                    size_t bytes_read = fread(response, 1, size, file);
                    if (bytes_read == size && !ferror(file)) {
                        response[bytes_read] = '\0';
                    } else {
                        writeLog("Short read while preparing API file response.", 1, 0);
                        free(response);
                        response = NULL;
                    }
                }
            }
        }
        fclose(file);
    }

    if (response)
        set_response(response);
    else
        reply_text("return_info", type == 2
                   ? "Could not read metrics file. No results found."
                   : "Could not read almond file. No results found.");
}

void createUpdateFile(PluginItem *item, char name[3]) {
    FILE *fp;
    char filename[30];
	/* build the full filename and verify it fits into the buffer */
	int written = snprintf(filename, sizeof(filename), "/opt/almond/api_cmd/%s.udf", name);
	if (written < 0 || (size_t)written >= sizeof(filename)) {
		writeLog("Could not create update file path.", 1, 0);
		return;
	}

	fp = fopen(filename, "w");
    if (!fp) {
        fprintf(stderr, "Failed to open %s: %s\n", filename, strerror(errno));
        return;
    }

    /* write the fields */
    fprintf(fp, "item_id\t%d\n", item->id);
    fprintf(fp, "item_name\t%s\n", item->name);
    fprintf(fp, "item_lastruntimestamp\t%s\n", item->lastRunTimestamp);
    fprintf(fp, "item_nextruntimestamp\t%s\n", item->nextRunTimestamp);
    fprintf(fp, "item_lastchangetimestamp\t%s\n", item->lastChangeTimestamp);
    fprintf(fp, "item_statuschanged\t%s\n", item->statusChanged);
    fprintf(fp, "item_nextrun\t%ld\n", (long)item->nextRun);
    /* now use the embedded output */
    fprintf(fp, "output_retcode\t%d\n",  item->output.retCode);
    fprintf(fp, "output_retstring\t%s\n", item->output.retString ? item->output.retString : "");

    fclose(fp);
}

char *createRunArgsStr(int id, const char *command)
{
    char *text;
    return command && asprintf(&text, "%d;%s", id, command) >= 0 ? text : NULL;
}
