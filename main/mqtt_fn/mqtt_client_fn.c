#include <string.h>
#include "esp_wifi.h"
#include "esp_netif.h"
#include "sdkconfig.h" 
#include "esp_log.h"
#include "cJSON.h"
#include "mqtt_client.h"


#include "global_fn/global_var.h"
#include "mqtt_client_fn.h"
#include "mqtt_state_fn.h"
#include "ota_fn/ota_update_fn.h"


/*---------------------------------------------------------------
 * Configuration Macros
 *--------------------------------------------------------------*/

// Vortex hub: Wi-Fi name starts with this -> use the hub's local broker
#define HUB_SSID_PREFIX     "Vortex_VHUB"
#define HUB_BROKER_PORT     1883

// MQTT Broker URI (set in menuconfig)
#define MQTT_BROKER_URI CONFIG_MQTT_BROKER_URI
// #define MQTT_BROKER_URI  "mqtts://82.29.161.52:8883

// Maximum allowed MQTT payload size
#define MAX_MQTT_PAYLOAD 4096

// Base topic structure:
// vortex_device/wifi_valve/<deviceIdentity.device_id>
static char base_topic[96];

static const char *TAG = "MQTT_CLIENT";
static esp_mqtt_client_handle_t mqtt_client;
static bool mqtt_connected = false;
static TaskHandle_t mqtt_pub_task_handle = NULL;

/*---------------------------------------------------------------
 * TLS Certificate (Embedded in binary)
 *--------------------------------------------------------------*/
extern const uint8_t _binary_ca_cert_pem_start[];
extern const uint8_t _binary_ca_cert_pem_end[];

// 82.29.161.52
// mosquitto_pub -h 82.29.161.52 -p 1883   -t test/topic   -m '{"device":"pc","value":1234567890}'



/**
 * @brief Publish a JSON message to a given sub-topic
 *
 * @param sub_topic  Sub-topic (e.g., "status", "state_data", "error")
 * @param message    cJSON object to publish
 * @return true when handed to the MQTT client
 */
bool mqtt_publish_message(const char *sub_topic, cJSON *message)
{
    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "MQTT client not initialized");
        return false;
    }

    if (!mqtt_connected) {
        ESP_LOGW(TAG, "MQTT not connected, skipping publish");
        return false;
    }

    if (message == NULL || sub_topic == NULL) {
        ESP_LOGE(TAG, "Invalid publish arguments");
        return false;
    }

    char *json_str = cJSON_PrintUnformatted(message);
    if (json_str == NULL) {
        ESP_LOGE(TAG, "Failed to serialize JSON");
        return false;
    }

    // Construct full topic:
    // vortex_device/wifi_valve/<deviceIdentity.device_id>/<sub_topic>
    char full_topic[128];
    snprintf(full_topic, sizeof(full_topic), "%s/%s", base_topic, sub_topic);

    // ESP_LOGI(TAG, "Publishing to %s", full_topic);
    ESP_LOGI(TAG, "Publish Payload: %s", json_str);

    int msg_id = esp_mqtt_client_publish( mqtt_client, full_topic, json_str, 0, 0, 0 );

    if (msg_id < 0) {
        ESP_LOGE(TAG, "Publish failed");
    }

    free(json_str);
    return msg_id >= 0;
}


/**
 * @brief true while the MQTT client is connected to the broker
 */
bool mqtt_is_connected(void)
{
    return mqtt_client != NULL && mqtt_connected;
}


/*===============================================================
 *                PUBLISH VALVE DATA (MAIN DATA SET)
 *==============================================================*/

/**
 * @brief Publish all valve-related data:
 *        - state_data
 *        - status
 *        - error
 */
void mqtt_publish_valve_data( void) 
{
    // Create and publish state data
    cJSON *valve_state_data = create_valve_state_data();
    if (valve_state_data == NULL) {
        ESP_LOGE(TAG, "Failed to create valve state data");
    } else {
        mqtt_publish_message("state_data", valve_state_data);
        // ESP_LOGI(TAG, "Valve state data published");
    }
    
    // Create and publish status data
    cJSON *valve_status = create_valve_status();
    if (valve_status == NULL) {
        ESP_LOGE(TAG, "Failed to create valve status");
    } else {
        mqtt_publish_message("status", valve_status);
        // ESP_LOGI(TAG, "Valve status published");
    }

    cJSON_Delete(valve_state_data);
    cJSON_Delete(valve_status);
}



/*===============================================================
 *            PERIODIC PUBLISH TASK (FreeRTOS)
 *==============================================================*/

