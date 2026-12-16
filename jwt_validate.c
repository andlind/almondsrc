#define _GNU_SOURCE
#include "jwt_validate.h"

#include <jwt.h>
#include <json-c/json.h>
#include <math.h>
#include <openssl/buffer.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "logger.h"

enum iam_provider { IAM_KEYCLOAK, IAM_ENTRA, IAM_OKTA, IAM_AUTH0, IAM_INVALID };

static enum iam_provider configured_provider = IAM_KEYCLOAK;
static char *configured_scope;
static char *next_key_file;

static struct {
    enum iam_provider provider;
    char *issuer;
    char *audience;
    char *scope;
    char **roles;
    size_t role_count;
    bool require_roles;
    char *keys[2];
} policy;

static bool configured(const char *value)
{
    return value && *value && strcasecmp(value, "none") != 0;
}

void process_iam_provider(ConfVal value)
{
    if (value.strval && strcmp(value.strval, "keycloak") == 0)
        configured_provider = IAM_KEYCLOAK;
    else if (value.strval && strcmp(value.strval, "entra") == 0)
        configured_provider = IAM_ENTRA;
    else if (value.strval && strcmp(value.strval, "okta") == 0)
        configured_provider = IAM_OKTA;
    else if (value.strval && strcmp(value.strval, "auth0") == 0)
        configured_provider = IAM_AUTH0;
    else
        configured_provider = IAM_INVALID;
}

static void set_option(char **destination, const char *value)
{
    char *copy = configured(value) ? strdup(value) : NULL;
    if (configured(value) && !copy) {
        config_report_error("Could not allocate IAM configuration.");
        return;
    }
    free(*destination);
    *destination = copy;
}

void process_iam_required_scope(ConfVal value)
{
    set_option(&configured_scope, value.strval);
}

void process_iam_next_public_key_file(ConfVal value)
{
    set_option(&next_key_file, value.strval);
}

static char *read_rsa_public_key(const char *path)
{
    FILE *file = fopen(path, "re");
    if (!file)
        return NULL;

    EVP_PKEY *key = PEM_read_PUBKEY(file, NULL, NULL, NULL);
    fclose(file);
    char *pem = NULL;
    if (key && EVP_PKEY_base_id(key) == EVP_PKEY_RSA && EVP_PKEY_bits(key) >= 2048) {
        BIO *buffer = BIO_new(BIO_s_mem());
        BUF_MEM *data;
        if (buffer && PEM_write_bio_PUBKEY(buffer, key) == 1) {
            BIO_get_mem_ptr(buffer, &data);
            pem = strndup(data->data, data->length);
        }
        BIO_free(buffer);
    }
    EVP_PKEY_free(key);
    ERR_clear_error();
    return pem;
}

static void clear_policy(void)
{
    free(policy.issuer);
    free(policy.audience);
    free(policy.scope);
    for (size_t i = 0; i < policy.role_count; ++i)
        free(policy.roles[i]);
    free(policy.roles);
    free(policy.keys[0]);
    free(policy.keys[1]);
    memset(&policy, 0, sizeof(policy));
}

void jwt_initialize(void)
{
    if (!configured(iam_public_key_file)) {
        if (next_key_file)
            writeLog("IAM requires almond.iamPublicKeyFile to enable bearer authentication.", LOG_ERROR, 1);
        return;
    }

    if (!configured(iam_issuer) || !configured(iam_aud) ||
        configured_provider == IAM_INVALID) {
        writeLog("IAM disabled: configure the issuer, audience and a supported provider.", LOG_ERROR, 1);
        return;
    }
    if ((configured_scope && strpbrk(configured_scope, " \t\r\n")) ||
        (configured_provider == IAM_ENTRA && !configured_scope && iam_roles_count == 0) ||
        (configured_provider == IAM_KEYCLOAK && enableIamRoles && iam_roles_count == 0)) {
        writeLog("IAM disabled: configure the required scope or accepted roles for the provider.", LOG_ERROR, 1);
        return;
    }
    if ((configured_provider == IAM_OKTA || configured_provider == IAM_AUTH0) &&
        !configured_scope) {
        writeLog("IAM disabled: Okta and Auth0 require almond.iamRequiredScope.", LOG_ERROR, 1);
        return;
    }

    policy.provider = configured_provider;
    policy.require_roles = enableIamRoles;
    policy.issuer = strdup(iam_issuer);
    policy.audience = strdup(iam_aud);
    policy.scope = configured_scope ? strdup(configured_scope) : NULL;

    if (!policy.issuer || !policy.audience || (configured_scope && !policy.scope))
        goto memory_error;
    if (iam_roles_count > 0) {
        policy.roles = calloc((size_t)iam_roles_count, sizeof(*policy.roles));
        if (!policy.roles)
            goto memory_error;
        for (int i = 0; i < iam_roles_count; ++i) {
            char *role = strdup(iam_roles_accepted[i]);
            if (!role)
                goto memory_error;
            policy.roles[policy.role_count++] = role;
        }
    }

    policy.keys[0] = read_rsa_public_key(iam_public_key_file);
    if (next_key_file)
        policy.keys[1] = read_rsa_public_key(next_key_file);
    if (!policy.keys[0] || (next_key_file && !policy.keys[1])) {
        writeLog("IAM disabled: the configured signing keys must be RSA public PEM files of at least 2048 bits.",
                 LOG_ERROR, 1);
        clear_policy();
    }
    return;

memory_error:
    writeLog("IAM disabled: could not initialize bearer policy.", LOG_ERROR, 1);
    clear_policy();
}

void jwt_shutdown(void)
{
    clear_policy();
    free(configured_scope);
    configured_scope = NULL;
    free(next_key_file);
    next_key_file = NULL;
}

