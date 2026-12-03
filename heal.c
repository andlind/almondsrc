#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <json-c/json.h>

#include "heal.h"
#include "logger.h"
#include "prometheus_metrics.h"

#define HEAL_DEFAULT_TIMEOUT 30
#define HEAL_MAX_RULES 1024
#define HEAL_MAX_CONFIG_BYTES (1024 * 1024)
#define HEAL_MAX_JOBS 128
#ifndef HEAL_LOG_FILE
#define HEAL_LOG_FILE "/var/log/almond/heal_actions.log"
#endif
#define HEAL_POLL_MS 50
#define HEAL_TERM_GRACE_MS 1000
#define HEAL_KILL_GRACE_MS 1000

typedef struct {
    int id;
    char *name;
    char *command;
    int timeout;
} HealRule;

typedef struct HealJob {
    struct HealJob *next;
    int id;
    char *name;
    char *command;
    int timeout;
    bool capture;
    bool recheck;
} HealJob;

typedef struct {
    HealJob *head;
    HealJob *tail;
} HealQueue;

typedef enum {
    ACTION_EXITED,
    ACTION_SIGNALED,
    ACTION_TIMED_OUT,
    ACTION_CANCELLED,
    ACTION_ERROR
} ActionOutcome;

typedef struct {
    ActionOutcome outcome;
    int detail;
    bool truncated;
    size_t output_length;
    char output[4096];
} ActionResult;

extern char *confDir;
extern bool try_to_heal;
extern volatile sig_atomic_t is_stopping;
extern char **environ;

static pthread_mutex_t heal_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t job_ready = PTHREAD_COND_INITIALIZER;
static pthread_t worker;
static bool worker_started;
static bool worker_stopping;
static unsigned int reload_depth;
static HealRule *rules;
static size_t rule_count;
static bool config_loaded;
static bool enabled;
static bool capture_output;
static int trigger = 2;
static HealQueue pending;
static HealQueue completed;
static HealJob *active;
static size_t job_count;

static void free_rules(HealRule *list, size_t count)
{
    if (!list)
        return;
    for (size_t i = 0; i < count; ++i) {
        free(list[i].name);
        free(list[i].command);
    }
    free(list);
}

static void enqueue(HealQueue *queue, HealJob *job)
{
    job->next = NULL;
    if (queue->tail)
        queue->tail->next = job;
    else
        queue->head = job;
    queue->tail = job;
}

static HealJob *dequeue(HealQueue *queue)
{
    HealJob *job = queue->head;
    if (job) {
        queue->head = job->next;
        if (!queue->head)
            queue->tail = NULL;
        job->next = NULL;
    }
    return job;
}

static void free_job(HealJob *job)
{
    free(job->name);
    free(job->command);
    free(job);
    --job_count;
}

static void discard_queue(HealQueue *queue)
{
    HealJob *job;
    while ((job = dequeue(queue)) != NULL)
        free_job(job);
}

static const char *config_string(struct json_object *value)
{
    if (!json_object_is_type(value, json_type_string))
        return NULL;
    const char *text = json_object_get_string(value);
    return text && *text && strlen(text) == (size_t)json_object_get_string_len(value)
        ? text : NULL;
}

static struct json_object *read_config(int fd)
{
    char *buffer = malloc(HEAL_MAX_CONFIG_BYTES + 2);
    if (!buffer)
        return NULL;

    size_t length = 0;
    while (length <= HEAL_MAX_CONFIG_BYTES) {
        ssize_t got = read(fd, buffer + length, HEAL_MAX_CONFIG_BYTES + 1 - length);
        if (got < 0 && errno == EINTR)
            continue;
        if (got < 0) {
            free(buffer);
            return NULL;
        }
        if (got == 0)
            break;
        length += (size_t)got;
    }

