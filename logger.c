#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "logger.h"
#include "main.h"

#define DEFAULT_LOG_DIR "/var/log/almond"

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;
static FILE *log_stream;
static char *log_path;
static bool log_to_stdout;
static bool logger_closed;

static void log_io_error(const char *operation, const char *path, int error)
{
    fprintf(stderr, "Almond logger: %s %s: %s\n", operation,
            path ? path : "log stream", strerror(error));
}

void makeTimestamp(char *buffer, size_t size)
{
    if (!size)
        return;
    time_t now = time(NULL);
    struct tm local;
    if (!localtime_r(&now, &local) ||
        strftime(buffer, size, "%Y-%m-%d %H:%M:%S", &local) == 0)
        snprintf(buffer, size, "unknown time");
}

const char *levelString(LogLevel level)
{
    switch (level) {
        case LOG_INFO: return "[INFO]\t";
        case LOG_WARNING: return "[WARNING]\t";
        case LOG_ERROR: return "[ERROR]\t";
        default: return "[DEBUG]\t";
    }
}

int openLog(const char *directory)
{
    char *path;
    if (asprintf(&path, "%s/almond.log", directory && *directory ? directory : DEFAULT_LOG_DIR) < 0) {
        log_io_error("prepare", NULL, ENOMEM);
        return -1;
    }

    pthread_mutex_lock(&log_mutex);
    if (logger_closed) {
        pthread_mutex_unlock(&log_mutex);
        free(path);
        return -1;
    }

    FILE *next = fopen(path, "ae");
    if (!next) {
        int error = errno;
        pthread_mutex_unlock(&log_mutex);
        log_io_error("open", path, error);
        free(path);
        return -1;
    }

    if (log_stream && fclose(log_stream) != 0)
        log_io_error("close", log_path, errno);
    free(log_path);
    log_stream = next;
    log_path = path;
    pthread_mutex_unlock(&log_mutex);
    return 0;
}

void initLogger(void)
{
    openLog(logDir);
}

void setLogToStdout(bool enabled)
{
    pthread_mutex_lock(&log_mutex);
    log_to_stdout = enabled;
    pthread_mutex_unlock(&log_mutex);
}

void writeLog(const char *message, LogLevel level, int startup)
{
    (void)startup;
    if (!message)
        return;

    char timestamp[32];
    makeTimestamp(timestamp, sizeof timestamp);
    const char *label = levelString(level);
    pthread_mutex_lock(&log_mutex);
    if (!logger_closed) {
        if (log_stream && fprintf(log_stream, "%s | %s%s\n", timestamp, label, message) < 0)
            log_io_error("write", log_path, errno);
        if (log_to_stdout) {
            if (fprintf(stdout, "%s | %s%s\n", timestamp, label, message) < 0 ||
                fflush(stdout) == EOF)
                log_io_error("write", "stdout", errno);
        } else if (!log_stream) {
            fprintf(stderr, "%s | %s%s\n", timestamp, label, message);
        }
    }
    pthread_mutex_unlock(&log_mutex);
}

void flushLog(void)
{
    pthread_mutex_lock(&log_mutex);
    if (log_stream && fflush(log_stream) == EOF)
        log_io_error("flush", log_path, errno);
    pthread_mutex_unlock(&log_mutex);
}

int statLog(struct stat *status)
{
    pthread_mutex_lock(&log_mutex);
    int result = log_stream ? fstat(fileno(log_stream), status) : -1;
    pthread_mutex_unlock(&log_mutex);
    return result;
}

char *rotateLog(void)
{
    pthread_mutex_lock(&log_mutex);
    char *previous = NULL;
    int error = 0;
    if (!log_stream)
        goto done;
    if (fflush(log_stream) == EOF) {
        error = errno;
        goto done;
    }

    struct stat stream_status, path_status;
    if (fstat(fileno(log_stream), &stream_status) != 0 || lstat(log_path, &path_status) != 0) {
        error = errno;
        goto done;
    }
    if (!S_ISREG(path_status.st_mode) || stream_status.st_dev != path_status.st_dev ||
        stream_status.st_ino != path_status.st_ino) {
        error = EINVAL;
        goto done;
    }

    char *archive;
    if (asprintf(&archive, "%s.XXXXXX", log_path) < 0) {
        error = ENOMEM;
        goto done;
    }
    int fd = mkostemp(archive, O_CLOEXEC);
    if (fd < 0) {
        error = errno;
        free(archive);
        goto done;
    }
    close(fd);
    if (rename(log_path, archive) != 0) {
        error = errno;
        unlink(archive);
        free(archive);
        goto done;
    }

    fd = open(log_path, O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC,
              stream_status.st_mode & 0777);
    FILE *next = fd >= 0 ? fdopen(fd, "a") : NULL;
    if (!next) {
        error = errno;
        if (fd >= 0) {
            close(fd);
            unlink(log_path);
        }
        if (rename(archive, log_path) != 0) {
            log_io_error("restore", archive, errno);
            free(log_path);
            log_path = archive;
        } else {
            free(archive);
        }
        goto done;
    }
    if (fclose(log_stream) != 0)
        log_io_error("close", archive, errno);
    log_stream = next;
    previous = archive;

done:
    if (error)
        log_io_error("rotate", log_path, error);
    pthread_mutex_unlock(&log_mutex);
    return previous;
}

void closeLog(void)
{
    pthread_mutex_lock(&log_mutex);
    logger_closed = true;
    if (log_stream && fclose(log_stream) != 0)
        log_io_error("close", log_path, errno);
    log_stream = NULL;
    free(log_path);
    log_path = NULL;
    pthread_mutex_unlock(&log_mutex);
}

void cleanupLogger(void)
{
    closeLog();
}

void destroy_log_mutex(void)
{
    /* Detached callers can still enter writeLog() during daemon shutdown. */
}
