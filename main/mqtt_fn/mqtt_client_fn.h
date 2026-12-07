#ifndef MQTT_CLIENT_FN_H
#define MQTT_CLIENT_FN_H

#include <stdbool.h>
#include <stddef.h>
#include "cJSON.h"

void mqtt_publish_valve_data(void);
bool mqtt_publish_message(const char *sub_topic, cJSON *message);
bool mqtt_is_connected(void);

bool start_mqtt_client(void);
void stop_mqtt_client(void);

/* Connection report for the device log (why the device was offline) */
void net_report_wifi_disconnect(int reason, bool was_connected);
void net_report_last_issue(char *out, size_t out_size);

#endif