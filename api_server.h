#ifndef ALMOND_API_SERVER_H
#define ALMOND_API_SERVER_H

#include <stddef.h>

#include <json-c/json.h>
#include <openssl/ssl.h>

typedef char *(*AlmondApiDispatch)(json_object *request, const char *jwt_user);

int almond_api_listen(int listener);

/* The caller owns the listening socket and TLS context. */
int almond_api_serve(int listener, SSL_CTX *tls, size_t request_limit,
                     const char *version, AlmondApiDispatch dispatch);

void almond_api_publish_hostname(const char *hostname);
void almond_api_publish_plugin_count(int count);
void almond_api_free_metadata(void);

#endif
