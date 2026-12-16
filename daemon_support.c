#define _GNU_SOURCE
#include "daemon_support.h"
#include "main.h"
#include "logger.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <netdb.h>
#include <poll.h>
#include <spawn.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROCESS_POLL_MS 100
#define PROCESS_TERM_GRACE_MS 500

extern char **environ;
extern int almond_thread_create(pthread_t *, const pthread_attr_t *,
                                void *(*)(void *), void *);

static unsigned int plugin_timeout_seconds = 120;
static int shutdown_signal;
static pthread_t signal_waiter;

bool almond_parse_int(const char *value, int minimum, int maximum, int *result)
{
    if (!value || !*value)
        return false;
    char *end;
    errno = 0;
    long number = strtol(value, &end, 10);
    if (errno || end == value || *end || number < minimum || number > maximum)
        return false;
    *result = (int)number;
    return true;
}

bool almond_copy_json_field(struct json_object *field, char *buffer, size_t capacity)
{
    if (!field)
        return true;
    enum json_type type = json_object_get_type(field);
    if (type != json_type_string && type != json_type_int && type != json_type_boolean)
        return false;
    const char *value = json_object_get_string(field);
    size_t length = strlen(value);
    if (length >= capacity ||
        (type == json_type_string && length != (size_t)json_object_get_string_len(field)))
        return false;
    memcpy(buffer, value, length + 1);
    return true;
}

char *almond_hostname(void)
{
    char hostname[256] = {0};
    if (gethostname(hostname, sizeof hostname - 1) != 0 || !hostname[0])
        return strdup("unknown");

    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
                             .ai_flags = AI_CANONNAME};
    struct addrinfo *info = NULL;
    char *name = NULL;
    if (getaddrinfo(hostname, NULL, &hints, &info) == 0) {
        if (info->ai_canonname && *info->ai_canonname)
            name = strdup(info->ai_canonname);
        freeaddrinfo(info);
    }
    return name ? name : strdup(hostname);
}

