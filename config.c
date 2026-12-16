#define _GNU_SOURCE

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "api.h"
#include "configuration.h"
#include "logger.h"

#define DEFAULT_PUSH_INTERVAL 120
#define MIN_PUSH_INTERVAL 15

typedef struct {
    uint32_t network;
    uint32_t mask;
} AllowedNetwork;

typedef struct {
    bool allow_all;
    size_t count;
    AllowedNetwork networks[MAX_HOSTS];
} HostPolicy;

typedef struct ConfigLine {
    struct ConfigLine *next;
    const ConfigEntry *entry;
    size_t number;
    ConfVal value;
    char text[];
} ConfigLine;

static HostPolicy host_policy = {.allow_all = true};
static pthread_mutex_t host_policy_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool config_error;

void config_report_error(const char *message)
{
    config_error = true;
    writeLog(message, LOG_ERROR, 1);
}

static char *trim_space(char *text)
{
    while (isspace((unsigned char)*text))
        ++text;
    size_t length = strlen(text);
    while (length && isspace((unsigned char)text[length - 1]))
        --length;
    text[length] = '\0';
    return text;
}

static bool parse_integer(const char *text, int base, int *result)
{
    if (!text || !*text)
        return false;
    char *end;
    errno = 0;
    long number = strtol(text, &end, base);
    if (end == text || *end != '\0' || errno == ERANGE || number < INT_MIN || number > INT_MAX)
        return false;
    *result = (int)number;
    return true;
}

bool config_parse_bool(ConfVal value, bool *result)
{
    const char *text = value.strval;
    if (text && (strcasecmp(text, "true") == 0 || strcasecmp(text, "on") == 0)) {
        *result = true;
        return true;
    }
    if (text && (strcasecmp(text, "false") == 0 || strcasecmp(text, "off") == 0)) {
        *result = false;
        return true;
    }
    int number = value.intval;
    if (text && !parse_integer(text, 0, &number))
        return false;
    *result = number > 0;
    return true;
}

static void set_bool(bool *target, ConfVal value)
{
    if (!config_parse_bool(value, target))
        config_report_error("Invalid boolean in almond.conf.");
}

static int read_host_policy(const char *path, HostPolicy *policy)
{
    FILE *file = fopen(path, "re");
    if (!file) {
        config_report_error("Could not read the API host allowlist.");
        return -1;
    }

    char *line = NULL;
    size_t capacity = 0;
    size_t count = 0;
    size_t number = 0;
    int result = 0;
    for (;;) {
        errno = 0;
        ssize_t length = getline(&line, &capacity, file);
        if (length < 0) {
            if (ferror(file) || errno)
                result = -1;
            break;
        }
        ++number;
        if (memchr(line, '\0', (size_t)length)) {
            result = -1;
            break;
        }
        char *comment = strchr(line, '#');
        if (comment)
            *comment = '\0';
        char *text = trim_space(line);
        if (!*text)
            continue;

        int prefix = 32;
        char *slash = strchr(text, '/');
        if (slash) {
            *slash++ = '\0';
            if (!parse_integer(slash, 10, &prefix) || prefix < 0 || prefix > 32) {
                result = -1;
                break;
            }
        }
        struct in_addr address;
        if (count == MAX_HOSTS || inet_pton(AF_INET, text, &address) != 1) {
            result = -1;
            break;
        }
        uint32_t mask = prefix == 0 ? 0 : UINT32_MAX << (32 - prefix);
        policy->networks[count++] = (AllowedNetwork){ntohl(address.s_addr) & mask, mask};
    }

    free(line);
    if (fclose(file) != 0)
        result = -1;
    if (result != 0) {
        char message[160];
        snprintf(message, sizeof message, "Invalid or unreadable API host allowlist near line %zu.", number);
        config_report_error(message);
        return -1;
    }
    policy->count = count;
    return 0;
}

