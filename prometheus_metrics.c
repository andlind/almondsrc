#define _GNU_SOURCE

#include "prometheus_metrics.h"

#include <dirent.h>
#include <errno.h>
#include <locale.h>
#include <malloc.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static const struct prometheus_metric prometheus_metrics[] = {
    { "pid", "process_id",
      "Process identifier.", "gauge", 1.0 },

    { "uptime_seconds", "process_uptime_seconds",
      "Process uptime in seconds.", "gauge", 1.0 },

    { "plugin_count", "plugin_count",
      "Number of loaded plugins.", "gauge", 1.0 },

    { "user_cpu_time", "process_cpu_user_seconds_total",
      "Total user CPU time in seconds.", "counter", 1.0 },

    { "system_cpu_tume", "process_cpu_system_seconds_total",
      "Total system CPU time in seconds.", "counter", 1.0 },

    { "heap_allocated_kb", "process_heap_allocated_bytes",
      "Allocated heap memory in bytes.", "gauge", 1024.0 },

    { "heap_total_kb", "process_heap_total_bytes",
      "Total heap arena memory in bytes.", "gauge", 1024.0 },

    { "max_resident_set_size_kb", "process_max_resident_memory_bytes",
      "Maximum resident memory in bytes.", "gauge", 1024.0 },

    { "rss_kb", "process_resident_memory_bytes",
      "Current resident memory in bytes.", "gauge", 1024.0 },

    { "stack_size_kb", "process_stack_limit_bytes",
      "Process stack limit in bytes.", "gauge", 1024.0 },

    { "minor_page_faults", "process_minor_page_faults_total",
      "Minor page faults.", "counter", 1.0 },

    { "major_page_faults", "process_major_page_faults_total",
      "Major page faults.", "counter", 1.0 },

    { "swaps", "process_swaps_total",
      "Swap operations reported by getrusage.", "counter", 1.0 },

    { "block_input_ops", "process_block_input_operations_total",
      "Block input operations.", "counter", 1.0 },

    { "block_output_ops", "process_block_output_operations_total",
      "Block output operations.", "counter", 1.0 },

    { "ipc_msgs_sent", "process_ipc_messages_sent_total",
      "IPC messages sent.", "counter", 1.0 },

    { "ipc_msgs_received", "process_ipc_messages_received_total",
      "IPC messages received.", "counter", 1.0 },

    { "signals_received", "process_signals_received_total",
      "Signals received.", "counter", 1.0 },

    { "voluntary_context_switches",
      "process_context_switches_voluntary_total",
      "Voluntary context switches.", "counter", 1.0 },

    { "involuntary_context_switches",
      "process_context_switches_involuntary_total",
      "Involuntary context switches.", "counter", 1.0 },

    { "thread_count", "process_threads",
      "Number of live process threads.", "gauge", 1.0 },

    { "total_threads_since_start", "process_threads_started_total",
      "Threads started by Almond, including the main thread.", "counter", 1.0 },

    { "open_file_descriptors", "process_open_file_descriptors",
      "Number of currently open file descriptors.", "gauge", 1.0 },

    { "rchar", "process_io_read_chars_total",
      "Characters returned by read-like system calls.", "counter", 1.0 },

    { "wchar", "process_io_written_chars_total",
      "Characters passed to write-like system calls.", "counter", 1.0 },

    { "syscr", "process_io_read_syscalls_total",
      "Read-like system calls.", "counter", 1.0 },

    { "syscw", "process_io_write_syscalls_total",
      "Write-like system calls.", "counter", 1.0 },

    { "read_bytes", "process_io_storage_read_bytes_total",
      "Bytes fetched from storage.", "counter", 1.0 },

    { "write_bytes", "process_io_storage_written_bytes_total",
      "Bytes sent to storage.", "counter", 1.0 },

    { "cancelled_write_bytes", "process_io_cancelled_write_bytes_total",
      "Cancelled write bytes.", "counter", 1.0 }
};


static pthread_mutex_t thread_total_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t threads_started = 1;
static struct timespec started_at;
static bool have_start_time;

void almond_metrics_started(void)
{
    have_start_time = clock_gettime(CLOCK_MONOTONIC, &started_at) == 0;
}