static json_object *member(json_object *object, const char *name)
{
    json_object *value = NULL;
    json_object_object_get_ex(object, name, &value);
    return value;
}

static const char *claim_string(json_object *value)
{
    if (!json_object_is_type(value, json_type_string))
        return NULL;
    const char *string = json_object_get_string(value);
    return strlen(string) == (size_t)json_object_get_string_len(value) ? string : NULL;
}

static bool equals(json_object *value, const char *expected)
{
    const char *string = claim_string(value);
    return string && strcmp(string, expected) == 0;
}

static bool string_array_contains(json_object *values, const char *expected)
{
    if (!expected || !json_object_is_type(values, json_type_array))
        return false;
    bool matched = false;
    for (size_t i = 0; i < json_object_array_length(values); ++i) {
        const char *value = claim_string(json_object_array_get_idx(values, i));
        if (!value || !*value)
            return false;
        matched |= strcmp(value, expected) == 0;
    }
    return matched;
}

static bool allowed_audience(json_object *audience)
{
    return json_object_is_type(audience, json_type_array)
        ? string_array_contains(audience, policy.audience)
        : equals(audience, policy.audience);
}

static bool numeric_date(json_object *value, double *seconds)
{
    if (!json_object_is_type(value, json_type_int) &&
        !json_object_is_type(value, json_type_double))
        return false;
    *seconds = json_object_get_double(value);
    return isfinite(*seconds);
}

static bool valid_timestamps(json_object *claims)
{
    time_t now = time(NULL);
    double timestamp;
    if (now == (time_t)-1 ||
        !numeric_date(member(claims, "exp"), &timestamp) || timestamp <= (double)now)
        return false;

    json_object *value = NULL;
    if (json_object_object_get_ex(claims, "nbf", &value) &&
        (!numeric_date(value, &timestamp) || timestamp > (double)now))
        return false;

    /* Allow the issuer's clock to be up to 60 seconds ahead for iat. */
    return !json_object_object_get_ex(claims, "iat", &value) ||
        (numeric_date(value, &timestamp) && timestamp <= (double)now + 60.0);
}

static bool allowed_role(json_object *roles)
{
    if (!json_object_is_type(roles, json_type_array))
        return false;

    for (size_t i = 0; i < json_object_array_length(roles); ++i) {
        const char *role = claim_string(json_object_array_get_idx(roles, i));
        if (!role || !*role)
            continue;
        for (size_t j = 0; j < policy.role_count; ++j) {
            if (strcmp(role, policy.roles[j]) == 0)
                return true;
        }
    }
    return false;
}

static bool allowed_scope(const char *scopes)
{
    if (!scopes || !policy.scope)
        return false;

    size_t required_length = strlen(policy.scope);
    while (*scopes) {
        scopes += strspn(scopes, " ");
        size_t length = strcspn(scopes, " ");
        if (length == required_length && memcmp(scopes, policy.scope, length) == 0)
            return true;
        scopes += length;
    }
    return false;
}

static bool allowed_permissions(json_object *claims)
{
    if (policy.provider == IAM_OKTA)
        return string_array_contains(member(claims, "scp"), policy.scope);
    if (policy.provider == IAM_AUTH0)
        return allowed_scope(claim_string(member(claims, "scope")));

    if (policy.provider == IAM_ENTRA) {
        json_object *scopes = NULL;
        if (json_object_object_get_ex(claims, "scp", &scopes))
            return allowed_scope(claim_string(scopes));
        return equals(member(claims, "idtyp"), "app") &&
            allowed_role(member(claims, "roles"));
    }

    if (!policy.require_roles)
        return true;
    json_object *resources = member(claims, "resource_access");
    json_object *client = member(resources, "almond-api");
    return allowed_role(member(client, "roles"));
}

static jwt_t *verify_signature(const char *token)
{
    jwt_t *jwt = NULL;
    /* libjwt 1.x can report JWT_ALG_NONE on an unverified object.
     * Read the header and enforce the expected algorithm before verifying. */
    if (jwt_decode(&jwt, token, NULL, 0) != 0)
        return NULL;
    const char *algorithm = jwt_get_header(jwt, "alg");
    bool allowed = algorithm && strcmp(algorithm, "RS256") == 0;
    jwt_free(jwt);
    if (!allowed)
        return NULL;

    for (size_t i = 0; i < sizeof(policy.keys) / sizeof(policy.keys[0]); ++i) {
        const char *key = policy.keys[i];
        jwt = NULL;
        if (key && jwt_decode(&jwt, token, (const unsigned char *)key,
                              (int)strlen(key)) == 0) {
            if (jwt_get_alg(jwt) == JWT_ALG_RS256)
                return jwt;
            jwt_free(jwt);
        }
    }
    return NULL;
}

bool validate_jwt(const char *token, char *subject, size_t subject_size)
{
    if (!subject || subject_size == 0)
        return false;
    subject[0] = '\0';
    if (!policy.keys[0] || !token || !*token || strnlen(token, 65537) > 65536)
        return false;

    jwt_t *jwt = verify_signature(token);
    if (!jwt)
        return false;

    char *json = jwt_get_grants_json(jwt, NULL);
    jwt_free(jwt);
    if (!json)
        return false;

    json_object *claims = json_tokener_parse(json);
    free(json);
    const char *identity = claim_string(member(claims, "sub"));
    bool valid = identity && *identity && strlen(identity) < subject_size &&
        equals(member(claims, "iss"), policy.issuer) &&
        allowed_audience(member(claims, "aud")) &&
        valid_timestamps(claims) && allowed_permissions(claims);
    if (valid)
        memcpy(subject, identity, strlen(identity) + 1);
    json_object_put(claims);
    return valid;
}
