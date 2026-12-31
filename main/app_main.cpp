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
#include <mdns.h>
#include <time.h>
#include <esp_ota_ops.h>
#include <esp_wifi.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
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
#include "online_update.h"
#include <driver/usb_serial_jtag.h>
#include "ble_sensors.h"
#include "boot_log.h"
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

/*
 * Sanftstart für schwache USB-Netzteile: Nach jedem Neustart wegen Unterspannung
 * wartet die Bridge länger, bevor sie Funk einschaltet, und sendet mit weniger
 * Leistung. Läuft sie 2 Minuten stabil, gilt beim nächsten Start wieder Normalbetrieb.
 */
static uint8_t s_bo_streak = 0;      // Unterspannungs-Neustarts hintereinander
static int8_t s_tx_qdbm = CONFIG_TF_WIFI_MAX_TX_QDBM;

static void apply_tx_power()
{
    esp_wifi_set_max_tx_power(s_tx_qdbm);
}

static void streak_reset_cb(void *)
{
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "bo_streak", 0);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "Stromversorgung stabil – nächster Start wieder mit voller Leistung");
}

static void app_event_cb(const ChipDeviceEvent *event, intptr_t arg)
{
    switch (event->Type) {
    case chip::DeviceLayer::DeviceEventType::PublicEventTypes::kInterfaceIpAddressChanged:
        ESP_LOGI(TAG, "Interface IP Address changed");
        break;
    case chip::DeviceLayer::DeviceEventType::kESPSystemEvent:
        if (event->Platform.ESPSystemEvent.Base == WIFI_EVENT &&
            event->Platform.ESPSystemEvent.Id == WIFI_EVENT_STA_START) {
            apply_tx_power(); // vor Suche und Verbindungsaufbau
            boot_log_stage(BOOT_STAGE_WIFI);
        }
        if (event->Platform.ESPSystemEvent.Base == WIFI_EVENT &&
            event->Platform.ESPSystemEvent.Id == WIFI_EVENT_STA_DISCONNECTED) {
            const uint8_t r = event->Platform.ESPSystemEvent.Data.WiFiStaDisconnected.reason;
            ESP_LOGW(TAG, "WLAN getrennt, Grund %u", r);
            boot_log_wifi_fail(r);
        }
        if (event->Platform.ESPSystemEvent.Base == IP_EVENT &&
            event->Platform.ESPSystemEvent.Id == IP_EVENT_STA_GOT_IP) {
            boot_log_stage(BOOT_STAGE_IP);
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
                apply_tx_power();
                boot_log_stage(BOOT_STAGE_WEB);
                online_update_init(); // sucht 1 min später und dann alle 12 h nach neuen Versionen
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

/* USB-Host (PC) vorhanden? Bis zu wait_ms warten. */
static bool usb_host_present(int wait_ms)
{
    for (int t = 0; t <= wait_ms; t += 50) {
        if (usb_serial_jtag_is_connected()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return false;
}

/* Wird der PC später getrennt, darf die Konsole (Priorität 5) nicht alles blockieren:
 * ohne Host auf niedrigste Priorität, mit Host wieder normal. */
static void console_guard_cb(void *)
{
    static TaskHandle_t console = nullptr;
    if (!console) {
        console = xTaskGetHandle("console");
        if (!console) {
            return;
        }
    }
    const UBaseType_t want = usb_serial_jtag_is_connected() ? 5 : tskIDLE_PRIORITY;
    if (uxTaskPriorityGet(console) != want) {
        vTaskPrioritySet(console, want);
    }
}

static void start_console_guard()
{
    static esp_timer_handle_t t;
    const esp_timer_create_args_t args = {.callback = console_guard_cb, .arg = nullptr,
                                          .dispatch_method = ESP_TIMER_TASK, .name = "conguard",
                                          .skip_unhandled_events = true};
    if (esp_timer_create(&args, &t) == ESP_OK) {
        esp_timer_start_periodic(t, 500ULL * 1000);
    }
}

/* Neustarts wegen Unterspannung zählen (Anzeige in der Weboberfläche) */
static void count_brownouts()
{
    const bool brownout = esp_reset_reason() == ESP_RST_BROWNOUT;
    nvs_handle_t h;
    if (nvs_open("tfbridge", NVS_READWRITE, &h) == ESP_OK) {
        uint8_t streak = 0;
        nvs_get_u8(h, "bo_streak", &streak);
        if (brownout) {
            if (streak < 10) streak++;
            // Ein einzelner „Brownout“ beim Einstecken ist beim ESP32-S3 normal (Spannung steigt
            // erst an). Als echtes Netzteil-Problem zählt erst der 2. in Folge ohne stabilen Lauf.
            if (streak >= 2) {
                uint32_t n = 0;
                nvs_get_u32(h, "brownouts2", &n);
                nvs_set_u32(h, "brownouts2", n + 1);
            }
        } else {
            streak = 0;
        }
        nvs_set_u8(h, "bo_streak", streak);
        nvs_commit(h);
        nvs_close(h);
        s_bo_streak = streak >= 2 ? streak - 1 : 0; // Sanftstart-Stufe
    }
    // Sendeleistung je nach Anzahl der Fehlstarts: 15 -> 13 -> 11 -> 8,5 dBm
    static const int8_t kStep[] = {CONFIG_TF_WIFI_MAX_TX_QDBM, 52, 44, 34};
    const int8_t want = kStep[s_bo_streak < 3 ? s_bo_streak : 3];
    s_tx_qdbm = want < CONFIG_TF_WIFI_MAX_TX_QDBM ? want : CONFIG_TF_WIFI_MAX_TX_QDBM;
    if (s_bo_streak) {
        ESP_LOGW("app", "Wiederholte Unterspannung – Sanftstart Stufe %u, WLAN max. %.1f dBm", s_bo_streak,
                 s_tx_qdbm / 4.0);
    }
    // Netzteil nach dem Einstecken zur Ruhe kommen lassen, bevor WLAN/BLE/Thread starten
    const int delay_ms = 400 + 1500 * (s_bo_streak < 4 ? s_bo_streak : 4);
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
}

/* Macht die Weboberfläche unter http://timmerflotte.local erreichbar (zusätzlich zum Matter-Hostnamen). */
void app_publish_name()
{
    static const char *kName = "timmerflotte";
    static uint32_t s_ip = 0;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = {};
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK || !ip.ip.addr) {
        return;
    }
    const bool known = mdns_hostname_exists(kName);
    if (known && s_ip == ip.ip.addr) {
        return;
    }
    mdns_ip_addr_t a = {};
    a.addr.type = ESP_IPADDR_TYPE_V4;
    a.addr.u_addr.ip4 = ip.ip;
    const esp_err_t err = known ? mdns_delegate_hostname_set_address(kName, &a) : mdns_delegate_hostname_add(kName, &a);
    if (err == ESP_OK) {
        s_ip = ip.ip.addr;
        ESP_LOGI(TAG, "Weboberfläche auch unter http://%s.local/", kName);
    }
}

int8_t app_wifi_tx_qdbm() { return s_tx_qdbm; }
uint8_t app_brownout_streak() { return s_bo_streak; }

extern "C" void app_main()
{
    nvs_flash_init();
    boot_log_start();
    count_brownouts();

#if CONFIG_ENABLE_CHIP_SHELL
    // Serielle Konsole nur mit PC: ohne USB-Host liefert read() in ESP-IDF 5.4 sofort -1
    // (IDF-14303), die Matter-Shell dreht dann ohne Pause und blockiert den Start.
    if (usb_host_present(1500)) {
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
    start_console_guard();
    } else {
        ESP_LOGI(TAG, "Kein PC an USB – serielle Konsole bleibt aus");
    }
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
    boot_log_stage(BOOT_STAGE_MATTER);

#if CONFIG_ESP_MATTER_COMMISSIONER_ENABLE
    esp_matter::lock::chip_stack_lock(portMAX_DELAY);
    esp_matter::controller::matter_controller_client::get_instance().init(112233, 1, 5580);
    esp_matter::controller::matter_controller_client::get_instance().setup_commissioner();
    esp_matter::lock::chip_stack_unlock();
#endif

    ble_sensors_init(); // SwitchBot-Thermometer

    apply_wifi_from_kconfig();

    // 2 Minuten ohne Unterspannung = stabil
    if (s_bo_streak) {
        static esp_timer_handle_t t;
        const esp_timer_create_args_t args = {.callback = streak_reset_cb, .arg = nullptr,
                                              .dispatch_method = ESP_TIMER_TASK, .name = "bo_streak",
                                              .skip_unhandled_events = true};
        if (esp_timer_create(&args, &t) == ESP_OK) {
            esp_timer_start_once(t, 120ULL * 1000 * 1000);
        }
    }
}