static void publish_host_policy(const HostPolicy *policy)
{
    pthread_mutex_lock(&host_policy_mutex);
    host_policy = *policy;
    allowAllHosts = policy->allow_all;
    pthread_mutex_unlock(&host_policy_mutex);
    writeLog(policy->allow_all ? "Almond API host filter: all hosts allowed."
                              : "Almond API host filter: allowlist active.", LOG_INFO, 1);
}

static bool prepare_host_policy(ConfVal value, HostPolicy *policy)
{
    if (!config_parse_bool(value, &policy->allow_all)) {
        config_report_error("Invalid scheduler.allowAllHosts value.");
        return false;
    }
    return policy->allow_all || read_host_policy(allowed_hosts_file, policy) == 0;
}

bool config_host_allowed(struct in_addr address)
{
    uint32_t host = ntohl(address.s_addr);
    pthread_mutex_lock(&host_policy_mutex);
    bool allowed = host_policy.allow_all;
    for (size_t i = 0; !allowed && i < host_policy.count; ++i) {
        const AllowedNetwork *rule = &host_policy.networks[i];
        allowed = (host & rule->mask) == rule->network;
    }
    pthread_mutex_unlock(&host_policy_mutex);
    return allowed;
}

void process_allow_all_hosts(ConfVal value)
{
    HostPolicy policy = {0};
    if (prepare_host_policy(value, &policy))
        publish_host_policy(&policy);
}

static void out_of_memory(void)
{
    ++config_memalloc_fails;
    writeLog("Could not allocate memory for almond.conf.", LOG_ERROR, 1);
}

static void set_string(char **target, const char *value)
{
    const char *text = value ? value : "";
    if (!*text || strcmp(text, "None") == 0) {
        free(*target);
        *target = NULL;
        return;
    }
    char *copy = strdup(text);
    if (!copy) {
        out_of_memory();
        return;
    }
    free(*target);
    *target = copy;
}

static void set_filename(char *target, size_t capacity, const char *text)
{
    if (!target || !text || !*text || strlen(text) >= capacity) {
        config_report_error("Invalid or oversized output filename in almond.conf.");
        return;
    }
    memcpy(target, text, strlen(text) + 1);
}

void process_almond_api(ConfVal value) { set_bool(&local_api, value); }
void process_almond_standalone(ConfVal value) { set_bool(&standalone, value); }
void process_almond_heal(ConfVal value) { set_bool(&try_to_heal, value); }
void process_almond_log_heal(ConfVal value) { set_bool(&log_heal_command, value); }
void process_almond_api_tls(ConfVal value) { set_bool(&use_ssl, value); }
void process_collector_metrics(ConfVal value) { set_bool(&collector_metrics, value); }
void process_collector_metadata(ConfVal value) { set_bool(&collector_metadata, value); }
void process_collector_server(ConfVal value) { set_bool(&collector_server, value); }
void process_collector_verbose(ConfVal value) { set_bool(&collector_verbose, value); }
void process_save_inventory(ConfVal value) { set_bool(&save_inventory, value); }
void process_enable_collector(ConfVal value) { set_bool(&enableCollector, value); }
void process_enable_iam_aud(ConfVal value) { set_bool(&enableIamAud, value); }
void process_enable_iam_roles(ConfVal value) { set_bool(&enableIamRoles, value); }
void process_almond_push(ConfVal value) { set_bool(&use_push, value); }
void process_metrics_push(ConfVal value) { set_bool(&use_metrics_push, value); }
void process_file_push(ConfVal value) { set_bool(&use_file_push, value); }
void process_mail_alerts(ConfVal value) { set_bool(&send_alerts_to_email, value); }
void process_slack_alerts(ConfVal value) { set_bool(&send_alerts_to_slack, value); }

void process_almond_certificate(ConfVal value) { set_string(&almondCertificate, value.strval); }
void process_almond_key(ConfVal value) { set_string(&almondKey, value.strval); }
void process_almond_client_ca(ConfVal value) { set_string(&almondClientCA, value.strval); }
void process_iam_aud(ConfVal value) { set_string(&iam_aud, value.strval); }
void process_iam_issuer(ConfVal value) { set_string(&iam_issuer, value.strval); }
void process_iam_public_key_file(ConfVal value) { set_string(&iam_public_key_file, value.strval); }
void process_push_url(ConfVal value) { set_string(&push_url, value.strval); }

