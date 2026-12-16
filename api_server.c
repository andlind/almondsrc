#define _GNU_SOURCE
#include "api_server.h"
#include "api_request_state.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <openssl/err.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "api_audit.h"
#include "configuration.h"
#include "jwt_validate.h"
#include "prometheus_metrics.h"

enum {
    API_IO_WORKERS = 16,
    API_CONNECTION_QUEUE = 64,
    API_COMMAND_QUEUE = 32,
    API_IO_DEADLINE_MS = 5000,
    API_MAX_REQUEST_BYTES = 1024 * 1024
};

static const char json_content_type[] = "application/json";
static const char metrics_type[] = "text/plain; version=0.0.4; charset=utf-8";
static const char bad_request[] = "{\"return\":\"Invalid API request.\"}\n";
static const char server_error[] = "{\"return\":\"Failed to prepare API response.\"}\n";
static const char busy_response[] = "{\"return\":\"Almond API command queue is full.\"}\n";

__thread struct AlmondApiCommandState *almond_api_command_state;

struct ApiRequest {
    int fd;
    SSL *ssl;
    json_object *body;
    char jwt_user[256];
    char *response;
    bool prometheus_response;
};

struct QueuedSocket {
    int fd;
    int64_t accepted_ms;
};

struct ApiServer {
    pthread_mutex_t lock;
    pthread_cond_t io_ready;
    pthread_cond_t command_ready;
    bool stopping;
    SSL_CTX *tls;
    size_t request_limit;
    const char *version;
    AlmondApiDispatch dispatch;
    AlmondApiReadOnly is_read_only;
    struct QueuedSocket sockets[API_CONNECTION_QUEUE];
    size_t socket_head;
    size_t socket_count;
    struct ApiRequest *commands[API_COMMAND_QUEUE];
    size_t command_head;
    size_t command_count;
    struct ApiRequest *responses[API_COMMAND_QUEUE];
    size_t response_head;
    size_t response_count;
    /* Reserve a response slot before accepting each command. */
    size_t commands_in_flight;
};

static pthread_mutex_t metadata_lock = PTHREAD_MUTEX_INITIALIZER;
static char *metrics_hostname;
static int metrics_plugin_count;

void almond_api_publish_hostname(const char *hostname)
{
    char *copy = hostname ? strdup(hostname) : NULL;
    if (hostname && !copy) {
        writeLog("Could not publish the Almond API hostname.", LOG_WARNING, 0);
        return;
    }
    pthread_mutex_lock(&metadata_lock);
    char *old = metrics_hostname;
    metrics_hostname = copy;
    pthread_mutex_unlock(&metadata_lock);
    free(old);
}

void almond_api_publish_plugin_count(int count)
{
    pthread_mutex_lock(&metadata_lock);
    metrics_plugin_count = count;
    pthread_mutex_unlock(&metadata_lock);
}

void almond_api_free_metadata(void)
{
    almond_api_publish_hostname(NULL);
}

