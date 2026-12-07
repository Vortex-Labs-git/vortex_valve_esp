#include "wifi_supervisor.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_mac.h"

#include "log_fn/device_log.h"
#include "mqtt_fn/mqtt_client_fn.h"

static const char *TAG = "WIFI_SUP______TASK";

#define SUPERVISOR_PERIOD_MS   30000
#define STRIKES_RECONNECT      2      // ~1 min  → nudge
#define STRIKES_RESTART_WIFI   6      // ~3 min  → restart the stack
#define STRIKES_REBOOT         40     // ~20 min → last resort

// Wi-Fi associated + IP, but no MQTT broker connection. Typical behind a
// Wi-Fi extender: the device stays joined to the extender, but the extender
// stops forwarding its traffic to the router. Only a fresh join fixes it.
#define MQTT_STALL_REJOIN        4    // ~2 min  → leave and re-join the AP
#define MQTT_STALL_RESTART_WIFI  12   // ~6 min  → restart the Wi-Fi stack
#define MQTT_STALL_REJOIN_EVERY  20   // then re-join every ~10 min
#define MQTT_STALL_REBOOT        120  // ~60 min → last resort

// TLS needs ~40 KB of free heap; below this a reconnect can fail
#define LOW_HEAP_WARN_BYTES      30000

static volatile bool s_link_up = false;

// ---------------------------------------------------------------------------
// Guards. Declared weak so this file compiles on its own; implement the real
// ones in the modules that own that state and they override automatically.
// ---------------------------------------------------------------------------

/// True while the device is in setup / AP provisioning mode.
__attribute__((weak)) bool wifi_sup_provisioning(void) { return false; }

/// True while the phone app holds the direct AP WebSocket. Restarting WiFi
/// would drop it, and the server has only one client slot to give back.
__attribute__((weak)) bool wifi_sup_direct_client(void) { return false; }

/// True when no valve is open and the motor is not moving. Guards the reboot.
__attribute__((weak)) bool wifi_sup_valve_idle(void) { return true; }

bool wifi_link_is_up(void) { return s_link_up; }

static void wifi_supervisor_task(void *arg)
{
    int strikes = 0;
    int mqtt_stall = 0;
    bool low_heap_logged = false;
    char issue[64];

    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(SUPERVISOR_PERIOD_MS));

        /* Memory running low (leak or fragmentation) -> logged once per boot */
        uint32_t min_heap = esp_get_minimum_free_heap_size();
        if (!low_heap_logged && min_heap < LOW_HEAP_WARN_BYTES) {
            low_heap_logged = true;
            DLOG_WARN("Low memory: min free heap %lu bytes (now %lu)",
                      (unsigned long)min_heap, (unsigned long)esp_get_free_heap_size());
        }

        if (wifi_sup_provisioning() || wifi_sup_direct_client()) {
            strikes = 0;
            continue;
        }

        esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        wifi_ap_record_t ap;
        esp_netif_ip_info_t ip = {0};

        bool assoc  = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK);
        bool has_ip = netif
                   && esp_netif_get_ip_info(netif, &ip) == ESP_OK
                   && ip.ip.addr != 0;

        if (assoc && has_ip) {
            if (strikes) ESP_LOGI(TAG, "link healthy again after %d strikes", strikes);
            strikes = 0;
            s_link_up = true;

            /* ---- Wi-Fi is up: is the broker reachable through it? ---- */
            if (mqtt_is_connected()) {
                if (mqtt_stall) {
                    // the "Offline ..." device log is written by mqtt_client_fn.c on reconnect
                    ESP_LOGI(TAG, "MQTT back after %d checks", mqtt_stall);
                }
                mqtt_stall = 0;
                continue;
            }

            mqtt_stall++;
            ESP_LOGW(TAG, "WiFi up but MQTT offline, stall=%d ap=" MACSTR " ch=%d rssi=%d",
                     mqtt_stall, MAC2STR(ap.bssid), ap.primary, ap.rssi);

            if (mqtt_stall >= MQTT_STALL_REBOOT) {
                if (wifi_sup_valve_idle()) {
                    ESP_LOGE(TAG, "server unreachable ~60 min — rebooting");
                    vTaskDelay(pdMS_TO_TICKS(200));
                    device_restart("Server unreachable 60 min");
                } else if (mqtt_stall == MQTT_STALL_REBOOT) {
                    DLOG_WARN("Server unreachable ~60 min, reboot deferred — valve is active");
                }

            } else if (mqtt_stall == MQTT_STALL_REJOIN ||
                       (mqtt_stall > MQTT_STALL_RESTART_WIFI && mqtt_stall % MQTT_STALL_REJOIN_EVERY == 0)) {
                ESP_LOGW(TAG, "server unreachable, re-joining WiFi");
                if (mqtt_stall == MQTT_STALL_REJOIN) {
                    net_report_last_issue(issue, sizeof(issue));
                    DLOG_WARN("WiFi up, server unreachable ~2 min (%s, rssi %d), re-joining WiFi", issue, ap.rssi);
                }
                esp_wifi_disconnect();      // STA_DISCONNECTED handler stops MQTT and reconnects

            } else if (mqtt_stall == MQTT_STALL_RESTART_WIFI) {
                ESP_LOGW(TAG, "server unreachable, restarting wifi stack");
                net_report_last_issue(issue, sizeof(issue));
                DLOG_WARN("Server unreachable ~6 min (%s), restarting WiFi stack", issue);
                esp_wifi_stop();
                vTaskDelay(pdMS_TO_TICKS(500));
                esp_wifi_start();           // STA_START handler reconnects
            }
            continue;
        }

        strikes++;
        s_link_up = false;   // LED tells the truth within 30 s, always
        ESP_LOGW(TAG, "link check failed (assoc=%d ip=%d) strike=%d rssi=%d",  assoc, has_ip, strikes, assoc ? ap.rssi : 0);

        if (strikes == STRIKES_RECONNECT) {
            ESP_LOGW(TAG, "esp_wifi_connect()");
            esp_wifi_connect();

        } else if (strikes == STRIKES_RESTART_WIFI) {
            ESP_LOGW(TAG, "restarting wifi stack");
            net_report_last_issue(issue, sizeof(issue));
            DLOG_WARN("WiFi offline ~3 min (%s), restarting WiFi stack", issue);
            esp_wifi_stop();
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_wifi_start();   // STA_START handler reconnects

        } else if (strikes >= STRIKES_REBOOT) {
            if (wifi_sup_valve_idle()) {
                ESP_LOGE(TAG, "offline ~20 min — rebooting");
                vTaskDelay(pdMS_TO_TICKS(200));  // let the log flush
                // esp_restart();

                device_restart("WiFi offline 20 min");
            } else {
                ESP_LOGW(TAG, "reboot deferred — valve is active");
                if (strikes == STRIKES_REBOOT) {
                    DLOG_WARN("WiFi offline ~20 min, reboot deferred — valve is active");
                }
            }
        }
    }
}

void wifi_supervisor_start(void)
{
    static bool started = false;
    if (started) return;
    started = true;
    xTaskCreate(wifi_supervisor_task, "wifi_sup", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "supervisor started (%d s period)", SUPERVISOR_PERIOD_MS / 1000);
}