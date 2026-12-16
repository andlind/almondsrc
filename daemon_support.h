#ifndef ALMOND_DAEMON_SUPPORT_H
#define ALMOND_DAEMON_SUPPORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

#define ALMOND_API_COMMAND_DIR "/opt/almond/api_cmd"

struct json_object;

typedef int (*AlmondCommandHandler)(const char *verb, char *value);

int almond_drain_commands(AlmondCommandHandler handler);
int almond_write_config_value(const char *key, const char *value);
FILE *almond_open_command_file(const char *path);
bool almond_parse_int(const char *value, int minimum, int maximum, int *result);
bool almond_copy_json_field(struct json_object *field, char *buffer, size_t capacity);
int almond_read_record(FILE *file, char *buffer, size_t capacity);
char *almond_hostname(void);

uint64_t almond_monotonic_ms(void);
bool almond_stop_requested(void);
int almond_start_signal_waiter(void);
int almond_join_signal_waiter(void);
void almond_sleep_ms(uint64_t milliseconds);
void almond_set_plugin_timeout(unsigned int seconds);
typedef struct {
    char *command;
    char *output;
    int status;
    time_t started_at;
    uint64_t duration_ms;
} PluginAttempt;
PluginAttempt almond_prepare_plugin_attempt(const char *command, bool from_plugin_dir);
void almond_execute_plugin_attempt(PluginAttempt *attempt);
int almond_run_command(const char *command, char *output, size_t capacity);

#endif