static int64_t monotonic_ms(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool wait_for_socket(int fd, short events, int64_t deadline)
{
    struct pollfd watched = { .fd = fd, .events = events };
    for (;;) {
        int64_t now = monotonic_ms();
        if (now < 0 || now >= deadline)
            return false;
        int ready = poll(&watched, 1, (int)(deadline - now));
        if (ready > 0)
            return (watched.revents & events) != 0;
        if (ready == 0 || errno != EINTR)
            return false;
    }
}

static bool wait_for_tls(struct ApiRequest *request, int result, int64_t deadline)
{
    int error = SSL_get_error(request->ssl, result);
    if (error == SSL_ERROR_WANT_READ)
        return wait_for_socket(request->fd, POLLIN, deadline);
    if (error == SSL_ERROR_WANT_WRITE)
        return wait_for_socket(request->fd, POLLOUT, deadline);
    return false;
}

static bool open_tls(struct ApiRequest *request, SSL_CTX *context, int64_t deadline)
{
    request->ssl = SSL_new(context);
    if (!request->ssl || SSL_set_fd(request->ssl, request->fd) != 1)
        return false;
    for (;;) {
        ERR_clear_error();
        int result = SSL_accept(request->ssl);
        if (result == 1)
            return true;
        if (!wait_for_tls(request, result, deadline))
            return false;
    }
}

static ssize_t receive_data(struct ApiRequest *request, char *buffer,
                            size_t size, int64_t deadline)
{
    for (;;) {
        int64_t now = monotonic_ms();
        if (now < 0 || now >= deadline)
            return -1;
        if (request->ssl) {
            ERR_clear_error();
            int received = SSL_read(request->ssl, buffer, (int)size);
            if (received > 0)
                return received;
            if (!wait_for_tls(request, received, deadline))
                return -1;
        } else {
            ssize_t received = recv(request->fd, buffer, size, 0);
            if (received >= 0)
                return received;
            if (errno == EINTR)
                continue;
            if ((errno != EAGAIN && errno != EWOULDBLOCK) ||
                !wait_for_socket(request->fd, POLLIN, deadline))
                return -1;
        }
    }
}

static bool send_data(struct ApiRequest *request, const char *data,
                      size_t size, int64_t deadline)
{
    while (size) {
        int64_t now = monotonic_ms();
        if (now < 0 || now >= deadline)
            return false;
        ssize_t sent;
        if (request->ssl) {
            ERR_clear_error();
            int chunk = size > INT_MAX ? INT_MAX : (int)size;
            sent = SSL_write(request->ssl, data, chunk);
            if (sent <= 0) {
                if (!wait_for_tls(request, (int)sent, deadline))
                    return false;
                continue;
            }
        } else {
            sent = send(request->fd, data, size, MSG_NOSIGNAL);
            if (sent <= 0) {
                if (sent < 0 && errno == EINTR)
                    continue;
                if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
                    wait_for_socket(request->fd, POLLOUT, deadline))
                    continue;
                return false;
            }
        }
        data += sent;
        size -= (size_t)sent;
    }
    return true;
}

