/*
 * TIMMERFLOTTE-Bridge
 *
 * ESP32-S3 + ESP32-H2 (ESP Thread Border Router Board) als:
 *   - OpenThread Border Router (eigenes Thread-Netz)
 *   - Matter-Controller/Commissioner (Pairing per BLE, Subscriptions)
 *   - Webserver mit eigener Oberfläche
 *
 * Basiert auf esp-matter/examples/controller (Public Domain / CC0).
 */
#include <string.h>

#include <esp_err.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_netif_sntp.h>
#include <time.h>
#include <esp_ota_ops.h>
#include <esp_wifi.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <esp_system.h>

#include <esp_matter.h>
#include <esp_matter_console.h>
#include <esp_matter_controller_client.h>
#include <esp_matter_controller_console.h>
#include <esp_matter_controller_utils.h>
#if CONFIG_OPENTHREAD_BORDER_ROUTER
#include <esp_openthread_border_router.h>
#include <esp_openthread_lock.h>
#include <esp_ot_config.h>
#include <esp_spiffs.h>
#include <platform/ESP32/OpenthreadLauncher.h>
#endif
#include <common_macros.h>

#include "alerts.h"
#include "sensor_manager.h"
#include "thread_network.h"
#include "web_auth.h"
#include "web_server.h"

static const char *TAG = "app_main";

static void log_ip_address()
{
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK) {
        ESP_LOGI(TAG, "=====================================================");
        ESP_LOGI(TAG, " Weboberfläche: http://" IPSTR "/", IP2STR(&ip.ip));
        ESP_LOGI(TAG, "=====================================================");
    }
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::PublicEventTypes::kInterfaceIpAddressChanged:
        ESP_LOGI(TAG, "Interface IP Address changed");
        break;
    case chip::DeviceLayer::DeviceEventType::kESPSystemEvent:
        if (event->Platform.ESPSystemEvent.Base == IP_EVENT &&
            event->Platform.ESPSystemEvent.Id == IP_EVENT_STA_GOT_IP) {
#if CONFIG_OPENTHREAD_BORDER_ROUTER
            static bool s_br_initialized = false;
            if (!s_br_initialized) {
                esp_openthread_set_backbone_netif(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"));
                esp_openthread_lock_acquire(portMAX_DELAY);
                esp_openthread_border_router_init();
                esp_openthread_lock_release();
                s_br_initialized = true;
            }
            if (thread_net_ensure_started() != ESP_OK) {
                ESP_LOGE(TAG, "Thread-Netz konnte nicht gestartet werden");
            }
#endif
            static bool s_sntp_started = false;
            if (!s_sntp_started) {
                esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
                esp_netif_sntp_init(&sntp);
                s_sntp_started = true;
            }
            if (web_server_start() == ESP_OK) {
                // Neue Firmware läuft und die Weboberfläche ist erreichbar: Update bestätigen
                // (sonst springt der Bootloader beim nächsten Neustart zur alten Version zurück).
                esp_ota_mark_app_valid_cancel_rollback();
                // weniger Sendeleistung = kleinere Stromspitzen (schwache USB-Netzteile)
                esp_wifi_set_max_tx_power(CONFIG_TF_WIFI_MAX_TX_QDBM);
            }
            log_ip_address();
        }
        break;
    default:
        break;
    }
}

