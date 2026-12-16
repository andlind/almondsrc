#define _GNU_SOURCE
#include "daemon_support.h"
#include "main.h"
#include "logger.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define COMMAND_RECORD_SIZE 4096

static pthread_mutex_t spool_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t last_sequence;

int setApiCmdFile(const char *verb, const char *value)
{
    if (!verb || !value || !*verb || !*value ||
        strpbrk(verb, "\t\r\n") || strpbrk(value, "\t\r\n") ||
        strlen(verb) + strlen(value) + 2 >= COMMAND_RECORD_SIZE) {
        return -1;
    }

    char temporary[] = ALMOND_API_COMMAND_DIR "/.almond-XXXXXX";
    int fd = mkostemp(temporary, O_CLOEXEC);
    if (fd < 0) {
        writeLog("Could not create API command file.", 2, 0);
        return -1;
    }

    FILE *file = fdopen(fd, "w");
    bool ready = false;
    if (file) {
        ready = fprintf(file, "%s\t%s\n", verb, value) >= 0;
        if (fclose(file) != 0)
            ready = false;
    } else {
        close(fd);
    }

    int result = -1;
    if (ready) {
        pthread_mutex_lock(&spool_lock);
        struct timespec now = {0};
        clock_gettime(CLOCK_REALTIME, &now);
        uint64_t sequence = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        if (sequence <= last_sequence)
            sequence = last_sequence + 1;
        last_sequence = sequence;
        char destination[sizeof temporary + 32];
        snprintf(destination, sizeof destination,
                 ALMOND_API_COMMAND_DIR "/almond-%020" PRIu64 "-%s.cmd", sequence,
                 temporary + sizeof temporary - 7);
        /* Publish the complete record and leave an existing record untouched. */
        result = link(temporary, destination);
        pthread_mutex_unlock(&spool_lock);
    }
    unlink(temporary);
    if (result != 0)
        writeLog("Could not publish API command file.", 2, 0);
    return result;
}

FILE *almond_open_command_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return NULL;
    struct stat status;
    FILE *file = NULL;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode))
        file = fdopen(fd, "r");
    if (!file)
        close(fd);
    return file;
}

/* Return 1 for a complete record, 0 at EOF and -1 for an invalid record. */
int almond_read_record(FILE *file, char *buffer, size_t capacity)
{
    size_t length = 0;
    bool valid = true;
    int byte;
    while ((byte = fgetc(file)) != EOF && byte != '\n') {
        if (byte == '\0' || length == capacity - 1) {
            /* The caller can close a malformed command file immediately. */
            return -1;
        }
        buffer[length++] = (char)byte;
    }
    if (byte == EOF) {
        valid = !ferror(file);
        if (valid && length == 0)
            return 0;
    }
    if (length && buffer[length - 1] == '\r')
        --length;
    buffer[length] = '\0';
    return valid ? 1 : -1;
}

static int command_filename(const struct dirent *entry)
{
    size_t length = strlen(entry->d_name);
    return length > 4 && strcmp(entry->d_name + length - 4, ".cmd") == 0;
}

static void consume_command(const char *name, AlmondCommandHandler handler)
{
    char path[PATH_MAX];
    int length = snprintf(path, sizeof path, ALMOND_API_COMMAND_DIR "/%s", name);
    if (length < 0 || (size_t)length >= sizeof path)
        return;
    FILE *file = almond_open_command_file(path);
    if (!file)
        return;

    char record[COMMAND_RECORD_SIZE];
    int status = almond_read_record(file, record, sizeof record);
    bool complete = status == 1 && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    char *value = complete ? strchr(record, '\t') : NULL;

    /* Avoid replaying an action with side effects if unlink fails. */
    if (unlink(path) != 0) {
        writeLog("Could not remove pending API command file.", 1, 0);
        return;
    }
    if (value && value != record && value[1] && !strpbrk(value + 1, "\t\r")) {
        *value++ = '\0';
        if (handler(record, value) == 0)
            return;
    }
    writeLog("Rejected invalid API command file.", 1, 0);
}

int almond_drain_commands(AlmondCommandHandler handler)
{
    struct dirent **entries;
    int count = scandir(ALMOND_API_COMMAND_DIR, &entries, command_filename, alphasort);
    if (count < 0) {
        writeLog("Could not read the API command directory.", 1, 0);
        return -1;
    }
    for (int i = 0; i < count; ++i) {
        if (!almond_stop_requested())
            consume_command(entries[i]->d_name, handler);
        free(entries[i]);
    }
    free(entries);
    return 0;
}

int almond_write_config_value(const char *key, const char *value)
{
    const char *path = "/etc/almond/almond.conf";
    if (strpbrk(value, "\r\n"))
        return -1;

    FILE *source = almond_open_command_file(path);
    if (!source)
        return -1;
    struct stat status;
    char temporary[] = "/etc/almond/.almond.conf-XXXXXX";
    int fd = fstat(fileno(source), &status) == 0 ? mkostemp(temporary, O_CLOEXEC) : -1;
    if (fd < 0) {
        fclose(source);
        return -1;
    }

    FILE *target = fdopen(fd, "w");
    if (!target) {
        close(fd);
        fclose(source);
        unlink(temporary);
        return -1;
    }

    bool ok = fchown(fd, status.st_uid, status.st_gid) == 0 &&
              fchmod(fd, status.st_mode & 0777) == 0;
    char *line = NULL;
    size_t capacity = 0;
    size_t key_length = strlen(key);
    bool replaced = false;
    bool needs_newline = false;
    ssize_t length;
    while (ok && (length = getline(&line, &capacity, source)) >= 0) {
        const char *start = line + strspn(line, " \t");
        if (strncmp(start, key, key_length) == 0 &&
            start[key_length + strspn(start + key_length, " \t")] == '=') {
            ok = fprintf(target, "%s=%s\n", key, value) >= 0;
            needs_newline = false;
            replaced = true;
        } else {
            ok = fwrite(line, 1, (size_t)length, target) == (size_t)length;
            needs_newline = length && line[length - 1] != '\n';
        }
    }
    if (ok && !feof(source))
        ok = false;
    if (ok && !replaced)
        ok = fprintf(target, "%s%s=%s\n", needs_newline ? "\n" : "", key, value) >= 0;
    free(line);
    fclose(source);
    if (fflush(target) != 0 || fsync(fd) != 0)
        ok = false;
    if (fclose(target) != 0)
        ok = false;
    if (ok && rename(temporary, path) == 0)
        return 0;
    unlink(temporary);
    return -1;
}