static void send_response(struct ApiRequest *request, const char *status,
                          const char *type, const char *body)
{
    size_t length = strlen(body);
    char header[256];
    int written = snprintf(header, sizeof header,
                           "HTTP/1.1 %s\r\nContent-Type:%s\r\n"
                           "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                           status, type, length);
    int64_t now = monotonic_ms();
    if (written <= 0 || (size_t)written >= sizeof header || now < 0)
        return;
    int64_t deadline = now + API_IO_DEADLINE_MS;
    if (send_data(request, header, (size_t)written, deadline) &&
        send_data(request, body, length, deadline)) {
        if (request->ssl) {
            ERR_clear_error();
            SSL_shutdown(request->ssl);
        }
    }
}

static void close_request(struct ApiRequest *request)
{
    SSL_free(request->ssl);
    close(request->fd);
    json_object_put(request->body);
    free(request->response);
    free(request);
}

static bool parse_length(const char *value, size_t limit, size_t *length)
{
    if (!*value)
        return false;
    size_t total = 0;
    for (; *value; ++value) {
        if (*value < '0' || *value > '9')
            return false;
        size_t digit = (size_t)(*value - '0');
        if (digit > limit || total > (limit - digit) / 10)
            return false;
        total = total * 10 + digit;
    }
    *length = total;
    return true;
}

static bool parse_headers(char *header, char *end, size_t limit,
                          size_t *length, const char **bearer)
{
    char *line_end = strstr(header, "\r\n");
    if (!line_end || line_end > end || strncmp(header, "POST ", 5) != 0)
        return false;
    bool have_length = false;
    bool have_auth = false;
    for (char *line = line_end + 2; line < end; line = line_end + 2) {
        line_end = strstr(line, "\r\n");
        if (!line_end || line_end > end)
            return false;
        *line_end = '\0';
        char *separator = strchr(line, ':');
        if (!separator)
            return false;
        *separator = '\0';
        char *value = separator + 1;
        value += strspn(value, " \t");
        char *tail = value + strlen(value);
        while (tail > value && (tail[-1] == ' ' || tail[-1] == '\t'))
            *--tail = '\0';
        if (strcasecmp(line, "Content-Length") == 0) {
            if (have_length || !parse_length(value, limit, length))
                return false;
            have_length = true;
        } else if (strcasecmp(line, "Transfer-Encoding") == 0) {
            return false;
        } else if (strcasecmp(line, "Authorization") == 0) {
            if (have_auth)
                return false;
            have_auth = true;
            if (strncasecmp(value, "Bearer", 6) == 0 &&
                (value[6] == ' ' || value[6] == '\t')) {
                value += 6;
                value += strspn(value, " \t");
                if (*value)
                    *bearer = value;
            }
        }
    }
    return have_length && *length > 0;
}

static bool trailing_space(const char *text, size_t length)
{
    for (size_t i = 0; i < length; ++i) {
        if (text[i] != ' ' && text[i] != '\t' &&
            text[i] != '\r' && text[i] != '\n')
            return false;
    }
    return true;
}

static bool read_request(struct ApiRequest *request, size_t limit, int64_t deadline)
{
    char *buffer = malloc(limit + 1);
    json_tokener *parser = json_tokener_new();
    if (!buffer || !parser) {
        free(buffer);
        if (parser)
            json_tokener_free(parser);
        return false;
    }

    json_tokener_set_flags(parser, JSON_TOKENER_STRICT | JSON_TOKENER_ALLOW_TRAILING_CHARS);
    size_t used = 0;
    size_t parsed = 0;
    size_t body_offset = 0;
    size_t content_length = 0;
    const char *bearer = NULL;
    bool raw_json = false;
    bool detected_format = false;
    bool valid = false;

    while (used < limit) {
        ssize_t n = receive_data(request, buffer + used, limit - used, deadline);
        if (n <= 0 || memchr(buffer + used, '\0', (size_t)n))
            break;
        used += (size_t)n;
        buffer[used] = '\0';

        if (!detected_format) {
            size_t first = strspn(buffer, " \t\r\n");
            if (first == used)
                continue;
            raw_json = buffer[first] == '{';
            detected_format = true;
        }
        if (!raw_json && body_offset == 0) {
            char *end = strstr(buffer, "\r\n\r\n");
            if (!end)
                continue;
            body_offset = (size_t)(end - buffer) + 4;
            if (!parse_headers(buffer, end, limit - body_offset, &content_length, &bearer))
                break;
            parsed = body_offset;
        }
        if (!raw_json && used - body_offset < content_length)
            continue;
        if (!raw_json && used - body_offset != content_length)
            break;

        size_t length = used - parsed;
        request->body = json_tokener_parse_ex(parser, buffer + parsed, (int)length);
        enum json_tokener_error error = json_tokener_get_error(parser);
        if (error == json_tokener_continue && raw_json) {
            parsed = used;
            continue;
        }
        if (error != json_tokener_success || !json_object_is_type(request->body, json_type_object))
            break;
        size_t end = json_tokener_get_parse_end(parser);
        valid = end <= length && trailing_space(buffer + parsed + end, length - end);
        break;
    }

    if (valid && bearer && !validate_jwt(bearer, request->jwt_user, sizeof request->jwt_user))
        writeLog("JWT decode or validation failed", LOG_WARNING, 0);
    json_tokener_free(parser);
    free(buffer);
    return valid;
}

static bool is_field(json_object *body, const char *field, const char *expected)
{
    json_object *value;
    if (!json_object_object_get_ex(body, field, &value) ||
        !json_object_is_type(value, json_type_string))
        return false;
    const char *text = json_object_get_string(value);
    size_t count = (size_t)json_object_get_string_len(value);
    size_t leading = strspn(text, " \t\r\n");
    size_t length = strlen(expected);
    return leading <= count && length <= count - leading &&
        memcmp(text + leading, expected, length) == 0 &&
        trailing_space(text + leading + length, count - leading - length);
}

static int process_endpoint(json_object *body)
{
    if (!is_field(body, "action", "almond"))
        return 0;
    if (is_field(body, "name", "metrics"))
        return API_ALMOND_METRICS;
    if (is_field(body, "name", "status"))
        return API_ALMOND_STATUS;
    if (is_field(body, "name", "version"))
        return API_ALMOND_VERSION;
    return 0;
}

static void send_process_status(struct ApiRequest *request, int action, const char *version)
{
    bool iam = request->jwt_user[0] != '\0';
    char local_user[API_AUDIT_USER_SIZE];
    const char *user = iam ? request->jwt_user : NULL;
    json_object *token;
    if (!user && json_object_object_get_ex(request->body, "token", &token) &&
        authenticate_api_token("/etc/almond/tokens", token, local_user, sizeof local_user))
        user = local_user;
    audit_api_request(user, iam, action, 0);

    json_object *status = NULL;
    if (action == API_ALMOND_VERSION) {
        status = json_object_new_object();
        if (status)
            json_object_object_add(status, "version", json_object_new_string(version));
    } else {
        pthread_mutex_lock(&metadata_lock);
        bool have_hostname = metrics_hostname != NULL;
        char *hostname = have_hostname ? strdup(metrics_hostname) : NULL;
        int count = metrics_plugin_count;
        pthread_mutex_unlock(&metadata_lock);
        if (!have_hostname || hostname)
            status = collectAlmondStatus(hostname, version, count);
        free(hostname);
    }

    if (!status) {
        send_response(request, "500 Internal Server Error", json_content_type, server_error);
        return;
    }
    if (action == API_ALMOND_METRICS) {
        char *text = writePrometheusMetrics(status);
        if (text)
            send_response(request, "200 OK", metrics_type, text);
        else
            send_response(request, "500 Internal Server Error", json_content_type, server_error);
        free(text);
    } else {
        const char *text = json_object_to_json_string_ext(status, JSON_C_TO_STRING_PRETTY);
        if (text)
            send_response(request, "200 OK", json_content_type, text);
        else
            send_response(request, "500 Internal Server Error", json_content_type, server_error);
    }
    json_object_put(status);
}

static bool queue_command(struct ApiServer *server, struct ApiRequest *request)
{
    pthread_mutex_lock(&server->lock);
    bool queued = !server->stopping && server->commands_in_flight < API_COMMAND_QUEUE;
    if (queued) {
        size_t tail = (server->command_head + server->command_count) % API_COMMAND_QUEUE;
        server->commands[tail] = request;
        ++server->command_count;
        ++server->commands_in_flight;
        pthread_cond_signal(&server->command_ready);
    }
    pthread_mutex_unlock(&server->lock);
    return queued;
}

/* Sends the dispatcher result and releases the request. */
static void finish_request(struct ApiRequest *request)
{
    if (request->response)
        send_response(request, "200 OK",
                      request->prometheus_response ? metrics_type : json_content_type,
                      request->response);
    else
        send_response(request, "500 Internal Server Error", json_content_type, server_error);
    close_request(request);
}

/* The I/O deadline starts when the connection was accepted, so time spent waiting in the queue counts. */
static void handle_client(struct ApiServer *server, struct QueuedSocket queued)
{
    struct ApiRequest *request = calloc(1, sizeof *request);
    if (!request) {
        close(queued.fd);
        return;
    }
    request->fd = queued.fd;
    int64_t deadline = queued.accepted_ms + API_IO_DEADLINE_MS;
    int64_t now = monotonic_ms();
    if (now < 0 || now >= deadline ||
        (server->tls && !open_tls(request, server->tls, deadline))) {
        close_request(request);
        return;
    }
    if (!read_request(request, server->request_limit, deadline)) {
        send_response(request, "400 Bad Request", json_content_type, bad_request);
        close_request(request);
        return;
    }

    int action = process_endpoint(request->body);
    if (action) {
        send_process_status(request, action, server->version);
    } else if (server->is_read_only && server->is_read_only(request->body)) {
        request->response = server->dispatch(request->body,
                                             request->jwt_user[0] ? request->jwt_user : NULL,
                                             &request->prometheus_response);
        finish_request(request);
        return;
    } else if (queue_command(server, request)) {
        return;
    } else {
        send_response(request, "503 Service Unavailable", json_content_type, busy_response);
    }
    close_request(request);
}

static void *io_worker(void *data)
{
    struct ApiServer *server = data;
    /* OpenSSL uses the socket BIO to write. A peer can close during a write. */
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &signals, NULL);

    for (;;) {
        pthread_mutex_lock(&server->lock);
        while (!server->stopping && !server->socket_count && !server->response_count)
            pthread_cond_wait(&server->io_ready, &server->lock);
        if (server->stopping) {
            pthread_mutex_unlock(&server->lock);
            break;
        }

        if (server->response_count) {
            struct ApiRequest *request = server->responses[server->response_head];
            server->response_head = (server->response_head + 1) % API_COMMAND_QUEUE;
            --server->response_count;
            --server->commands_in_flight;
            pthread_mutex_unlock(&server->lock);
            finish_request(request);
        } else {
            struct QueuedSocket queued = server->sockets[server->socket_head];
            server->socket_head = (server->socket_head + 1) % API_CONNECTION_QUEUE;
            --server->socket_count;
            pthread_mutex_unlock(&server->lock);
            handle_client(server, queued);
        }
    }
    return NULL;
}