uint64_t almond_monotonic_ms(void)
{
    struct timespec now = {0};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void termination_signals(sigset_t *signals)
{
    sigemptyset(signals);
    sigaddset(signals, SIGINT);
    sigaddset(signals, SIGTERM);
}

bool almond_stop_requested(void)
{
    return __atomic_load_n(&shutdown_signal, __ATOMIC_ACQUIRE) != 0;
}

static void *wait_for_signal(void *unused)
{
    (void)unused;
    sigset_t signals;
    termination_signals(&signals);
    int received;
    if (sigwait(&signals, &received) == 0)
        __atomic_store_n(&shutdown_signal, received, __ATOMIC_RELEASE);
    return NULL;
}

int almond_start_signal_waiter(void)
{
    sigset_t signals;
    termination_signals(&signals);
    int error = pthread_sigmask(SIG_BLOCK, &signals, NULL);
    return error ? error : almond_thread_create(&signal_waiter, NULL, wait_for_signal, NULL);
}

int almond_join_signal_waiter(void)
{
    if (!almond_stop_requested())
        return 0;
    pthread_join(signal_waiter, NULL);
    return __atomic_load_n(&shutdown_signal, __ATOMIC_ACQUIRE);
}

void almond_sleep_ms(uint64_t milliseconds)
{
    uint64_t deadline = almond_monotonic_ms() + milliseconds;
    while (!almond_stop_requested()) {
        uint64_t now = almond_monotonic_ms();
        if (now >= deadline)
            break;
        uint64_t remaining = deadline - now;
        unsigned int slice = remaining < PROCESS_POLL_MS ? remaining : PROCESS_POLL_MS;
        struct timespec delay = {0, slice * 1000000L};
        nanosleep(&delay, NULL);
    }
}

void almond_set_plugin_timeout(unsigned int seconds)
{
    __atomic_store_n(&plugin_timeout_seconds, seconds, __ATOMIC_RELAXED);
}

static int open_process(const char *command, int pipe_fds[2], pid_t *pid)
{
    posix_spawnattr_t attributes;
    int error = posix_spawnattr_init(&attributes);
    if (error)
        return error;

    posix_spawn_file_actions_t actions;
    error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        sigset_t mask, defaults;
        sigemptyset(&mask);
        termination_signals(&defaults);
        sigaddset(&defaults, SIGPIPE);

        error = posix_spawnattr_setsigmask(&attributes, &mask);
        if (!error)
            error = posix_spawnattr_setsigdefault(&attributes, &defaults);
        if (!error)
            error = posix_spawnattr_setpgroup(&attributes, 0);
        if (!error)
            error = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK |
                POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
        if (!error)
            error = posix_spawn_file_actions_adddup2(&actions, pipe_fds[1], STDOUT_FILENO);
        if (!error) {
            char *argv[] = {"sh", "-c", (char *)command, NULL};
            error = posix_spawn(pid, "/bin/sh", &actions, &attributes, argv, environ);
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    posix_spawnattr_destroy(&attributes);
    return error;
}

static void terminate_process(pid_t pid, int *status)
{
    kill(-pid, SIGTERM);
    /* Keep the group leader unreaped until after the final signal. */
    struct timespec grace = {0, PROCESS_TERM_GRACE_MS * 1000000L};
    while (nanosleep(&grace, &grace) != 0 && errno == EINTR) {
    }
    kill(-pid, SIGKILL);
    while (waitpid(pid, status, 0) < 0 && errno == EINTR) {
    }
}

int almond_run_command(const char *command, char *output, size_t capacity)
{
    if (!output || capacity == 0)
        return 3;
    const char *failure = "UNKNOWN: Failed to run command";
    int pipe_fds[2];
    if (!command || almond_stop_requested() || pipe2(pipe_fds, O_CLOEXEC) != 0)
        goto failed;

    /* The spawn actions must work even when stdout was closed by a launcher. */
    if (pipe_fds[1] == STDOUT_FILENO) {
        int fd = fcntl(pipe_fds[1], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        close(pipe_fds[1]);
        pipe_fds[1] = fd;
    }
    pid_t pid;
    if (pipe_fds[1] < 0 || open_process(command, pipe_fds, &pid) != 0) {
        close(pipe_fds[0]);
        if (pipe_fds[1] >= 0)
            close(pipe_fds[1]);
        goto failed;
    }
    close(pipe_fds[1]);

    uint64_t timeout = __atomic_load_n(&plugin_timeout_seconds, __ATOMIC_RELAXED);
    uint64_t deadline = almond_monotonic_ms() + timeout * 1000;
    char *line = malloc(capacity);
    size_t length = 0;
    output[0] = '\0';
    bool eof = false;
    int status = 0;
    failure = "UNKNOWN: Could not collect command output";
    while (line) {
        if (almond_stop_requested()) {
            failure = "UNKNOWN: Almond is shutting down";
            break;
        }
        uint64_t now = almond_monotonic_ms();
        if (now >= deadline) {
            failure = "UNKNOWN: Plugin execution timed out";
            break;
        }
        uint64_t remaining = deadline - now;
        int delay = remaining < PROCESS_POLL_MS ? remaining : PROCESS_POLL_MS;
        if (eof) {
            pid_t result = waitpid(pid, &status, WNOHANG);
            if (result == pid) {
                close(pipe_fds[0]);
                free(line);
                if (WIFEXITED(status) && WEXITSTATUS(status) <= 3)
                    return WEXITSTATUS(status);
                if (!*output) {
                    if (WIFSIGNALED(status))
                        snprintf(output, capacity, "UNKNOWN: Command terminated by signal %d", WTERMSIG(status));
                    else if (WIFEXITED(status))
                        snprintf(output, capacity, "UNKNOWN: Command exited with status %d", WEXITSTATUS(status));
                }
                return 3;
            }
            if (result < 0 && errno != EINTR) {
                close(pipe_fds[0]);
                free(line);
                goto failed;
            }
            poll(NULL, 0, delay);
            continue;
        }

        struct pollfd descriptor = {.fd = pipe_fds[0], .events = POLLIN};
        int ready = poll(&descriptor, 1, delay);
        if (ready < 0 && errno != EINTR)
            break;
        if (ready <= 0)
            continue;

        char chunk[4096];
        ssize_t bytes = read(pipe_fds[0], chunk, sizeof chunk);
        if (bytes < 0 && errno != EINTR)
            break;
        eof = bytes == 0;
        for (ssize_t i = 0; i < bytes || (eof && i == 0); ++i) {
            unsigned char byte = eof ? '\n' : (unsigned char)chunk[i];
            if (byte == '\n') {
                while (length && isspace((unsigned char)line[length - 1]))
                    --length;
                if (length) {
                    memcpy(output, line, length);
                    output[length] = '\0';
                }
                length = 0;
            } else if (byte && (length || !isspace(byte)) && length < capacity - 1) {
                line[length++] = (char)byte;
            }
        }
    }

    terminate_process(pid, &status);
    close(pipe_fds[0]);
    free(line);
failed:
    snprintf(output, capacity, "%s", failure);
    return 3;
}

char *trim(char *value)
{
    if (value) {
        size_t length = strlen(value);
        while (length && isspace((unsigned char)value[length - 1]))
            --length;
        value[length] = '\0';
    }
    return value;
}

PluginAttempt almond_prepare_plugin_attempt(const char *command, bool from_plugin_dir)
{
    PluginAttempt attempt = {0};
    if (from_plugin_dir) {
        if (asprintf(&attempt.command, "%s/%s", pluginDir, command) < 0)
            attempt.command = NULL;
    } else {
        attempt.command = strdup(command);
    }
    attempt.output = malloc(pluginoutput_size);
    return attempt;
}

void almond_execute_plugin_attempt(PluginAttempt *attempt)
{
    char message[512];
    if (attempt->command) {
        snprintf(message, sizeof message, "Running command '%s'.", attempt->command);
        writeLog(message, 0, 0);
    }
    attempt->started_at = time(NULL);
    uint64_t start = almond_monotonic_ms();
    attempt->status = almond_run_command(attempt->command, attempt->output, pluginoutput_size);
    attempt->duration_ms = almond_monotonic_ms() - start;
    free(attempt->command);
}