    struct json_object *root = NULL;
    if (length <= HEAL_MAX_CONFIG_BYTES && !memchr(buffer, '\0', length)) {
        struct json_tokener *parser = json_tokener_new();
        if (parser) {
            buffer[length] = '\0';
            json_tokener_set_flags(parser, JSON_TOKENER_STRICT);
            root = json_tokener_parse_ex(parser, buffer, (int)length + 1);
            if (json_tokener_get_error(parser) != json_tokener_success) {
                json_object_put(root);
                root = NULL;
            }
            json_tokener_free(parser);
        }
    }
    free(buffer);
    return root;
}

static bool load_rule(HealRule *rule, struct json_object *entry)
{
    struct json_object *field;
    rule->id = -1;
    rule->timeout = HEAL_DEFAULT_TIMEOUT;

    if (!json_object_is_type(entry, json_type_object))
        return false;
    if (json_object_object_get_ex(entry, "id", &field)) {
        if (!json_object_is_type(field, json_type_int))
            return false;
        int64_t id = json_object_get_int64(field);
        if (id < 0 || id > INT_MAX)
            return false;
        rule->id = (int)id;
    }
    if (json_object_object_get_ex(entry, "plugin", &field)) {
        const char *name = config_string(field);
        if (!name || !(rule->name = strdup(name)))
            return false;
    }
    if (rule->id < 0 && !rule->name)
        return false;

    if (json_object_object_get_ex(entry, "timeout_seconds", &field)) {
        if (!json_object_is_type(field, json_type_int))
            return false;
        int64_t timeout = json_object_get_int64(field);
        if (timeout <= 0 || timeout > INT_MAX)
            return false;
        rule->timeout = (int)timeout;
    }

    const char *command = json_object_object_get_ex(entry, "run", &field)
        ? config_string(field) : NULL;
    struct stat status;
    if (!command || command[0] != '/' || stat(command, &status) != 0 ||
        !S_ISREG(status.st_mode) || access(command, X_OK) != 0)
        return false;
    rule->command = strdup(command);
    return rule->command != NULL;
}

int heal_reload_config(void)
{
    /* A valid daemon-level disable takes effect even if heal.conf is broken. */
    pthread_mutex_lock(&heal_mutex);
    enabled = try_to_heal;
    capture_output = log_heal_command;
    if (!enabled)
        discard_queue(&pending);
    pthread_mutex_unlock(&heal_mutex);

    const char *directory = confDir && *confDir ? confDir : "/etc/almond";
    char *path = NULL;
    if (asprintf(&path, "%s/heal.conf", directory) < 0) {
        writeLog("Could not allocate heal.conf path.", 2, 0);
        return -1;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    int open_error = errno;
    free(path);
    if (fd < 0) {
        pthread_mutex_lock(&heal_mutex);
        bool missing_optional_file = open_error == ENOENT && !config_loaded;
        pthread_mutex_unlock(&heal_mutex);
        if (missing_optional_file)
            return 0;
        writeLog("Could not open heal.conf. Keeping the last valid rules.", 2, 0);
        return -1;
    }

    struct stat status;
    struct json_object *root = NULL;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode))
        root = read_config(fd);
    close(fd);

    struct json_object *state;
    struct json_object *entries;
    HealRule *new_rules = NULL;
    size_t count = 0;
    int new_trigger;
    if (!json_object_is_type(root, json_type_object) ||
        !json_object_object_get_ex(root, "react_on_state", &state) ||
        !json_object_object_get_ex(root, "heals", &entries) ||
        !json_object_is_type(entries, json_type_array))
        goto invalid;

    const char *state_name = config_string(state);
    if (state_name && strcmp(state_name, "WARNING") == 0)
        new_trigger = 1;
    else if (state_name && strcmp(state_name, "CRITICAL") == 0)
        new_trigger = 2;
    else
        goto invalid;

    count = json_object_array_length(entries);
    if (count > HEAL_MAX_RULES)
        goto invalid;
    if (count) {
        new_rules = calloc(count, sizeof(*new_rules));
        if (!new_rules)
            goto invalid;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!load_rule(&new_rules[i], json_object_array_get_idx(entries, i))) {
            char message[128];
            snprintf(message, sizeof message, "Invalid heal.conf rule %zu. Keeping the last valid rules.", i + 1);
            writeLog(message, 2, 0);
            free_rules(new_rules, count);
            json_object_put(root);
            return -1;
        }
    }
    json_object_put(root);

    pthread_mutex_lock(&heal_mutex);
    free_rules(rules, rule_count);
    rules = new_rules;
    rule_count = count;
    trigger = new_trigger;
    config_loaded = true;
    discard_queue(&pending);
    pthread_mutex_unlock(&heal_mutex);

    char message[96];
    snprintf(message, sizeof message, "Loaded %zu user-defined heal rules.", count);
    writeLog(message, 0, 0);
    return 0;