int almond_thread_create(pthread_t *thread, const pthread_attr_t *attr,
                         void *(*entry)(void *), void *argument)
{
    int error = pthread_create(thread, attr, entry, argument);
    if (error == 0) {
        pthread_mutex_lock(&thread_total_lock);
        ++threads_started;
        pthread_mutex_unlock(&thread_total_lock);
    }
    return error;
}

static void add_proc_count(json_object *status, const char *field,
                           const char *directory, bool exclude_scan_fd)
{
    DIR *dir = opendir(directory);
    if (!dir)
        return;

    char scan_fd[32] = "";
    if (exclude_scan_fd) {
        int fd = dirfd(dir);
        if (fd < 0) {
            closedir(dir);
            return;
        }
        snprintf(scan_fd, sizeof(scan_fd), "%d", fd);
    }

    uint64_t count = 0;
    struct dirent *entry;
    errno = 0;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] != '.' && strcmp(entry->d_name, scan_fd) != 0)
            ++count;
    }
    bool complete = errno == 0;
    closedir(dir);
    if (complete)
        json_object_object_add(status, field, json_object_new_uint64(count));
}

static void add_resource_usage(json_object *status)
{
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        return;

    double user_time = usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6;
    double system_time = usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6;
    json_object_object_add(status, "user_cpu_time", json_object_new_double(user_time));
    /* Preserve the status JSON key used by existing clients. */
    json_object_object_add(status, "system_cpu_tume", json_object_new_double(system_time));
    json_object_object_add(status, "max_resident_set_size_kb", json_object_new_int64(usage.ru_maxrss));
    json_object_object_add(status, "minor_page_faults", json_object_new_int64(usage.ru_minflt));
    json_object_object_add(status, "major_page_faults", json_object_new_int64(usage.ru_majflt));
    json_object_object_add(status, "swaps", json_object_new_int64(usage.ru_nswap));
    json_object_object_add(status, "block_input_ops", json_object_new_int64(usage.ru_inblock));
    json_object_object_add(status, "block_output_ops", json_object_new_int64(usage.ru_oublock));
    json_object_object_add(status, "ipc_msgs_sent", json_object_new_int64(usage.ru_msgsnd));
    json_object_object_add(status, "ipc_msgs_received", json_object_new_int64(usage.ru_msgrcv));
    json_object_object_add(status, "signals_received", json_object_new_int64(usage.ru_nsignals));
    json_object_object_add(status, "voluntary_context_switches", json_object_new_int64(usage.ru_nvcsw));
    json_object_object_add(status, "involuntary_context_switches", json_object_new_int64(usage.ru_nivcsw));
}

static void add_memory_usage(json_object *status)
{
    struct mallinfo2 mi = mallinfo2();
    json_object_object_add(status, "heap_allocated_kb", json_object_new_uint64(mi.uordblks / 1024));
    json_object_object_add(status, "heap_total_kb", json_object_new_uint64(mi.arena / 1024));

    struct rlimit stack;
    if (getrlimit(RLIMIT_STACK, &stack) == 0 && stack.rlim_cur != RLIM_INFINITY)
        json_object_object_add(status, "stack_size_kb", json_object_new_uint64(stack.rlim_cur / 1024));

    long page_size = sysconf(_SC_PAGESIZE);
    FILE *statm = fopen("/proc/self/statm", "re");
    if (statm) {
        unsigned long long pages;
        if (page_size > 0 && fscanf(statm, "%*s %llu", &pages) == 1) {
            uint64_t page_kb = (uint64_t)page_size / 1024;
            if (page_kb > 0 && pages <= UINT64_MAX / page_kb)
                json_object_object_add(status, "rss_kb", json_object_new_uint64(pages * page_kb));
        }
        fclose(statm);
    }
}

static void add_io_usage(json_object *status)
{
    FILE *io = fopen("/proc/self/io", "re");
    if (!io)
        return;
    char line[256];
    while (fgets(line, sizeof(line), io)) {
        char key[64];
        unsigned long long value;
        if (sscanf(line, "%63[^:]: %llu", key, &value) == 2)
            json_object_object_add(status, key, json_object_new_uint64(value));
    }
    fclose(io);
}

