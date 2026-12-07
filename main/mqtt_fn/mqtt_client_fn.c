#include <string.h>
#include "esp_wifi.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "sdkconfig.h" 
#include "esp_log.h"
#include "cJSON.h"
#include "mqtt_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"


#include "global_fn/global_var.h"
#include "mqtt_client_fn.h"
#include "mqtt_state_fn.h"
#include "ota_fn/ota_update_fn.h"
#include "valve_fn/led_indicators.h"
#include "valve_fn/valve_process.h"
#include "log_fn/device_log.h"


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
static volatile bool mqtt_connected = false;
static TaskHandle_t mqtt_pub_task_handle = NULL;

// Guards mqtt_client against stop/destroy while another task publishes
static SemaphoreHandle_t s_client_lock = NULL;

/*---------------------------------------------------------------
 * TLS Certificate (Embedded in binary)
 *--------------------------------------------------------------*/
extern const uint8_t _binary_ca_cert_pem_start[];
extern const uint8_t _binary_ca_cert_pem_end[];

// 82.29.161.52
// mosquitto_pub -h 82.29.161.52 -p 1883   -t test/topic   -m '{"device":"pc","value":1234567890}'


/*===============================================================
 *          CONNECTION REPORT (sent to the server device log)
 *==============================================================*/
/*
 * Records why the device was offline (Wi-Fi drop reason, MQTT error)
 * and logs ONE summary entry when it is back online. A sealed device
 * can only report after the fact, so this entry is the outage record.
 * Short blips (< OUTAGE_LOG_MIN_SEC, no Wi-Fi drop) are not logged.
 */
#define OUTAGE_LOG_MIN_SEC   30

static portMUX_TYPE s_report_mux = portMUX_INITIALIZER_UNLOCKED;
static bool       s_offline          = true;    // boot counts as offline
static bool       s_ever_online      = false;
static TickType_t s_offline_since    = 0;
static int        s_mqtt_disconnects = 0;
static int        s_mqtt_errors      = 0;
static char       s_mqtt_error[40]   = "";      // first MQTT error of this outage
static int        s_wifi_drops       = 0;
static int        s_wifi_drop_reason = 0;       // why the Wi-Fi link dropped
static int        s_wifi_last_reason = 0;       // why the last reconnect failed

/* Short name for the common Wi-Fi disconnect reasons */
static const char *wifi_reason_name(int reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_EXPIRE:            return "auth_expire";
        case WIFI_REASON_AUTH_LEAVE:             return "ap_kicked";
        case WIFI_REASON_ASSOC_EXPIRE:           return "assoc_expire";
        case WIFI_REASON_ASSOC_TOOMANY:          return "ap_full";
        case WIFI_REASON_ASSOC_LEAVE:            return "leave";
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: return "4way_timeout";
        case WIFI_REASON_BEACON_TIMEOUT:         return "beacon_lost";
        case WIFI_REASON_NO_AP_FOUND:            return "no_ap";
        case WIFI_REASON_AUTH_FAIL:              return "auth_fail";
        case WIFI_REASON_ASSOC_FAIL:             return "assoc_fail";
        case WIFI_REASON_HANDSHAKE_TIMEOUT:      return "handshake_timeout";
        case WIFI_REASON_CONNECTION_FAIL:        return "conn_fail";
        default:                                 return "other";
    }
}

/* Caller holds s_report_mux */
static void report_mark_offline_locked(void)
{
    if (s_offline) return;
    s_offline          = true;
    s_offline_since    = xTaskGetTickCount();
    s_mqtt_disconnects = 0;
    s_mqtt_errors      = 0;
    s_mqtt_error[0]    = '\0';
    s_wifi_drops       = 0;
    s_wifi_drop_reason = 0;
    s_wifi_last_reason = 0;
}

/**
 * @brief Called by the Wi-Fi handler on every STA_DISCONNECTED
 *
 * @param reason         wifi_err_reason_t from the event
 * @param was_connected  true when the link was up (a real drop),
 *                       false for a failed reconnect attempt
 */
void net_report_wifi_disconnect(int reason, bool was_connected)
{
    taskENTER_CRITICAL(&s_report_mux);
    report_mark_offline_locked();
    if (was_connected) {
        s_wifi_drops++;
        if (s_wifi_drop_reason == 0) s_wifi_drop_reason = reason;
    } else {
        s_wifi_last_reason = reason;
    }
    taskEXIT_CRITICAL(&s_report_mux);
}

/**
 * @brief Short text of what is wrong right now, for supervisor logs
 *        e.g. "wifi r201 no_ap" or "mqtt sock 113"
 */