invalid:
    free_rules(new_rules, count);
    json_object_put(root);
    writeLog("Invalid or unreadable heal.conf. Keeping the last valid rules.", 2, 0);
    return -1;
}

static int open_capture_pipe(int pipefd[2])
{
    if (pipe2(pipefd, O_CLOEXEC) != 0)
        return errno;

    for (int i = 0; i < 2; ++i) {
        if (pipefd[i] <= STDERR_FILENO) {
            int fd = fcntl(pipefd[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (fd < 0)
                goto error;
            close(pipefd[i]);
            pipefd[i] = fd;
        }
    }
    if (fcntl(pipefd[0], F_SETFL, O_NONBLOCK) == 0)
        return 0;

error: {
        int failure = errno;
        close(pipefd[0]);
        close(pipefd[1]);
        pipefd[0] = pipefd[1] = -1;
        return failure;
    }
}

static int spawn_action(const HealJob *job, int write_fd, pid_t *pid)
{
    posix_spawnattr_t attrs;
    posix_spawn_file_actions_t files;
    int error = posix_spawnattr_init(&attrs);
    if (error)
        return error;
    error = posix_spawn_file_actions_init(&files);
    if (error) {
        posix_spawnattr_destroy(&attrs);
        return error;
    }

    sigset_t empty;
    sigset_t defaults;
    sigemptyset(&empty);
    sigemptyset(&defaults);
    sigaddset(&defaults, SIGTERM);
    sigaddset(&defaults, SIGINT);
    sigaddset(&defaults, SIGPIPE);

    error = posix_spawnattr_setsigmask(&attrs, &empty);
    if (!error) error = posix_spawnattr_setsigdefault(&attrs, &defaults);
    if (!error) error = posix_spawnattr_setpgroup(&attrs, 0);
    if (!error) {
        error = posix_spawnattr_setflags(&attrs, POSIX_SPAWN_SETSIGMASK |
                                        POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP);
    }
    if (!error) error = posix_spawn_file_actions_addopen(&files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
    if (!error && write_fd >= 0) {
        error = posix_spawn_file_actions_adddup2(&files, write_fd, STDOUT_FILENO);
        if (!error) error = posix_spawn_file_actions_adddup2(&files, write_fd, STDERR_FILENO);
    }
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
    if (!error) error = posix_spawn_file_actions_addclosefrom_np(&files, STDERR_FILENO + 1);
#endif
    if (!error) {
        char *const argv[] = {job->command, NULL};
        error = posix_spawn(pid, job->command, &files, &attrs, argv, environ);
    }
    posix_spawn_file_actions_destroy(&files);
    posix_spawnattr_destroy(&attrs);
    return error;
}

static int64_t monotonic_ms(void)
{
    struct timespec time;
    if (clock_gettime(CLOCK_MONOTONIC, &time) != 0)
        return -1;
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

/* Drain a bounded chunk each time so continuous output cannot starve the timer. */
static void drain_output(int *fd, ActionResult *result)
{
    char buffer[8192];
    for (int read_count = 0; *fd >= 0 && read_count < 16; ++read_count) {
        ssize_t got = read(*fd, buffer, sizeof buffer);
        if (got < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (got <= 0) {
            close(*fd);
            *fd = -1;
            return;
        }
        size_t remaining = sizeof result->output - 1 - result->output_length;
        size_t keep = (size_t)got < remaining ? (size_t)got : remaining;
        memcpy(result->output + result->output_length, buffer, keep);
        result->output_length += keep;
        result->truncated |= keep < (size_t)got;
    }
}

static bool child_exited(pid_t pid, siginfo_t *info, int *error)
{
    memset(info, 0, sizeof *info);
    if (waitid(P_PID, (id_t)pid, info, WEXITED | WNOHANG | WNOWAIT) == 0)
        return info->si_pid == pid;
    if (errno != EINTR)
        *error = errno;
    return false;
}

static void reap_child(pid_t pid)
{
    while (waitpid(pid, NULL, WNOHANG) < 0 && errno == EINTR)
        continue;
}

static bool action_stopping(void)
{
    pthread_mutex_lock(&heal_mutex);
    bool stopping = worker_stopping || is_stopping;
    pthread_mutex_unlock(&heal_mutex);
    return stopping;
}

static bool wait_for_action(pid_t pid, int *fd, int64_t deadline, ActionResult *result)
{
    bool terminating = false;
    bool killed = false;
    for (;;) {
        drain_output(fd, result);
        siginfo_t info;
        int error = 0;
        bool exited = child_exited(pid, &info, &error);
        if (error) {
            result->outcome = ACTION_ERROR;
            result->detail = error;
            return true;
        }

        int64_t now = monotonic_ms();
        if (!terminating) {
            if (exited) {
                reap_child(pid);
                result->outcome = info.si_code == CLD_EXITED ? ACTION_EXITED : ACTION_SIGNALED;
                result->detail = info.si_status;
                return true;
            }
            int clock_error = errno;
            bool stopping = action_stopping();
            if (stopping || now < 0 || now >= deadline) {
                result->outcome = stopping ? ACTION_CANCELLED :
                    now < 0 ? ACTION_ERROR : ACTION_TIMED_OUT;
                result->detail = now < 0 ? clock_error : 0;
                kill(-pid, SIGTERM);
                terminating = true;
                deadline = now + HEAL_TERM_GRACE_MS;
            }
        } else if (!killed && (now < 0 || now >= deadline)) {
            /* The unreaped leader reserves the process-group ID through escalation. */
            kill(-pid, SIGKILL);
            killed = true;
            deadline = now + HEAL_KILL_GRACE_MS;
        }
        if (killed) {
            if (exited) {
                reap_child(pid);
                return true;
            }
            if (now < 0 || now >= deadline)
                return false;
        }

        struct pollfd poll_fd = {.fd = *fd, .events = POLLIN};
        poll(&poll_fd, 1, HEAL_POLL_MS);
    }
}

static const char *action_status(const ActionResult *result)
{
    switch (result->outcome) {
        case ACTION_EXITED: return result->detail == 0 ? "SUCCESS" : "FAILED";
        case ACTION_SIGNALED: return "SIGNALED";
        case ACTION_TIMED_OUT: return "TIMEOUT";
        case ACTION_CANCELLED: return "CANCELLED";
        default: return "ERROR";
    }
}

static void log_action(const HealJob *job, const ActionResult *result)
{
    const char *outcome = action_status(result);
    char summary[512];
    snprintf(summary, sizeof summary, "Heal action for %.200s: %s (%d).",
             job->name, outcome, result->detail);
    writeLog(summary, result->outcome == ACTION_EXITED && result->detail == 0 ? 0 : 1, 0);

    if (!job->capture)
        return;
    int fd = open(HEAL_LOG_FILE, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC |
                  O_NOFOLLOW | O_NONBLOCK, 0600);
    struct stat file_status;
    FILE *log = fd >= 0 && fstat(fd, &file_status) == 0 && S_ISREG(file_status.st_mode)
        ? fdopen(fd, "a") : NULL;
    if (!log) {
        if (fd >= 0) close(fd);
        writeLog("Could not open heal_actions.log.", 1, 0);
        return;
    }

    time_t now = time(NULL);
    struct tm utc;
    char timestamp[32] = "";
    if (gmtime_r(&now, &utc))
        strftime(timestamp, sizeof timestamp, "%Y-%m-%dT%H:%M:%SZ", &utc);
    fprintf(log, "[%s] HEAL ATTEMPT\nTarget Item : %s\nCommand     : %s\nResult      : %s (%d)\n",
            timestamp, job->name, job->command, outcome, result->detail);
    if (result->output_length) {
        fputs("--- Output ---\n", log);
        fwrite(result->output, 1, result->output_length, log);
        fputc('\n', log);
    }
    if (result->truncated)
        fputs("[output truncated]\n", log);
    fputc('\n', log);
    bool write_error = ferror(log);
    if (fclose(log) != 0 || write_error)
        writeLog("Could not write heal_actions.log.", 1, 0);
}

static pid_t run_action(const HealJob *job)
{
    int pipefd[2] = {-1, -1};
    ActionResult result = {.outcome = ACTION_ERROR};
    pid_t pid = 0;
    int64_t start = monotonic_ms();

    if (start < 0)
        result.detail = errno;
    else if (job->capture)
        result.detail = open_capture_pipe(pipefd);

    pid_t unreaped = 0;
    if (!result.detail) {
        result.detail = spawn_action(job, pipefd[1], &pid);
        if (pipefd[1] >= 0)
            close(pipefd[1]);
        if (!result.detail && !wait_for_action(pid, &pipefd[0],
                                               start + (int64_t)job->timeout * 1000, &result)) {
            unreaped = pid;
            writeLog("Heal process did not exit after SIGKILL. Waiting to reap it in the recovery worker.", 2, 0);
        }
    }
    drain_output(&pipefd[0], &result);
    if (pipefd[0] >= 0)
        close(pipefd[0]);
    log_action(job, &result);
    return unreaped;
}

static void *heal_worker(void *arg)
{
    (void)arg;
    pthread_mutex_lock(&heal_mutex);
    while (!worker_stopping) {
        while (!worker_stopping && (!pending.head || reload_depth))
            pthread_cond_wait(&job_ready, &heal_mutex);
        if (worker_stopping)
            break;

        active = dequeue(&pending);
        HealJob *job = active;
        pthread_mutex_unlock(&heal_mutex);
        pid_t unreaped = action_stopping() ? 0 : run_action(job);
        pthread_mutex_lock(&heal_mutex);

        active = NULL;
        if (worker_stopping || is_stopping || !job->recheck)
            free_job(job);
        else
            enqueue(&completed, job);

        while (unreaped && !worker_stopping) {
            int status;
            pid_t waited = waitpid(unreaped, &status, WNOHANG);
            if (waited == unreaped || (waited < 0 && errno != EINTR))
                break;
            pthread_mutex_unlock(&heal_mutex);
            poll(NULL, 0, HEAL_POLL_MS);
            pthread_mutex_lock(&heal_mutex);
        }
    }
    pthread_mutex_unlock(&heal_mutex);
    return NULL;
}

static bool same_check(const HealJob *job, const PluginItem *item)
{
    return strcmp(job->name, item->name) == 0;
}

static bool has_job(const HealQueue *queue, const PluginItem *item)
{
    for (const HealJob *job = queue->head; job; job = job->next) {
        if (same_check(job, item))
            return true;
    }
    return false;
}

static void cancel_pending_check(const PluginItem *item)
{
    HealJob *previous = NULL;
    for (HealJob *job = pending.head; job; job = job->next) {
        if (same_check(job, item)) {
            if (previous)
                previous->next = job->next;
            else
                pending.head = job->next;
            if (pending.tail == job)
                pending.tail = previous;
            free_job(job);
            return;
        }
        previous = job;
    }
}

static const HealRule *find_rule(const PluginItem *item)
{
    for (size_t i = 0; i < rule_count; ++i) {
        const HealRule *rule = &rules[i];
        if ((rule->id < 0 || rule->id == item->id) &&
            (!rule->name || strcmp(rule->name, item->name) == 0))
            return rule;
    }
    return NULL;
}

static bool is_trigger_state(int state)
{
    return state == 2 || (trigger == 1 && state == 1);
}

static bool is_below_trigger(int state)
{
    return state == 0 || (trigger == 2 && state == 1);
}

/* Caller owns the plugin state. Jobs retain no PluginItem pointers. */
void heal_check_result(PluginItem *item, int previous_state, bool had_previous, bool allow_heal)
{
    if (!item || !item->name)
        return;

    pthread_mutex_lock(&heal_mutex);
    int state = item->output.retCode;
    if (!is_trigger_state(state) || !item->active)
        cancel_pending_check(item);
    if (is_below_trigger(state))
        item->heal_attempted = false;

    if (!allow_heal || !enabled || !item->active || reload_depth || worker_stopping ||
        is_stopping || !had_previous || !is_trigger_state(state) ||
        !is_below_trigger(previous_state) || item->heal_attempted ||
        (active && same_check(active, item)) ||
        has_job(&pending, item) || has_job(&completed, item)) {
        pthread_mutex_unlock(&heal_mutex);
        return;
    }

    const HealRule *rule = find_rule(item);
    if (!rule) {
        pthread_mutex_unlock(&heal_mutex);
        return;
    }
    if (job_count >= HEAL_MAX_JOBS) {
        pthread_mutex_unlock(&heal_mutex);
        writeLog("Heal queue is full. Recovery action was not queued.", 1, 0);
        return;
    }

    HealJob *job = calloc(1, sizeof(*job));
    if (job) {
        ++job_count;
        job->name = strdup(item->name);
        job->command = strdup(rule->command);
        if (!job->name || !job->command) {
            free_job(job);
            job = NULL;
        }
    }
    if (!job) {
        pthread_mutex_unlock(&heal_mutex);
        writeLog("Could not allocate heal job.", 2, 0);
        return;
    }
    if (!worker_started) {
        int error = almond_thread_create(&worker, NULL, heal_worker, NULL);
        if (error) {
            free_job(job);
            pthread_mutex_unlock(&heal_mutex);
            writeLog("Could not start recovery worker.", 2, 0);
            return;
        }
        worker_started = true;
    }

    job->id = item->id;
    job->timeout = rule->timeout;
    job->capture = capture_output;
    job->recheck = true;
    item->heal_attempted = true;
    enqueue(&pending, job);
    pthread_cond_signal(&job_ready);
    pthread_mutex_unlock(&heal_mutex);
}

bool heal_take_recheck(int *id, char **name)
{
    pthread_mutex_lock(&heal_mutex);
    HealJob *job = reload_depth || worker_stopping || is_stopping ? NULL : dequeue(&completed);
    bool found = job != NULL;
    if (found) {
        *id = job->id;
        *name = job->name;
        job->name = NULL;
        free_job(job);
    }
    pthread_mutex_unlock(&heal_mutex);
    return found;
}

void heal_invalidate_checks(void)
{
    pthread_mutex_lock(&heal_mutex);
    discard_queue(&pending);
    discard_queue(&completed);
    if (active)
        active->recheck = false;
    pthread_mutex_unlock(&heal_mutex);
}

void heal_set_reload_in_progress(bool in_progress)
{
    pthread_mutex_lock(&heal_mutex);
    if (in_progress)
        ++reload_depth;
    else if (reload_depth && --reload_depth == 0)
        pthread_cond_signal(&job_ready);
    pthread_mutex_unlock(&heal_mutex);
}

void heal_free(void)
{
    pthread_mutex_lock(&heal_mutex);
    worker_stopping = true;
    pthread_cond_signal(&job_ready);
    bool join_worker = worker_started;
    pthread_mutex_unlock(&heal_mutex);
    if (join_worker)
        pthread_join(worker, NULL);

    pthread_mutex_lock(&heal_mutex);
    discard_queue(&pending);
    discard_queue(&completed);
    free_rules(rules, rule_count);
    rules = NULL;
    rule_count = 0;
    worker_started = false;
    pthread_mutex_unlock(&heal_mutex);
}
