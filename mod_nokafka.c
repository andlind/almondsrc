/* Kafka entry points for the minimal build (./configure --disable-kafka). */
#include "config.h"

#include <stdbool.h>

#include "mod_kafka.h"

void setKafkaConfigFile(const char *path) { (void)path; }
void setKafkaTopic(const char *name) { (void)name; }
char *getKafkaTopic(void) { return NULL; }
int loadKafkaConfig() { return 1; }
int init_kafka_producer() { return 1; }
void free_kafka_memalloc() {}
void process_kafka_avro(ConfVal value) { (void)value; }

int send_message_to_gkafka(const char *payload) { (void)payload; return -1; }
int send_avro_message_to_gkafka(char *brokers, char *topic, const GKafkaMessage *msg)
{
    (void)brokers; (void)topic; (void)msg;
    return -1;
}
int send_message_to_kafka(char *brokers, char *topic, char *payload)
{
    (void)brokers; (void)topic; (void)payload;
    return -1;
}
int send_ssl_message_to_kafka(char *brokers, char *ca, char *cert, char *key, char *topic, char *payload)
{
    (void)brokers; (void)ca; (void)cert; (void)key; (void)topic; (void)payload;
    return -1;
}
int send_avro_message_to_kafka(char *brokers, char *topic, const char *name, const char *id,
                               const char *tag, const char *lastChange, const char *lastRun,
                               const char *dataName, const char *nextRun, const char *pluginName,
                               const char *pluginOutput, const char *pluginStatus,
                               const char *pluginStatusChanged, int pluginStatusCode)
{
    (void)brokers; (void)topic; (void)name; (void)id; (void)tag; (void)lastChange; (void)lastRun;
    (void)dataName; (void)nextRun; (void)pluginName; (void)pluginOutput; (void)pluginStatus;
    (void)pluginStatusChanged; (void)pluginStatusCode;
    return -1;
}
int send_ssl_avro_message_to_kafka(char *brokers, char *ca, char *cert, char *key, char *topic,
                                   const char *name, const char *id, const char *tag,
                                   const char *lastChange, const char *lastRun,
                                   const char *dataName, const char *nextRun,
                                   const char *pluginName, const char *pluginOutput,
                                   const char *pluginStatus, const char *pluginStatusChanged,
                                   int pluginStatusCode)
{
    (void)brokers; (void)ca; (void)cert; (void)key; (void)topic; (void)name; (void)id; (void)tag;
    (void)lastChange; (void)lastRun; (void)dataName; (void)nextRun; (void)pluginName;
    (void)pluginOutput; (void)pluginStatus; (void)pluginStatusChanged; (void)pluginStatusCode;
    return -1;
}