void process_json_file(ConfVal value) { set_filename(jsonFileName, jsonfilename_size, value.strval); }
void process_metrics_file(ConfVal value) { set_filename(metricsFileName, metricsfilename_size, value.strval); }
void process_inventory_file_name(ConfVal value) { set_filename(inventoryFileName, inventoryfilename_size, value.strval); }

static void free_roles(char **roles, int count)
{
    for (int i = 0; i < count; ++i)
        free(roles[i]);
    free(roles);
}

void process_iam_roles_accepted(ConfVal value)
{
    char *copy = NULL;
    char **roles = NULL;
    int count = 0;
    if (value.strval && *value.strval && strcmp(value.strval, "None") != 0) {
        copy = strdup(value.strval);
        if (!copy)
            goto allocation_error;
        size_t capacity = 1;
        for (const char *cursor = copy; *cursor; ++cursor) {
            if (*cursor == ',')
                ++capacity;
        }
        if (capacity > INT_MAX || !(roles = calloc(capacity, sizeof *roles)))
            goto allocation_error;
        char *remaining = NULL;
        for (char *token = strtok_r(copy, ",", &remaining); token;
             token = strtok_r(NULL, ",", &remaining)) {
            token = trim_space(token);
            if (!*token)
                continue;
            roles[count] = strdup(token);
            if (!roles[count])
                goto allocation_error;
            ++count;
        }
    }
    free(copy);
    free_roles(iam_roles_accepted, iam_roles_count);
    iam_roles_accepted = roles;
    iam_roles_count = count;
    return;

allocation_error:
    free(copy);
    free_roles(roles, count);
    out_of_memory();
}

static bool read_port(ConfVal value, int *port)
{
    int number = value.intval;
    if ((value.strval && !parse_integer(value.strval, 0, &number)) ||
        number < 0 || number > UINT16_MAX)
        return false;
    *port = number;
    return true;
}

void process_almond_port(ConfVal value)
{
    int port;
    if (read_port(value, &port))
        local_port = port ? port : ALMOND_API_PORT;
    else
        config_report_error("Invalid API port in almond.conf.");
}

void process_push_port(ConfVal value)
{
    if (!read_port(value, &push_port))
        config_report_error("Invalid push port in almond.conf.");
}

void process_push_interval(ConfVal value)
{
    int interval = value.intval;
    if (value.strval && !parse_integer(value.strval, 0, &interval)) {
        config_report_error("Invalid push interval in almond.conf.");
        return;
    }
    if (interval <= 0)
        push_interval = DEFAULT_PUSH_INTERVAL;
    else if (interval < MIN_PUSH_INTERVAL)
        push_interval = MIN_PUSH_INTERVAL;
    else
        push_interval = interval;
}

static bool valid_value(const ConfigLine *line)
{
    void (*process)(ConfVal) = line->entry->process;
    ConfVal value = line->value;
    if (process == process_almond_port || process == process_push_port) {
        int port;
        return read_port(value, &port);
    }
    if (process == process_push_interval) {
        int interval;
        return parse_integer(value.strval, 0, &interval);
    }
    if (process == process_json_file)
        return *value.strval && strlen(value.strval) < jsonfilename_size;
    if (process == process_metrics_file)
        return *value.strval && strlen(value.strval) < metricsfilename_size;
    if (process == process_inventory_file_name)
        return *value.strval && strlen(value.strval) < inventoryfilename_size;

    if (process == process_almond_api || process == process_almond_api_tls ||
        process == process_almond_standalone || process == process_almond_heal ||
        process == process_almond_log_heal || process == process_almond_push ||
        process == process_metrics_push || process == process_file_push ||
        process == process_enable_iam_aud || process == process_enable_iam_roles ||
        process == process_enable_collector || process == process_save_inventory ||
        process == process_collector_metrics || process == process_collector_metadata ||
        process == process_collector_server || process == process_collector_verbose ||
        process == process_mail_alerts || process == process_slack_alerts ||
        strcmp(line->entry->name, "scheduler.logToStdout") == 0) {
        bool flag;
        return config_parse_bool(value, &flag);
    }
    return true;
}

