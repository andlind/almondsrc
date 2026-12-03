AUTOMAKE_OPTIONS = foreign

bin_PROGRAMS = almond

almond_SOURCES =
COMMON_SOURCES = plugins.c logger.c config.c collect.c jwt_validate.c alerting.c heal.c prometheus_metrics.c api_server.c api_server.h api_request_state.h

AM_CPPFLAGS = -I/usr/include
AM_LDFLAGS = -L/usr/lib64 -L/usr/local/lib -L/usr/lib

# Default flags
almond_CPPFLAGS = -I/usr/include/json_c
almond_CFLAGS = -g -Wall -std=c99 -O0
almond_LDFLAGS = -L/usr/lib/x86_64-linux-gnu -fstack-protector
if STATIC_BUILD
# configure puts the complete static dependency closure in LIBS.
# Automake appends LIBS after object files and LDADD.
almond_LDADD =
else
almond_LDADD = -lpthread -ljson-c -lcurl -lssl -lcrypto -lz -lm $(JWT_LIBS)
endif

if USE_MINIMAL
  almond_SOURCES += main_s.c api_s.c $(COMMON_SOURCES)
endif

if USE_KAFKA_ONLY
  almond_SOURCES += main.c api.c $(COMMON_SOURCES) mod_kafka.c
  almond_CPPFLAGS += -I/usr/include/librdkafka
if !STATIC_BUILD
  almond_LDADD += -lrdkafka
endif
endif

if USE_AVRO
  almond_SOURCES += main.c api.c  $(COMMON_SOURCES) mod_avro.c
  almond_CPPFLAGS += -I/usr/include/librdkafka -I/usr/include/avro -I/usr/include/libserdes
if !STATIC_BUILD
  almond_LDADD += -lserdes -lavro -lrdkafka
endif
endif

howrulibexecdir = /opt/almond
dist_howrulibexec_SCRIPTS = howru-init-secrets

install-exec-hook:
	@if test -z "$(DESTDIR)"; then \
		"$(howrulibexecdir)/howru-init-secrets" \
			--config-dir "$(sysconfdir)/almond"; \
	else \
		echo "Skipping HowRU key generation during package staging"; \
	fi