json_object *collectAlmondStatus(const char *hostname, const char *version,
                                 int plugin_count)
{
    json_object *status = json_object_new_object();
    if (!status)
        return NULL;

    json_object_object_add(status, "hostname", json_object_new_string(hostname ? hostname : "unknown"));
    json_object_object_add(status, "almond_version", json_object_new_string(version));
    json_object_object_add(status, "pid", json_object_new_int64(getpid()));
    json_object_object_add(status, "plugin_count", json_object_new_int(plugin_count));
    struct timespec now;
    if (have_start_time && clock_gettime(CLOCK_MONOTONIC, &now) == 0) {
        double seconds = difftime(now.tv_sec, started_at.tv_sec);
        seconds += (now.tv_nsec - started_at.tv_nsec) / 1e9;
        json_object_object_add(status, "uptime_seconds", json_object_new_double(seconds));
    }

    pthread_mutex_lock(&thread_total_lock);
    uint64_t total = threads_started;
    pthread_mutex_unlock(&thread_total_lock);
    json_object_object_add(status, "total_threads_since_start", json_object_new_uint64(total));
    add_proc_count(status, "thread_count", "/proc/self/task", false);
    add_proc_count(status, "open_file_descriptors", "/proc/self/fd", true);
    add_resource_usage(status);
    add_memory_usage(status);
    add_io_usage(status);
    return status;
}

static void prometheusWriteLabel(FILE *out, const char *value)
{
    if (value == NULL)
        return;

    for (const char *p = value; *p != '\0'; ++p) {
        switch (*p) {
        case '\\':
            fputs("\\\\", out);
            break;
        case '"':
            fputs("\\\"", out);
            break;
        case '\n':
            fputs("\\n", out);
            break;
        default:
            fputc(*p, out);
            break;
        }
    }
}

char *writePrometheusMetrics(json_object *jobj)
{
    if (!jobj)
        return NULL;

    locale_t numeric_locale = newlocale(LC_NUMERIC_MASK, "C", (locale_t)0);
    if (numeric_locale == (locale_t)0)
        return NULL;
    locale_t previous_locale = uselocale(numeric_locale);
    if (previous_locale == (locale_t)0) {
        freelocale(numeric_locale);
        return NULL;
    }

    char *result = NULL;
    size_t result_size = 0;
    FILE *out = open_memstream(&result, &result_size);
    if (!out) {
        uselocale(previous_locale);
        freelocale(numeric_locale);
        return NULL;
    }

    const char *hostname = "unknown";
    const char *version = "unknown";
    json_object *value_obj = NULL;

    if (json_object_object_get_ex(jobj, "hostname", &value_obj) &&
        json_object_is_type(value_obj, json_type_string)) {
        hostname = json_object_get_string(value_obj);
    }

    if (json_object_object_get_ex(jobj, "almond_version", &value_obj) &&
        json_object_is_type(value_obj, json_type_string)) {
        version = json_object_get_string(value_obj);
    }

    const size_t count =
        sizeof(prometheus_metrics) / sizeof(prometheus_metrics[0]);

    for (size_t i = 0; i < count; ++i) {
        const struct prometheus_metric *metric = &prometheus_metrics[i];

        if (!json_object_object_get_ex(jobj, metric->json_key,
                                       &value_obj)) {
            continue;
        }

        enum json_type value_type = json_object_get_type(value_obj);
        if (value_type != json_type_int &&
            value_type != json_type_double) {
            continue;
        }

        fprintf(out, "# HELP almond_%s %s\n",
                metric->metric_name, metric->help);

        fprintf(out, "# TYPE almond_%s %s\n",
                metric->metric_name, metric->type);

        fprintf(out, "almond_%s{hostname=\"",
                metric->metric_name);

        prometheusWriteLabel(out, hostname);

        fputs("\",version=\"", out);
        prometheusWriteLabel(out, version);

        fputs("\"} ", out);
        if (value_type == json_type_int && metric->multiplier == 1.0) {
            fputs(json_object_get_string(value_obj), out);
        } else {
            double value = json_object_get_double(value_obj) * metric->multiplier;
            if (isfinite(value))
                fprintf(out, "%.17g", value);
            else
                fputs(isnan(value) ? "NaN" : signbit(value) ? "-Inf" : "+Inf", out);
        }
        fputs("\n\n", out);
    }

    bool failed = ferror(out);
    if (fclose(out) != 0)
        failed = true;
    uselocale(previous_locale);
    freelocale(numeric_locale);
    if (failed) {
        free(result);
        return NULL;
    }

    return result;
}