void net_report_last_issue(char *out, size_t out_size)
{
    int  wifi_reason;
    char mqtt_err[sizeof(s_mqtt_error)];

    taskENTER_CRITICAL(&s_report_mux);
    wifi_reason = s_wifi_last_reason ? s_wifi_last_reason : s_wifi_drop_reason;
    memcpy(mqtt_err, s_mqtt_error, sizeof(mqtt_err));
    taskEXIT_CRITICAL(&s_report_mux);

    if (wifi_reason && mqtt_err[0]) {
        snprintf(out, out_size, "wifi r%d %s, mqtt %s", wifi_reason, wifi_reason_name(wifi_reason), mqtt_err);
    } else if (wifi_reason) {
        snprintf(out, out_size, "wifi r%d %s", wifi_reason, wifi_reason_name(wifi_reason));
    } else if (mqtt_err[0]) {
        snprintf(out, out_size, "mqtt %s", mqtt_err);
    } else {
        snprintf(out, out_size, "no error seen");
    }
}

static void report_mqtt_disconnected(void)
{
    taskENTER_CRITICAL(&s_report_mux);
    report_mark_offline_locked();
    s_mqtt_disconnects++;
    taskEXIT_CRITICAL(&s_report_mux);
}

static void report_mqtt_error(const char *text)
{
    taskENTER_CRITICAL(&s_report_mux);
    report_mark_offline_locked();
    s_mqtt_errors++;
    if (s_mqtt_error[0] == '\0') {
        strlcpy(s_mqtt_error, text, sizeof(s_mqtt_error));
    }
    taskEXIT_CRITICAL(&s_report_mux);
}

/* MQTT connected: log the outage summary (or the first connect after boot) */
static void report_mqtt_connected(void)
{
    taskENTER_CRITICAL(&s_report_mux);
    bool       was_offline = s_offline;
    bool       first       = !s_ever_online;
    TickType_t since       = s_offline_since;
    int        mqtt_disc   = s_mqtt_disconnects;
    int        mqtt_errs   = s_mqtt_errors;
    int        drops       = s_wifi_drops;
    int        drop_reason = s_wifi_drop_reason;
    int        last_reason = s_wifi_last_reason;
    char       mqtt_err[sizeof(s_mqtt_error)];
    memcpy(mqtt_err, s_mqtt_error, sizeof(mqtt_err));
    s_offline     = false;
    s_ever_online = true;
    taskEXIT_CRITICAL(&s_report_mux);

    if (!was_offline) return;

    wifi_ap_record_t ap = {0};
    bool have_ap = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
    unsigned long secs = (unsigned long)((xTaskGetTickCount() - since) / configTICK_RATE_HZ);

    if (first) {
        /* Which AP (router or extender) and how strong, once per boot */
        DLOG_INFO("Online %lus after boot, AP %02x:%02x:%02x ch %d rssi %d",
                  secs, ap.bssid[3], ap.bssid[4], ap.bssid[5],
                  have_ap ? ap.primary : 0, have_ap ? ap.rssi : 0);
        return;
    }

    if (secs < OUTAGE_LOG_MIN_SEC && drops == 0) {
        ESP_LOGI(TAG, "Back online after %lus (short blip, not logged)", secs);
        return;
    }

    char msg[DEVICE_LOG_MSG_LEN];
    int  n = snprintf(msg, sizeof(msg), "Offline %lus.", secs);

    if (drops > 0 && n < (int)sizeof(msg)) {
        n += snprintf(msg + n, sizeof(msg) - n, " wifi drop r%d %s", drop_reason, wifi_reason_name(drop_reason));
        if (last_reason && last_reason != drop_reason && n < (int)sizeof(msg)) {
            n += snprintf(msg + n, sizeof(msg) - n, " (retry r%d %s)", last_reason, wifi_reason_name(last_reason));
        }
        if (n < (int)sizeof(msg)) n += snprintf(msg + n, sizeof(msg) - n, ";");
    }
    if ((mqtt_disc > 0 || mqtt_errs > 0) && n < (int)sizeof(msg)) {
        n += snprintf(msg + n, sizeof(msg) - n, " mqtt %d disc %d err", mqtt_disc, mqtt_errs);
        if (mqtt_err[0] && n < (int)sizeof(msg)) {
            n += snprintf(msg + n, sizeof(msg) - n, " (%s)", mqtt_err);
        }
        if (n < (int)sizeof(msg)) n += snprintf(msg + n, sizeof(msg) - n, ";");
    }
    if (have_ap && n < (int)sizeof(msg)) {
        snprintf(msg + n, sizeof(msg) - n, " now ch %d rssi %d", ap.primary, ap.rssi);
    }

    DLOG_WARN("%s", msg);
}


/**
 * @brief Publish a JSON message to a given sub-topic
 *
 * @param sub_topic  Sub-topic (e.g., "status", "state_data", "error")
 * @param message    cJSON object to publish
 * @return true when handed to the MQTT client
 */
