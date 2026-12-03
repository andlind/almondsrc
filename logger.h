#ifndef ALMOND_LOGGER_H
#define ALMOND_LOGGER_H

#include <stdbool.h>
#include <sys/stat.h>

typedef enum LogLevel {
    LOG_INFO = 0,
    LOG_WARNING = 1,
    LOG_ERROR = 2,
    LOG_DEBUG = 3
} LogLevel;

int openLog(const char *directory);
void setLogToStdout(bool enabled);
int statLog(struct stat *status);
/* On success the caller owns the returned path to the previous log. */
char *rotateLog(void);
void initLogger(void);
void flushLog(void);
void closeLog(void);
void cleanupLogger(void);
void destroy_log_mutex(void);
void writeLog(const char *message, LogLevel level, int startup);

#endif