/**
 * @brief FreeRTOS task that publishes valve data
 *        every 5 seconds.
 */
void mqtt_publish_valve_data_task(void *pvParameters) {
    while (1) {
        // Publish valve data
        mqtt_publish_valve_data();

        // Wait for a certain period before publishing again (e.g., 5 seconds)
        vTaskDelay(pdMS_TO_TICKS(5000));  // 5 seconds delay
    }
}




/*===============================================================
 *                  MQTT EVENT HANDLER
 *==============================================================*/

/**
 * @brief Handles all MQTT events:
 *        - CONNECTED
 *        - DISCONNECTED
 *        - SUBSCRIBED
 *        - DATA
 *        - ERROR
 */
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    static char topic[128];
    static char *rx_data = NULL;
    static int rx_data_len = 0;
    static int rx_bytes_received = 0;


    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;

    switch ( (esp_mqtt_event_id_t)event_id) {

        case MQTT_EVENT_CONNECTED:
            ESP_LOGI(TAG, "MQTT connected");
            mqtt_connected = true;

            // Broker reachable => WiFi, TLS, and auth all work on this build. Confirm the firmware so the bootloader stops arming rollback. No-op unless the partition is PENDING_VERIFY
            ota_confirm_running_firmware();

            // subscribe process init
            char topic_cmd_data[128];
            char topic_control_data[128];

            snprintf(topic_cmd_data, sizeof(topic_cmd_data), "%s/cmd_data", base_topic);
            snprintf(topic_control_data, sizeof(topic_control_data), "%s/control_data", base_topic);

            esp_mqtt_client_subscribe(client, topic_cmd_data, 0);
            esp_mqtt_client_subscribe(client, topic_control_data, 0);

            ESP_LOGI(TAG, "Subscribed to:");
            ESP_LOGI(TAG, "  %s", topic_cmd_data);
            ESP_LOGI(TAG, "  %s", topic_control_data);

            break;

        case MQTT_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
            mqtt_connected = false;
            break;

        case MQTT_EVENT_SUBSCRIBED:
            ESP_LOGI(TAG, "MQTT_EVENT_SUBSCRIBED, msg_id=%d", event->msg_id);
            break;
        
        case MQTT_EVENT_PUBLISHED:
            ESP_LOGI(TAG, "MQTT_EVENT_PUBLISHED, msg_id=%d", event->msg_id);
            break;

        case MQTT_EVENT_DATA:
            ESP_LOGI(TAG, "MQTT_EVENT_DATA");

            if (event->current_data_offset == 0) {
                // Copy topic
                if (event->topic_len < sizeof(topic)) {
                    memcpy(topic, event->topic, event->topic_len);
                    topic[event->topic_len] = '\0';
                } else {
                    ESP_LOGE(TAG, "Topic too long");
                    break;
                }
                // Copy data
                rx_data_len = event->total_data_len;
                rx_bytes_received = 0;
                if (rx_data_len > MAX_MQTT_PAYLOAD) {
                    ESP_LOGE(TAG, "Payload too large");

                    rx_data_len = 0; //
                    rx_bytes_received = 0; //
                    rx_data = NULL; //

                    break;
                }
                rx_data = malloc(rx_data_len + 1);
                // if (!rx_data) {
                //     ESP_LOGE(TAG, "Payload memory allocation failed");
                //     break;
                // }
                if (!rx_data) {
                    ESP_LOGE(TAG, "Payload memory allocation failed");

                    rx_data_len = 0;
                    rx_bytes_received = 0;
                    rx_data = NULL;

                    break;
                }
            }

            
            // if (event->data_len > 0){
            //     memcpy(rx_data + event->current_data_offset, event->data, event->data_len);
            //     rx_bytes_received += event->data_len;
            // }
            if (rx_data && event->data_len > 0) {
                memcpy(rx_data + event->current_data_offset, event->data, event->data_len);
                rx_bytes_received += event->data_len;
            }
            
            if(rx_bytes_received < rx_data_len) {
                break;
            }
            
            rx_data[rx_data_len] = '\0'; 
                
            ESP_LOGI(TAG, "RX topic: %s", topic);
            ESP_LOGI(TAG, "RX data : %s", rx_data);

            if (strstr(topic, "/cmd_data")) {
                mqtt_handle_cmd_data(rx_data);
            } else if (strstr(topic, "/control_data")) {
                mqtt_handle_control_data(rx_data);
            } else {
                mqtt_handle_topic(rx_data);
            }

            free(rx_data);
            rx_data = NULL;
            rx_data_len = 0;
            rx_bytes_received = 0;

            break;

        case MQTT_EVENT_ERROR:
            ESP_LOGI(TAG, "MQTT_EVENT_ERROR");
            break;

        default:
            ESP_LOGI(TAG, "Other event id:%d", event->event_id);
            break;
    }

}

