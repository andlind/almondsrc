AUTOMAKE_OPTIONS = foreign

bin_PROGRAMS = almond

almond_SOURCES =
COMMON_SOURCES = daemon_support.c daemon_support.h daemon_commands.c plugins.c logger.c config.c collect.c jwt_validate.c alerting.c heal.c prometheus_metrics.c api_server.c api_server.h api_request_state.h

AM_CPPFLAGS = -I/usr/include
AM_LDFLAGS = -L/usr/lib64 -L/usr/local/lib -L/usr/lib

# Default flags
almond_CPPFLAGS = -I/usr/include/json_c
almond_CFLAGS = -g -Wall -std=c99 -O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -Wformat -Wformat-security
almond_LDFLAGS = -L/usr/lib/x86_64-linux-gnu -fstack-protector-strong -Wl,-z,relro,-z,now
if !STATIC_BUILD
almond_CFLAGS += -fPIE
almond_LDFLAGS += -pie
endif
if STATIC_BUILD
# configure puts the complete static dependency closure in LIBS.
# Automake appends LIBS after object files and LDADD.
almond_LDADD =
else
almond_LDADD = -lpthread -ljson-c -lcurl -lssl -lcrypto -lz -lm $(JWT_LIBS)
endif

if USE_MINIMAL
  almond_SOURCES += main.c api.c mod_nokafka.c $(COMMON_SOURCES)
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

noinst_HEADERS = alerting.h api.h api_audit.h api_request_state.h api_server.h collect.h \
	configuration.h constants.h daemon_support.h data.h heal.h jwt_validate.h kafkaapi.h \
	logger.h logging.h main.h mod_avro.h mod_kafka.h plugins.h prometheus_metrics.h \
	structures.h utils.h uthash.h version.h

EXTRA_DIST = README main.c api.c mod_kafka.c mod_nokafka.c mod_avro.c test_parse_perfdata.c \
	conf scripts plugins www musl howru start_almond.sh install_almond.sh gardener.py \
	memalloc.alm plugin_status.avsc plugins_status.avsc

# Identity provider credentials stay on the machine that owns them.
dist-hook:
	rm -f $(distdir)/www/api/.env
	find $(distdir) -name __pycache__ -type d -prune -exec rm -rf {} +

howrulibexecdir = /opt/almond
dist_howrulibexec_SCRIPTS = howru-init-secrets

install-exec-hook:
	@if test -z "$(DESTDIR)"; then \
		"$(howrulibexecdir)/howru-init-secrets" \
			--config-dir "$(sysconfdir)/almond"; \
	else \
		echo "Skipping HowRU key generation during package staging"; \
	fi
