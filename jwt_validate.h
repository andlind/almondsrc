#ifndef JWT_VALIDATE_H
#define JWT_VALIDATE_H

#include <stdbool.h>
#include <stddef.h>

#include "configuration.h"

void process_iam_provider(ConfVal value);
void process_iam_required_scope(ConfVal value);
void process_iam_next_public_key_file(ConfVal value);

/* Initialize once after startup configuration, before starting the API. */
void jwt_initialize(void);
void jwt_shutdown(void);

/* Return a verified subject for the action-level audit log. */
bool validate_jwt(const char *token, char *subject, size_t subject_size);

#endif
