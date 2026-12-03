/*
 * The minimal target still selects api_s.c. Reuse the implementation
 * from api.c with Kafka-specific code disabled.
 */
#define ALMOND_API_MINIMAL_BUILD
#include "api.c"