static void *command_worker(void *data)
{
    struct ApiServer *server = data;
    for (;;) {
        pthread_mutex_lock(&server->lock);
        while (!server->stopping && !server->command_count)
            pthread_cond_wait(&server->command_ready, &server->lock);
        if (server->stopping) {
            pthread_mutex_unlock(&server->lock);
            break;
        }
        struct ApiRequest *request = server->commands[server->command_head];
        server->command_head = (server->command_head + 1) % API_COMMAND_QUEUE;
        --server->command_count;
        pthread_mutex_unlock(&server->lock);

        request->response = server->dispatch(request->body,
                                             request->jwt_user[0] ? request->jwt_user : NULL,
                                             &request->prometheus_response);
        pthread_mutex_lock(&server->lock);
        if (server->stopping) {
            pthread_mutex_unlock(&server->lock);
            close_request(request);
            break;
        }
        size_t tail = (server->response_head + server->response_count) % API_COMMAND_QUEUE;
        server->responses[tail] = request;
        ++server->response_count;
        pthread_cond_signal(&server->io_ready);
        pthread_mutex_unlock(&server->lock);
    }
    return NULL;
}

/* Hands a connection to the I/O workers. Returns false when their queue is full. */
static bool queue_socket(struct ApiServer *server, struct QueuedSocket queued)
{
    pthread_mutex_lock(&server->lock);
    bool accepted = server->socket_count < API_CONNECTION_QUEUE;
    if (accepted) {
        size_t tail = (server->socket_head + server->socket_count) % API_CONNECTION_QUEUE;
        server->sockets[tail] = queued;
        ++server->socket_count;
        pthread_cond_signal(&server->io_ready);
    }
    pthread_mutex_unlock(&server->lock);
    return accepted;
}

