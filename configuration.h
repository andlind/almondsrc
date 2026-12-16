#ifndef ALMOND_CONFIG_STRUCTURES_HEADER
#define ALMOND_CONFIG_STRUCTURES_HEADER

#include <stdbool.h>
#include <stddef.h>
#include <netinet/in.h>

typedef struct {
	int intval;
	char* strval;
} ConfVal;

typedef struct ConfigEntry {
	const char* name;
	void (*process)(ConfVal value);
} ConfigEntry;

int read_almond_config(const char *path, const ConfigEntry *entries, size_t count, bool reloading);
bool config_parse_bool(ConfVal value, bool *result);
void config_report_error(const char *message);
bool config_host_allowed(struct in_addr address);

// Configuration processing functions
void process_allow_all_hosts(ConfVal);
void process_almond_api(ConfVal);
void process_almond_heal(ConfVal);
void process_almond_log_heal(ConfVal);
void process_almond_port(ConfVal);
void process_almond_standalone(ConfVal);
void process_collector_metrics(ConfVal);
void process_collector_metadata(ConfVal);
void process_collector_server(ConfVal);
void process_collector_verbose(ConfVal);
void process_iam_aud(ConfVal);
void process_iam_issuer(ConfVal);
void process_iam_public_key_file(ConfVal);
void process_iam_roles_accepted(ConfVal);
void process_json_file(ConfVal);
void process_metrics_file(ConfVal);
void process_metrics_output_prefix(ConfVal);
void process_save_on_exit(ConfVal);
void process_plugin_declaration(ConfVal);
void process_plugin_directory(ConfVal);
void process_almond_certificate(ConfVal);
void process_clear_data_cache_interval(ConfVal);
void process_conf_dir(ConfVal);
void process_data_cache_time_frame(ConfVal);
void process_enable_clear_data_cache(ConfVal);
void process_enable_collector(ConfVal);
void process_enable_gardener(ConfVal);
void process_enable_iam_aud(ConfVal);
void process_enable_iam_roles(ConfVal);
void process_enable_kafka_export(ConfVal);
void process_enable_kafka_id(ConfVal);
void process_enable_kafka_ssl(ConfVal);
void process_enable_kafka_tags(ConfVal);
void process_almond_format(ConfVal);
void process_gardener_run_interval(ConfVal);
void process_gardener_script(ConfVal);
void process_host_name(ConfVal);
void process_init_sleep(ConfVal);
void process_inventory_file_name(ConfVal);
void process_kafka_ca_certificate(ConfVal);
void process_kafka_config_file(ConfVal);
void process_kafka_producer_certificate(ConfVal);
void process_kafka_start_id(ConfVal);
void process_kafka_tag(ConfVal);
void process_almond_key(ConfVal);
void process_almond_client_ca(ConfVal);
void process_data_dir(ConfVal);
void process_log_dir(ConfVal);
void process_log_plugin_output(ConfVal);
void process_log_to_stdout(ConfVal);
void process_mail_alerts(ConfVal);
void process_almond_quickstart(ConfVal);
void process_run_gardener_at_start(ConfVal);
void process_store_results(ConfVal);
void process_almond_sleep(ConfVal);
void process_save_inventory(ConfVal);
void process_slack_alerts(ConfVal);
void process_store_dir(ConfVal);
void process_truncate_log(ConfVal);
void process_truncate_log_interval(ConfVal);
void process_tune_master(ConfVal);
void process_tune_cycle(ConfVal);
void process_tune_timer(ConfVal);
void process_almond_scheduler_type(ConfVal);
void process_almond_api_tls(ConfVal);
void process_external_scheduler(ConfVal);
void process_schema_registry_url(ConfVal);
void process_schema_name(ConfVal);
void process_use_kafka_config(ConfVal);
void process_almond_push(ConfVal);
void process_metrics_push(ConfVal);
void process_file_push(ConfVal);
void process_push_url(ConfVal);
void process_push_port(ConfVal);
void process_push_interval(ConfVal);

int parse__conf_line(char *buf, const char *pluginDir);

// External declarations for globals used in config processing
extern bool collector_metrics;
extern bool collector_server;
extern bool collector_metadata;
extern bool collector_verbose;
extern bool enableCollector;
extern bool enableIamAud;
extern bool enableIamRoles;
extern bool local_api;
extern bool save_inventory;
extern bool use_push;
extern bool use_metrics_push;
extern bool use_file_push;
extern bool send_alerts_to_email;
extern bool send_alerts_to_slack;
extern int config_memalloc_fails;
extern int local_port;
extern int push_port;
extern int push_interval;
extern int iam_roles_count;
extern bool standalone;
extern bool try_to_heal;
extern bool log_heal_command;
extern bool use_ssl;
extern bool kafkaAvro;
extern char allowed_hosts_file[26];
extern char* jsonFileName;
extern char* metricsFileName;
extern char* inventoryFileName;
extern char* infostr;
extern char* push_url;
extern char* iam_aud;
extern char* iam_issuer;
extern char* iam_public_key_file;
extern char **iam_roles_accepted;
extern size_t jsonfilename_size;
extern size_t metricsfilename_size;
extern size_t inventoryfilename_size;
extern size_t infostr_size;

#endif