bool mqtt_publish_message(const char *sub_topic, cJSON *message)
{
    if (s_client_lock == NULL || mqtt_client == NULL) {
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

    int msg_id = -1;
    xSemaphoreTake(s_client_lock, portMAX_DELAY);
    if (mqtt_client != NULL && mqtt_connected) {
        msg_id = esp_mqtt_client_publish( mqtt_client, full_topic, json_str, 0, 0, 0 );
    }
    xSemaphoreGive(s_client_lock);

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
 *        every 5 seconds while the broker is connected.
 *
 * Created once and never deleted: deleting it from stop_mqtt_client()
 * could kill it while it holds valveMutex or is inside a publish.
 */
void mqtt_publish_valve_data_task(void *pvParameters) {
    while (1) {
        // Publish valve data
        if (mqtt_is_connected()) {
            mqtt_publish_valve_data();
        }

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
            report_mqtt_connected(); 

            {
                wifi_ap_record_t ap;
                if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                    ESP_LOGI(TAG, "Via AP " MACSTR " ch=%d rssi=%d", MAC2STR(ap.bssid), ap.primary, ap.rssi);
                }
            }

            // Green LED slow blink = online (broker connected)
            led_blink2(&greenLED, 500, 5000);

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
            ESP_LOGW(TAG, "MQTT_EVENT_DISCONNECTED");
            mqtt_connected = false;
            report_mqtt_disconnected(); 

            // Still on Wi-Fi but no broker: 1 s blink (Wi-Fi only, not online).
            // If Wi-Fi itself dropped, the Wi-Fi handler sets the search blink.
            {
                wifi_ap_record_t ap;
                if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                    led_blink(&greenLED, 1000);
                }
            }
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
            ESP_LOGE(TAG, "MQTT_EVENT_ERROR");
            if (event->error_handle != NULL) {
                esp_mqtt_error_codes_t *e = event->error_handle;
                char short_err[40];

                if (e->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
                    ESP_LOGE(TAG, "  transport: esp_tls_err=0x%x tls_stack_err=0x%x cert_flags=0x%x sock_errno=%d (%s)",
                             e->esp_tls_last_esp_err, e->esp_tls_stack_err, e->esp_tls_cert_verify_flags,
                             e->esp_transport_sock_errno, strerror(e->esp_transport_sock_errno));
                    if (e->esp_transport_sock_errno != 0) {
                        snprintf(short_err, sizeof(short_err), "sock %d %s", e->esp_transport_sock_errno, strerror(e->esp_transport_sock_errno));
                    } else {
                        snprintf(short_err, sizeof(short_err), "tls 0x%x/0x%x", e->esp_tls_last_esp_err, e->esp_tls_stack_err);
                    }
                } else if (e->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
                    ESP_LOGE(TAG, "  broker refused connection, code=0x%x", e->connect_return_code);
                    snprintf(short_err, sizeof(short_err), "refused %d", e->connect_return_code);
                } else {
                    ESP_LOGE(TAG, "  error type=%d", e->error_type);
                    snprintf(short_err, sizeof(short_err), "type %d", e->error_type);
                }
                report_mqtt_error(short_err);
            }
            break;

        default:
            ESP_LOGI(TAG, "Other event id:%d", event->event_id);
            break;
    }

}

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
 *
 * @return true when the client is running (or already was)
 */
bool start_mqtt_client(void)
{
    if (s_client_lock == NULL) {
        s_client_lock = xSemaphoreCreateMutex();
        if (s_client_lock == NULL) {
            ESP_LOGE(TAG, "Failed to create MQTT client lock");
            return false;
        }
    }

    if (mqtt_client != NULL) {
        ESP_LOGW(TAG, "MQTT client already running");
        return true;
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
        .session.keepalive = 30,
    };
    ESP_LOGI("MQTT", "Broker URI = %s (%s)", mqtt_cfg.broker.address.uri, via_hub ? "Vortex hub" : "server");

    ESP_LOGI("TLS", "CA cert first byte: %02X", _binary_ca_cert_pem_start[0]);
    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_cfg);

    if (client == NULL) {
        ESP_LOGE(TAG, "Failed to initiate MQTT client");
        return false;
    }

    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);

    xSemaphoreTake(s_client_lock, portMAX_DELAY);
    mqtt_connected = false;
    mqtt_client = client;
    xSemaphoreGive(s_client_lock);

    if (esp_mqtt_client_start(client) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start MQTT client");
        stop_mqtt_client();
        return false;
    }

    // Create the valve data publishing task (once; it idles while offline)
    if (mqtt_pub_task_handle == NULL) {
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
            mqtt_pub_task_handle = NULL;
        }
    }

    return true;
}



/*===============================================================
 *                  STOP MQTT CLIENT
 *==============================================================*/

/**
 * @brief Stop and destroy the MQTT client
 *
 * The publish task is kept; it idles until the next start_mqtt_client().
 * The lock makes sure no task is inside a publish while the client is freed.
 */
void stop_mqtt_client(void)
{
    if (s_client_lock == NULL) {
        return;
    }

    xSemaphoreTake(s_client_lock, portMAX_DELAY);
    esp_mqtt_client_handle_t client = mqtt_client;
    mqtt_client = NULL;
    mqtt_connected = false;     // stop/destroy does not deliver a DISCONNECTED event

    if (client != NULL) {
        ESP_LOGI(TAG, "Stopping MQTT Client...");
        esp_mqtt_client_stop(client);
        esp_mqtt_client_destroy(client);
    }
    xSemaphoreGive(s_client_lock);
}