/*
 * New connections wait here until the client has sent its first bytes, so idle
 * or stalled clients do not occupy an I/O worker. A connection that stays silent
 * for API_IO_DEADLINE_MS is closed.
 */
static int accept_connections(struct ApiServer *server, int listener)
{
    struct QueuedSocket pending[API_CONNECTION_QUEUE];
    size_t pending_count = 0;
    int result = 0;

    int flags = fcntl(listener, F_GETFL, 0);
    if (flags < 0 || fcntl(listener, F_SETFL, flags | O_NONBLOCK) != 0) {
        writeLog("Almond could not configure the API listener.", LOG_ERROR, 0);
        return -1;
    }

    for (;;) {
        struct pollfd watched[API_CONNECTION_QUEUE + 1];
        watched[0] = (struct pollfd){ .fd = listener,
                                      .events = pending_count < API_CONNECTION_QUEUE ? POLLIN : 0 };
        int64_t now = monotonic_ms();
        int64_t wait = 1000;
        for (size_t i = 0; i < pending_count; ++i) {
            watched[i + 1] = (struct pollfd){ .fd = pending[i].fd, .events = POLLIN };
            int64_t left = pending[i].accepted_ms + API_IO_DEADLINE_MS - now;
            if (left < wait)
                wait = left;
        }
        if (now < 0 || wait < 0)
            wait = 0;

        int ready = poll(watched, (nfds_t)(pending_count + 1), (int)wait);
        if (ready < 0) {
            if (errno == EINTR)
                continue;
            writeLog("Almond API poll failed.", LOG_ERROR, 0);
            result = -1;
            break;
        }

        now = monotonic_ms();
        for (size_t i = pending_count; i-- > 0;) {
            bool expired = now < 0 || now >= pending[i].accepted_ms + API_IO_DEADLINE_MS;
            if (watched[i + 1].revents == 0 && !expired)
                continue;
            struct QueuedSocket queued = pending[i];
            pending[i] = pending[--pending_count];
            if (watched[i + 1].revents == 0 || !queue_socket(server, queued))
                close(queued.fd);
        }

        if (watched[0].revents & (POLLERR | POLLNVAL)) {
            result = -1;
            break;
        }
        if (!(watched[0].revents & (POLLIN | POLLHUP)))
            continue;

        for (size_t burst = 0; burst < API_CONNECTION_QUEUE && pending_count < API_CONNECTION_QUEUE; ++burst) {
            struct sockaddr_in client;
            socklen_t size = sizeof client;
            int fd = accept4(listener, (struct sockaddr *)&client, &size,
                             SOCK_CLOEXEC | SOCK_NONBLOCK);
            if (fd < 0) {
                if (errno == EINTR || errno == ECONNABORTED)
                    continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                    break;
                if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                    struct timespec retry = { .tv_nsec = 100000000 };
                    nanosleep(&retry, NULL);
                    break;
                }
                /* The listener was shut down while stopping Almond. */
                if (errno != EINVAL && errno != EBADF) {
                    writeLog("Almond could not accept an API connection.", LOG_ERROR, 0);
                    result = -1;
                }
                goto done;
            }
            if (!config_host_allowed(client.sin_addr)) {
                close(fd);
                writeLog("Rejected Almond API connection outside the host allowlist.", LOG_WARNING, 0);
                continue;
            }
            pending[pending_count++] = (struct QueuedSocket){ .fd = fd, .accepted_ms = monotonic_ms() };
        }
    }