+
/*===============================================================
 *                  BROKER SELECTION (Vortex hub or server)
 *==============================================================*/

/**
 * @brief True when the valve is on a Vortex hub Wi-Fi ("Vortex_VHUB...")
 */
static bool connected_to_hub(void)
{
    wifi_ap_record_t ap;

    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK) {
        return false;
    }
    return strncmp((const char *)ap.ssid, HUB_SSID_PREFIX, strlen(HUB_SSID_PREFIX)) == 0;
}

/**
 * @brief "mqtt://<gateway>:1883" (the hub is the Wi-Fi gateway, normally 192.168.4.1)
 */
static bool hub_broker_uri(char *out, size_t out_size)
{
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;

    if (sta == NULL || esp_netif_get_ip_info(sta, &ip) != ESP_OK || ip.gw.addr == 0) {
        return false;
    }
    snprintf(out, out_size, "mqtt://" IPSTR ":%d", IP2STR(&ip.gw), HUB_BROKER_PORT);
    return true;
}



/*===============================================================
 *                  START MQTT CLIENT
 *==============================================================*/

/**
 * @brief Initialize and start MQTT client
 */
void start_mqtt_client(void)
{
    if (mqtt_client != NULL) {
        ESP_LOGE(TAG, "MQTT client already initialized. Reconnecting...");
        // esp_mqtt_client_reconnect(mqtt_client);
        return;
    }

    ESP_LOGI(TAG, "Starting MQTT client...");

    snprintf(base_topic, sizeof(base_topic), "vortex_device/wifi_valve/%s", deviceIdentity.device_id);
    ESP_LOGI(TAG, "Base topic: %s", base_topic);

    
    // esp_mqtt_client_config_t mqtt_cfg = {
    //     .broker.address.uri = MQTT_BROKER_URI,
    //     .credentials.client_id = deviceIdentity.device_id,
    //     .broker.verification.certificate = (const char *)_binary_ca_cert_pem_start,
    //     .network.disable_auto_reconnect = false,
    //     .session.keepalive = 60,
    // };
    // ESP_LOGI("MQTT", "Broker URI = %s", MQTT_BROKER_URI);

    static char hub_uri[48];
    bool via_hub = connected_to_hub() && hub_broker_uri(hub_uri, sizeof(hub_uri));
    esp_mqtt_client_config_t mqtt_cfg = {
        .broker.address.uri = via_hub ? hub_uri : MQTT_BROKER_URI,
        .credentials.client_id = deviceIdentity.device_id,
        .broker.verification.certificate = via_hub ? NULL : (const char *)_binary_ca_cert_pem_start,
        .network.disable_auto_reconnect = false,
        .session.keepalive = 60,
    };
    ESP_LOGI("MQTT", "Broker URI = %s (%s)", mqtt_cfg.broker.address.uri, via_hub ? "Vortex hub" : "server");

    ESP_LOGI("TLS", "CA cert first byte: %02X", _binary_ca_cert_pem_start[0]);
    mqtt_client = esp_mqtt_client_init(&mqtt_cfg);

    if (mqtt_client == NULL) {
        ESP_LOGE(TAG, "Failed to initiate MQTT client");
        return;
    }

    esp_mqtt_client_register_event(mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(mqtt_client);


    // Create the valve data publishing task
    BaseType_t xReturned = xTaskCreate(
        mqtt_publish_valve_data_task,
        "mqtt_publish_valve_data",
        4096,
        NULL,
        tskIDLE_PRIORITY + 1,
        &mqtt_pub_task_handle
    );

    if (xReturned != pdPASS) {
        ESP_LOGE(TAG, "Failed to create valve data publishing task");
    }

}



/*===============================================================
 *                  STOP MQTT CLIENT
 *==============================================================*/

/**
 * @brief Stop MQTT client and delete publish task
 */
void stop_mqtt_client(void)
{
    if (mqtt_client != NULL) {
        ESP_LOGI(TAG, "Stopping MQTT Client...");
        esp_mqtt_client_stop(mqtt_client);
        esp_mqtt_client_destroy(mqtt_client); 

        mqtt_client = NULL;  
    }

    // Delete the valve data publishing task
    if (mqtt_pub_task_handle != NULL) {
        vTaskDelete(mqtt_pub_task_handle);
        mqtt_pub_task_handle = NULL;
    }
}