static bool restart_setting(const ConfigLine *line)
{
    void (*process)(ConfVal) = line->entry->process;
    ConfVal value = line->value;
    bool changed;
    if (process == process_almond_api || process == process_almond_api_tls) {
        bool flag = false;
        if (!config_parse_bool(value, &flag))
            return true;
        changed = flag != (process == process_almond_api ? local_api : use_ssl);
    } else if (process == process_almond_port) {
        int port = 0;
        if (!read_port(value, &port))
            return true;
        changed = (port ? port : ALMOND_API_PORT) != local_port;
    } else if (process == process_almond_certificate || process == process_almond_key ||
               process == process_almond_client_ca || process == process_iam_public_key_file) {
        const char *current = process == process_almond_certificate ? almondCertificate :
            process == process_almond_key ? almondKey :
            process == process_almond_client_ca ? almondClientCA : iam_public_key_file;
        const char *requested = value.strval;
        if (strcmp(requested, "None") == 0)
            requested = "";
        changed = strcmp(current ? current : "", requested) != 0;
    } else {
        return false;
    }
    if (changed) {
        char message[160];
        snprintf(message, sizeof message, "Restart Almond to apply %s.", line->entry->name);
        writeLog(message, LOG_WARNING, 1);
    }
    return true;
}

static const ConfigEntry *find_entry(const ConfigEntry *entries, size_t count, const char *name)
{
    for (size_t i = 0; i < count; ++i) {
        if (strcmp(entries[i].name, name) == 0)
            return &entries[i];
    }
    return NULL;
}

static int read_config_lines(FILE *file, const ConfigEntry *entries, size_t count, ConfigLine **head)
{
    char *buffer = NULL;
    size_t capacity = 0;
    size_t number = 0;
    ConfigLine **tail = head;
    for (;;) {
        errno = 0;
        ssize_t length = getline(&buffer, &capacity, file);
        if (length < 0) {
            if (ferror(file) || errno)
                config_report_error("Could not read almond.conf.");
            break;
        }
        ++number;
        if (memchr(buffer, '\0', (size_t)length)) {
            config_report_error("Unexpected NUL byte in almond.conf.");
            break;
        }
        char *key = trim_space(buffer);
        if (!*key || *key == '#')
            continue;
        char *separator = strchr(key, '=');
        if (!separator) {
            char message[120];
            snprintf(message, sizeof message, "Missing '=' on almond.conf line %zu.", number);
            config_report_error(message);
            break;
        }
        *separator++ = '\0';
        key = trim_space(key);
        const ConfigEntry *entry = find_entry(entries, count, key);
        if (!entry) {
            /* api.* and data.yamlFile belong to the web application. */
            if ((strncmp(key, "almond.", 7) == 0 || strncmp(key, "scheduler.", 10) == 0 ||
                 strncmp(key, "collector.", 10) == 0) && strcmp(key, "scheduler.confFile") != 0) {
                char message[160];
                snprintf(message, sizeof message, "Ignoring unknown setting '%.80s' on almond.conf line %zu.", key, number);
                writeLog(message, LOG_WARNING, 1);
            }
            continue;
        }

        char *text = trim_space(separator);
        size_t bytes = strlen(text) + 1;
        ConfigLine *line = bytes <= SIZE_MAX - sizeof *line ? malloc(sizeof *line + bytes) : NULL;
        if (!line) {
            out_of_memory();
            break;
        }
        line->next = NULL;
        line->entry = entry;
        line->number = number;
        memcpy(line->text, text, bytes);
        line->value = (ConfVal){.strval = line->text};
        parse_integer(line->text, 0, &line->value.intval);
        *tail = line;
        tail = &line->next;
    }
    free(buffer);
    return config_error || config_memalloc_fails ? -1 : 0;
}