/* Übernimmt das WLAN aus menuconfig, falls noch keins (oder ein anderes) gespeichert ist. */
static void apply_wifi_from_kconfig()
{
    if (strlen(CONFIG_TF_WIFI_SSID) == 0) {
        return;
    }
    wifi_config_t current = {};
    if (esp_wifi_get_config(WIFI_IF_STA, &current) == ESP_OK &&
        strcmp(reinterpret_cast<const char *>(current.sta.ssid), CONFIG_TF_WIFI_SSID) == 0) {
        return; // bereits gespeichert, Matter-Plattform verbindet automatisch
    }
    wifi_config_t cfg = {};
    strlcpy(reinterpret_cast<char *>(cfg.sta.ssid), CONFIG_TF_WIFI_SSID, sizeof(cfg.sta.ssid));
    strlcpy(reinterpret_cast<char *>(cfg.sta.password), CONFIG_TF_WIFI_PASSWORD, sizeof(cfg.sta.password));
    ESP_LOGI(TAG, "Verbinde mit WLAN '%s'", CONFIG_TF_WIFI_SSID);
    esp_wifi_stop();
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_wifi_set_config(WIFI_IF_STA, &cfg);
    esp_wifi_start();
    esp_wifi_connect();
}

/* Neustarts wegen Unterspannung zählen (Anzeige in der Weboberfläche) */
static void count_brownouts()
{
    if (esp_reset_reason() != ESP_RST_BROWNOUT) {
        return;
    }
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) == ESP_OK) {
        uint32_t n = 0;
        nvs_get_u32(h, "brownouts", &n);
        nvs_set_u32(h, "brownouts", n + 1);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGW("app", "Neustart wegen Unterspannung – Netzteil zu schwach?");
}

extern "C" void app_main()
{
    nvs_flash_init();
    count_brownouts();

#if CONFIG_ENABLE_CHIP_SHELL
    // Serielle Konsole bleibt zum Debuggen aktiv (z. B. "matter esp ot_cli state")
    esp_matter::console::diagnostics_register_commands();
    esp_matter::console::wifi_register_commands();
    esp_matter::console::factoryreset_register_commands();
    esp_matter::console::init();
#if CONFIG_ESP_MATTER_CONTROLLER_ENABLE
    esp_matter::console::controller_register_commands();
#endif
#ifdef CONFIG_OPENTHREAD_BORDER_ROUTER
    esp_matter::console::otcli_register_commands();
#endif
#endif

    // Vor esp_matter::start(): der Webserver startet beim WLAN-Connect und braucht beides
    setenv("TZ", "CET-1CEST,M3.5.0,M10.5.0/3", 1); // deutsche Zeit inkl. Sommerzeit
    tzset();
    web_auth_init();
    sensors_init();
    alerts_init();

#ifdef CONFIG_OPENTHREAD_BORDER_ROUTER
#ifdef CONFIG_AUTO_UPDATE_RCP
    esp_vfs_spiffs_conf_t rcp_fw_conf = {
        .base_path = "/rcp_fw", .partition_label = "rcp_fw", .max_files = 10, .format_if_mount_failed = false};
    if (ESP_OK != esp_vfs_spiffs_register(&rcp_fw_conf)) {
        ESP_LOGE(TAG, "Failed to mount rcp firmware storage");
        return;
    }
    esp_rcp_update_config_t rcp_update_config = ESP_OPENTHREAD_RCP_UPDATE_CONFIG();
    openthread_init_br_rcp(&rcp_update_config);
#endif
    esp_openthread_platform_config_t config = {
        .radio_config = ESP_OPENTHREAD_DEFAULT_RADIO_CONFIG(),
        .host_config = ESP_OPENTHREAD_DEFAULT_HOST_CONFIG(),
        .port_config = ESP_OPENTHREAD_DEFAULT_PORT_CONFIG(),
    };
    set_openthread_platform_config(&config);
#endif

    esp_err_t err = esp_matter::start(app_event_cb);
    ABORT_APP_ON_FAILURE(err == ESP_OK, ESP_LOGE(TAG, "Matter-Start fehlgeschlagen: %d", err));

#if CONFIG_ESP_MATTER_COMMISSIONER_ENABLE
    esp_matter::lock::chip_stack_lock(portMAX_DELAY);
    esp_matter::controller::matter_controller_client::get_instance().init(112233, 1, 5580);
    esp_matter::controller::matter_controller_client::get_instance().setup_commissioner();
    esp_matter::lock::chip_stack_unlock();
#endif

    apply_wifi_from_kconfig();
}