done:
    for (size_t i = 0; i < pending_count; ++i)
        close(pending[i].fd);
    return result;
}

int almond_api_listen(int listener)
{
    return listen(listener, API_CONNECTION_QUEUE);
}

int almond_api_serve(int listener, SSL_CTX *tls, size_t request_limit,
                     const char *version, AlmondApiDispatch dispatch,
                     AlmondApiReadOnly is_read_only)
{
    struct ApiServer server = {
        .lock = PTHREAD_MUTEX_INITIALIZER,
        .io_ready = PTHREAD_COND_INITIALIZER,
        .command_ready = PTHREAD_COND_INITIALIZER,
        .tls = tls,
        .request_limit = request_limit < API_MAX_REQUEST_BYTES ? request_limit : API_MAX_REQUEST_BYTES,
        .version = version,
        .dispatch = dispatch,
        .is_read_only = is_read_only
    };

    pthread_t io[API_IO_WORKERS];
    size_t io_count = 0;
    pthread_t command;
    bool have_command = almond_thread_create(&command, NULL, command_worker, &server) == 0;
    if (have_command) {
        while (io_count < API_IO_WORKERS &&
               almond_thread_create(&io[io_count], NULL, io_worker, &server) == 0)
            ++io_count;
    }

    int result = 0;
    if (io_count != API_IO_WORKERS) {
        writeLog("Could not start all Almond API workers.", LOG_ERROR, 0);
        result = -1;
    } else {
        result = accept_connections(&server, listener);
    }

    pthread_mutex_lock(&server.lock);
    server.stopping = true;
    pthread_cond_broadcast(&server.io_ready);
    pthread_cond_broadcast(&server.command_ready);
    pthread_mutex_unlock(&server.lock);
    for (size_t i = 0; i < io_count; ++i)
        pthread_join(io[i], NULL);
    if (have_command)
        pthread_join(command, NULL);

    for (size_t i = 0; i < server.socket_count; ++i)
        close(server.sockets[(server.socket_head + i) % API_CONNECTION_QUEUE].fd);
    for (size_t i = 0; i < server.command_count; ++i)
        close_request(server.commands[(server.command_head + i) % API_COMMAND_QUEUE]);
    for (size_t i = 0; i < server.response_count; ++i)
        close_request(server.responses[(server.response_head + i) % API_COMMAND_QUEUE]);
    pthread_cond_destroy(&server.command_ready);
    pthread_cond_destroy(&server.io_ready);
    pthread_mutex_destroy(&server.lock);
    return result;
}