static bool push_url_has_port(const char *url)
{
    const char *scheme = url ? strstr(url, "://") : NULL;
    if (!scheme)
        return false;
    const char *host = scheme + 3;
    const char *end = host + strcspn(host, "/?#");
    const char *userinfo = memchr(host, '@', (size_t)(end - host));
    if (userinfo)
        host = userinfo + 1;
    const char *port;
    if (*host == '[') {
        const char *bracket = memchr(host, ']', (size_t)(end - host));
        port = bracket && bracket + 1 < end ? bracket + 1 : NULL;
    } else {
        port = memchr(host, ':', (size_t)(end - host));
    }
    if (!port || *port != ':' || port + 1 == end || end - port > 6)
        return false;
    unsigned int number = 0;
    for (const char *digit = port + 1; digit < end; ++digit) {
        if (*digit < '0' || *digit > '9')
            return false;
        number = number * 10 + (unsigned int)(*digit - '0');
    }
    return number > 0 && number <= UINT16_MAX;
}

static bool validate_config(const ConfigLine *head, HostPolicy *policy, bool *has_policy)
{
    int port = push_port;
    bool data_push = use_push;
    bool metrics_push = use_metrics_push;
    bool file_push = use_file_push;
    const char *url = push_url;
    const ConfigLine *policy_line = NULL;
    for (const ConfigLine *line = head; line; line = line->next) {
        if (!valid_value(line)) {
            char message[180];
            snprintf(message, sizeof message, "Invalid value for %s on almond.conf line %zu.",
                     line->entry->name, line->number);
            config_report_error(message);
            return false;
        }
        if (line->entry->process == process_allow_all_hosts)
            policy_line = line;
        else if (line->entry->process == process_push_port)
            read_port(line->value, &port);
        else if (line->entry->process == process_almond_push)
            config_parse_bool(line->value, &data_push);
        else if (line->entry->process == process_metrics_push)
            config_parse_bool(line->value, &metrics_push);
        else if (line->entry->process == process_file_push)
            config_parse_bool(line->value, &file_push);
        else if (line->entry->process == process_push_url)
            url = line->value.strval;
    }
    if (data_push || metrics_push || file_push) {
        if (!url || !*url || strcmp(url, "None") == 0) {
            config_report_error("Set almond.pushUrl when push is enabled.");
            return false;
        }
        if (port == 0 && !push_url_has_port(url)) {
            config_report_error("Set almond.pushPort or include a port in almond.pushUrl when push is enabled.");
            return false;
        }
    }
    *has_policy = policy_line != NULL;
    return !policy_line || prepare_host_policy(policy_line->value, policy);
}

int read_almond_config(const char *path, const ConfigEntry *entries, size_t count, bool reloading)
{
    config_error = false;
    config_memalloc_fails = 0;
    FILE *file = fopen(path, "re");
    if (!file) {
        config_report_error("Could not open almond.conf.");
        return 1;
    }

    ConfigLine *head = NULL;
    int result = read_config_lines(file, entries, count, &head);
    if (fclose(file) != 0) {
        config_report_error("Could not finish reading almond.conf.");
        result = -1;
    }

    HostPolicy policy = {0};
    bool has_policy = false;
    if (result == 0 && validate_config(head, &policy, &has_policy)) {
        for (const ConfigLine *line = head; line && !config_error && !config_memalloc_fails;
             line = line->next) {
            if (line->entry->process != process_allow_all_hosts &&
                !(reloading && restart_setting(line)))
                line->entry->process(line->value);
        }
        if (!config_error && !config_memalloc_fails && has_policy)
            publish_host_policy(&policy);
    }
    while (head) {
        ConfigLine *next = head->next;
        free(head);
        head = next;
    }
    int status = config_memalloc_fails ? 2 : config_error ? 1 : 0;
    config_memalloc_fails = 0;
    return status;
}
