#ifndef ALMOND_API_SERVER_H
#define ALMOND_API_SERVER_H

#include <stdbool.h>
#include <stddef.h>

#include <json-c/json.h>
#include <openssl/ssl.h>

typedef char *(*AlmondApiDispatch)(json_object *request, const char *jwt_user,
                                   bool *prometheus_response);

/* Requests for which this returns true are served on the I/O workers without queueing. */
typedef bool (*AlmondApiReadOnly)(json_object *request);

int almond_api_listen(int listener);

/* The caller owns the listening socket and TLS context. */
int almond_api_serve(int listener, SSL_CTX *tls, size_t request_limit,
                     const char *version, AlmondApiDispatch dispatch,
                     AlmondApiReadOnly is_read_only);

void almond_api_publish_hostname(const char *hostname);
void almond_api_publish_plugin_count(int count);
void almond_api_free_metadata(void);

#endif
