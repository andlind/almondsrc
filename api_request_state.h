#ifndef ALMOND_API_REQUEST_STATE_H
#define ALMOND_API_REQUEST_STATE_H

#include <stdbool.h>

struct AlmondApiCommandState {
    int action;
    int has_arguments;
    char *arguments;
    char *monitor_values;
    char *response;
    bool prometheus_response;
};

/* The serialized dispatcher binds its existing handlers to a single request. */
extern __thread struct AlmondApiCommandState *almond_api_command_state;

#define api_action (almond_api_command_state->action)
#define args_set (almond_api_command_state->has_arguments)
#define api_args (almond_api_command_state->arguments)
#define customMonitorVals (almond_api_command_state->monitor_values)
#define socket_message (almond_api_command_state->response)

#endif
