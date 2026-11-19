/*
 * ESP32 water feeder with Home Assistant MQTT discovery.
 *
 * Behaviour
 * ---------
 * - Every CONFIG_WATER_FEEDER_CHECK_INTERVAL_MIN minutes the float sensor is
 *   read and its state is published to Home Assistant ("wakeup").
 * - If the tank is low, the pump runs until the float reports full or the
 *   CONFIG_WATER_FEEDER_MAX_FILL_SECONDS safety limit is reached.
 * - The fill action is reported while it happens and when it finishes.
 * - The following commands are accepted over MQTT:
 *      <base>/cmd/fill         run one fill cycle now
 *      <base>/cmd/refresh      read the float and publish the current state
 *      <base>/cmd/reset        reset the persisted fill statistics
 *      <base>/cmd/restart      reboot the ESP32
 *      <base>/cmd/enabled      ON/OFF: enable or disable automation (persisted)
 *      <base>/cmd/pump_toggle  one emergency relay pulse (stop a stuck pump)
 *
 * Home Assistant entities are created automatically through MQTT discovery.
 */

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "mqtt_client.h"

#include "firmware_version.h" /* generated from PROJECT_VER by the build */
#include "wifi_config.h"      /* generated from .env by the build */

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "water_feeder";

/* -------------------------------------------------------------------------
 * Hardware configuration
 * ---------------------------------------------------------------------- */
#define FLOATER_PIN ((gpio_num_t)CONFIG_WATER_FEEDER_FLOATER_PIN)
#define RELAY_PIN   ((gpio_num_t)CONFIG_WATER_FEEDER_RELAY_PIN)

#define GPIO_INPUT_PIN_SEL (1ULL << FLOATER_PIN)

/* --- Relay wiring -------------------------------------------------------
 * This relay module expects:
 *   ON  = input driven to 3.3 V
 *   OFF = input high-impedance (floating, not driven low)
 * Set RELAY_OFF_IS_HIGH_Z to 0 if you use a normal push-pull relay module.
 */
#define RELAY_OFF_IS_HIGH_Z 1

/* -------------------------------------------------------------------------
 * MQTT / Home Assistant topic layout
 * ---------------------------------------------------------------------- */
#define WF_BASE_TOPIC       CONFIG_WATER_FEEDER_MQTT_BASE_TOPIC
#define WF_STATE_TOPIC      WF_BASE_TOPIC "/state"
#define WF_AVAIL_TOPIC      WF_BASE_TOPIC "/availability"
#define WF_CMD_PREFIX       WF_BASE_TOPIC "/cmd/"

#define WF_CMD_ENABLED_TOPIC     WF_CMD_PREFIX "enabled"
#define WF_CMD_PUMP_TOGGLE_TOPIC WF_CMD_PREFIX "pump_toggle"

/* OTA topics. The update/status state is retained so Home Assistant can
 * restore it after a restart. */
#define WF_OTA_STATE_TOPIC   WF_BASE_TOPIC "/ota/state"
#define WF_OTA_STATUS_TOPIC  WF_BASE_TOPIC "/ota/status"
#define WF_OTA_MANIFEST_TOPIC WF_BASE_TOPIC "/ota/manifest_url"
#define WF_OTA_CMD           WF_CMD_PREFIX "ota"
#define WF_OTA_CHECK_CMD     WF_CMD_PREFIX "ota_check"
#define WF_OTA_MANIFEST_CMD  WF_CMD_PREFIX "ota_manifest"

#define WF_DISCOVERY_PREFIX CONFIG_WATER_FEEDER_HA_DISCOVERY_PREFIX
#define WF_DEVICE_NAME      CONFIG_WATER_FEEDER_DEVICE_NAME

#define WF_DEVICE_JSON                                                        \
    "{\"identifiers\":[\"" WF_BASE_TOPIC "\"],"                               \
    "\"name\":\"" WF_DEVICE_NAME "\","                                        \
    "\"manufacturer\":\"DIY\","                                               \
    "\"model\":\"ESP32 Water Feeder\","                                       \
    "\"sw_version\":\"" WF_SW_VERSION "\"}"

#define WF_AVAILABILITY_JSON                                                  \
    "\"availability_topic\":\"" WF_AVAIL_TOPIC "\","                          \
    "\"payload_available\":\"online\","                                       \
    "\"payload_not_available\":\"offline\","

#define WF_ORIGIN_JSON                                                        \
    "\"origin\":{\"name\":\"water_feeder\","                                  \
    "\"sw_version\":\"" WF_SW_VERSION "\"},"

/* -------------------------------------------------------------------------
 * Timing
 * ---------------------------------------------------------------------- */
static const TickType_t check_interval_ticks =
    pdMS_TO_TICKS((uint32_t)CONFIG_WATER_FEEDER_CHECK_INTERVAL_MIN * 60U * 1000U);
static const TickType_t fill_time_tick = pdMS_TO_TICKS(1000); /* 1 second */

/* -------------------------------------------------------------------------
 * Command bits (set from the MQTT task, handled by the feeder task)
 * ---------------------------------------------------------------------- */
#define WF_CMD_FILL_BIT    (1U << 0)
#define WF_CMD_REFRESH_BIT (1U << 1)
#define WF_CMD_RESET_BIT   (1U << 2)
#define WF_CMD_RESTART_BIT (1U << 3)
#define WF_CMD_ENABLE_BIT  (1U << 4)
#define WF_CMD_DISABLE_BIT (1U << 5)
#define WF_CMD_PUMP_TOGGLE_BIT (1U << 6)

#define WF_CMD_ALL_BITS                                                       \
    (WF_CMD_FILL_BIT | WF_CMD_REFRESH_BIT | WF_CMD_RESET_BIT |                 \
     WF_CMD_RESTART_BIT | WF_CMD_ENABLE_BIT | WF_CMD_DISABLE_BIT |             \
     WF_CMD_PUMP_TOGGLE_BIT)

static EventGroupHandle_t s_events;

/* OTA work is handled by its own task so a download never blocks the feeder
 * task or the MQTT event handler. */
#define WF_OTA_CHECK_BIT   (1U << 0)
#define WF_OTA_INSTALL_BIT (1U << 1)
#define WF_OTA_ALL_BITS    (WF_OTA_CHECK_BIT | WF_OTA_INSTALL_BIT)

/* -------------------------------------------------------------------------
 * State reported to Home Assistant
 * ---------------------------------------------------------------------- */
typedef enum {
    FILL_RESULT_NONE = 0,
    FILL_RESULT_FILLED,
    FILL_RESULT_MAX_TIME,
    FILL_RESULT_ALREADY_FULL,
    FILL_RESULT_ABORTED,
} fill_result_t;

typedef struct {
    bool enabled;
    bool water_full;
    bool pump_on;
    bool filling;
    int last_fill_seconds;
    fill_result_t last_fill_result;
    uint32_t fill_count;
    uint32_t total_fill_seconds;
} feeder_state_t;

static feeder_state_t s_state;
static bool s_pump_on = false;
/* Set from the MQTT task to interrupt a fill that is in progress. The fill
 * loop checks it once per second and turns the pump off. */
static volatile bool s_fill_abort = false;
static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static volatile bool s_mqtt_connected = false;

/* -------------------------------------------------------------------------
 * OTA state
 * ---------------------------------------------------------------------- */
#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA

#define WF_OTA_URL_MAX    512
#define WF_OTA_VERSION_MAX 64
#define WF_OTA_TEXT_MAX   256

static EventGroupHandle_t s_ota_events;
static SemaphoreHandle_t s_ota_mutex;

static char s_ota_manifest_url[WF_OTA_URL_MAX];
static char s_ota_image_url[WF_OTA_URL_MAX];
static char s_ota_latest_version[WF_OTA_VERSION_MAX];
static char s_ota_release_url[WF_OTA_TEXT_MAX];
static char s_ota_release_summary[WF_OTA_TEXT_MAX];

static volatile bool s_ota_in_progress = false;
static volatile int s_ota_progress_percent = -1;

#define WF_NVS_KEY_OTA_MANIFEST "ota_manifest"

#endif /* CONFIG_WATER_FEEDER_ENABLE_OTA */

/* -------------------------------------------------------------------------
 * NVS persistence for the fill statistics
 * ---------------------------------------------------------------------- */
#define WF_NVS_NAMESPACE      "water_feeder"
#define WF_NVS_KEY_FILL_COUNT "fill_count"
#define WF_NVS_KEY_TOTAL_SECS "total_seconds"
#define WF_NVS_KEY_ENABLED    "enabled"

static void load_statistics(void)
{
    nvs_handle_t handle;
    if (nvs_open(WF_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    uint32_t value = 0;
    if (nvs_get_u32(handle, WF_NVS_KEY_FILL_COUNT, &value) == ESP_OK) {
        s_state.fill_count = value;
    }
    if (nvs_get_u32(handle, WF_NVS_KEY_TOTAL_SECS, &value) == ESP_OK) {
        s_state.total_fill_seconds = value;
    }
    nvs_close(handle);
}

static void save_statistics(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WF_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not open NVS to save statistics (%s)", esp_err_to_name(err));
        return;
    }

    nvs_set_u32(handle, WF_NVS_KEY_FILL_COUNT, s_state.fill_count);
    nvs_set_u32(handle, WF_NVS_KEY_TOTAL_SECS, s_state.total_fill_seconds);
    err = nvs_commit(handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not commit statistics to NVS (%s)", esp_err_to_name(err));
    }
    nvs_close(handle);
}

static void reset_statistics(void)
{
    s_state.fill_count = 0;
    s_state.total_fill_seconds = 0;
    s_state.last_fill_seconds = 0;
    s_state.last_fill_result = FILL_RESULT_NONE;
    save_statistics();
    ESP_LOGI(TAG, "Fill statistics reset");
}

/* -------------------------------------------------------------------------
 * NVS persistence for the automation enable flag
 *
 * The flag survives reboots and OTA updates. It defaults to enabled when it
 * has never been written, so existing devices keep working after the update.
 * ---------------------------------------------------------------------- */
static void load_enabled(void)
{
    s_state.enabled = true;

    nvs_handle_t handle;
    if (nvs_open(WF_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    uint8_t value = 1;
    if (nvs_get_u8(handle, WF_NVS_KEY_ENABLED, &value) == ESP_OK) {
        s_state.enabled = (value != 0);
    }
    nvs_close(handle);
}

static void save_enabled(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WF_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not open NVS to save the enable flag (%s)",
                 esp_err_to_name(err));
        return;
    }

    err = nvs_set_u8(handle, WF_NVS_KEY_ENABLED, s_state.enabled ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not save the enable flag to NVS (%s)",
                 esp_err_to_name(err));
    }
    nvs_close(handle);
}

/* -------------------------------------------------------------------------
 * Relay and float sensor
 * ---------------------------------------------------------------------- */
static void relay_enable(void)
{
    /* Set the latch first so the pin goes straight to 3.3 V when enabled. */
    gpio_set_level(RELAY_PIN, 1);
    gpio_set_direction(RELAY_PIN, GPIO_MODE_OUTPUT);
}

static void relay_disable(void)
{
#if RELAY_OFF_IS_HIGH_Z
    /* Input mode with no pull-up/pull-down -> high impedance. */
    gpio_set_direction(RELAY_PIN, GPIO_MODE_INPUT);
    gpio_set_pull_mode(RELAY_PIN, GPIO_FLOATING);
#else
    gpio_set_level(RELAY_PIN, 0);
    gpio_set_direction(RELAY_PIN, GPIO_MODE_OUTPUT);
#endif
}

static void pump_toggle(void)
{
    relay_enable();
    vTaskDelay(pdMS_TO_TICKS(CONFIG_WATER_FEEDER_RELAY_PULSE_MS));
    relay_disable();
}

static void pump_on(void)
{
    if (s_pump_on) {
        return;
    }
    pump_toggle();
    s_pump_on = true;
}

static void pump_off(void)
{
    if (!s_pump_on) {
        return;
    }
    pump_toggle();
    s_pump_on = false;
}

/* Emergency stop for a pulse/latching relay.
 *
 * The relay module flips its state on every pulse, so the firmware cannot set
 * an absolute state: it only knows the state it last commanded. This function
 * sends exactly one pulse. It is meant for the case where the pump is stuck ON
 * (for example after a missed OFF pulse) and records the pump as OFF, which is
 * the safe assumption after an emergency stop. */
static void pump_emergency_stop(void)
{
    pump_toggle();
    s_pump_on = false;
    s_state.pump_on = false;
    ESP_LOGW(TAG,
             "Emergency pump stop: relay pulsed once, pump assumed OFF");
}

/* The float switch closes to GND when the tank is full (internal pull-up). */
static bool is_full(void)
{
    return gpio_get_level(FLOATER_PIN) == 0;
}

static void init_hardware(void)
{
    /* The relay must be released before anything else. */
    relay_disable();
    s_pump_on = false;
    ESP_LOGI(TAG, "Relay initial state: DISABLED (high-Z)");

    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = GPIO_INPUT_PIN_SEL,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_ENABLE,
    };
    gpio_config(&io_conf);
}

/* -------------------------------------------------------------------------
 * State publishing
 * ---------------------------------------------------------------------- */
static const char *js_bool(bool value)
{
    return value ? "true" : "false";
}

static const char *fill_result_str(fill_result_t result)
{
    switch (result) {
    case FILL_RESULT_FILLED:
        return "filled";
    case FILL_RESULT_MAX_TIME:
        return "max_time";
    case FILL_RESULT_ALREADY_FULL:
        return "already_full";
    case FILL_RESULT_ABORTED:
        return "aborted";
    case FILL_RESULT_NONE:
    default:
        return "none";
    }
}

static const char *status_str(void)
{
    if (!s_state.enabled) {
        return "disabled";
    }
    if (s_state.filling) {
        return "filling";
    }
    if (s_state.water_full) {
        return "full";
    }
    return "low";
}

static void publish_availability(bool online)
{
    if (s_mqtt_client == NULL || !s_mqtt_connected) {
        return;
    }
    esp_mqtt_client_publish(s_mqtt_client, WF_AVAIL_TOPIC,
                            online ? "online" : "offline", 0, 1, 1);
}

static void publish_state(void)
{
    if (s_mqtt_client == NULL || !s_mqtt_connected) {
        return;
    }

    /* When automation is disabled the float sensor is not read (it may be
     * disconnected for maintenance), so the level is reported as unknown
     * instead of publishing a bogus reading. */
    const char *level = s_state.enabled
                            ? (s_state.water_full ? "full" : "low")
                            : "unknown";
    const char *full = s_state.enabled ? js_bool(s_state.water_full) : "null";

    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"level\":\"%s\",\"full\":%s,\"pump\":%s,\"status\":\"%s\","
             "\"enabled\":%s,"
             "\"last_fill_seconds\":%d,\"last_fill_result\":\"%s\","
             "\"fill_count\":%" PRIu32 ",\"total_fill_seconds\":%" PRIu32 "}",
             level,
             full,
             js_bool(s_state.pump_on),
             status_str(),
             js_bool(s_state.enabled),
             s_state.last_fill_seconds,
             fill_result_str(s_state.last_fill_result),
             s_state.fill_count,
             s_state.total_fill_seconds);

    esp_mqtt_client_publish(s_mqtt_client, WF_STATE_TOPIC, payload, 0, 1, 1);
}

/* -------------------------------------------------------------------------
 * OTA updates
 *
 * The device fetches a small JSON manifest over HTTP(S):
 *
 *   {
 *     "version": "1.1.0",
 *     "url": "https://example.com/water_feeder.bin",
 *     "release_url": "https://example.com/releases/1.1.0",
 *     "release_summary": "Short changelog"
 *   }
 *
 * The manifest URL is configured from Home Assistant (or MQTT) and stored in
 * NVS. Installing is either triggered by the HA update entity
 * (<base>/cmd/ota with payload "install") or by publishing an image URL to the
 * same topic. The image is streamed into the passive OTA slot, validated by
 * the IDF OTA layer, and then selected for the next boot.
 * ---------------------------------------------------------------------- */
#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA

static void json_escape(const char *src, char *dst, size_t dst_len)
{
    if (dst_len == 0) {
        return;
    }

    size_t out = 0;
    for (size_t i = 0; src != NULL && src[i] != '\0' && out + 1 < dst_len; i++) {
        unsigned char c = (unsigned char)src[i];

        if (c == '"' || c == '\\') {
            if (out + 2 >= dst_len) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            if (out + 2 >= dst_len) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = (c == '\n') ? 'n' : (c == '\r') ? 'r' : 't';
        } else if (c < 0x20) {
            if (out + 6 >= dst_len) {
                break;
            }
            int written = snprintf(dst + out, dst_len - out, "\\u%04x", c);
            if (written < 0 || (size_t)written >= dst_len - out) {
                break;
            }
            out += (size_t)written;
        } else {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
}

/* Minimal extractor for the flat string keys used by our manifest. It is not
 * a general JSON parser; keeping it here avoids an extra component dependency
 * for a file that is fully controlled by the firmware author. */
static bool json_get_string(const char *json, const char *key, char *out,
                            size_t out_len)
{
    if (json == NULL || key == NULL || out == NULL || out_len == 0) {
        return false;
    }

    char pattern[64];
    int pattern_len = snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    if (pattern_len < 0 || (size_t)pattern_len >= sizeof(pattern)) {
        return false;
    }

    const char *p = strstr(json, pattern);
    if (p == NULL) {
        return false;
    }
    p += (size_t)pattern_len;

    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != ':') {
        return false;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    if (*p != '"') {
        return false;
    }
    p++;

    size_t n = 0;
    while (*p != '\0' && *p != '"') {
        char c = *p++;

        if (c == '\\') {
            char escaped = *p++;
            switch (escaped) {
            case '"':
                c = '"';
                break;
            case '\\':
                c = '\\';
                break;
            case '/':
                c = '/';
                break;
            case 'n':
                c = '\n';
                break;
            case 'r':
                c = '\r';
                break;
            case 't':
                c = '\t';
                break;
            case 'u':
                /* Manifest text is ASCII; skip the four hex digits. */
                if (p[0] != '\0' && p[1] != '\0' && p[2] != '\0' && p[3] != '\0') {
                    p += 4;
                    c = '?';
                } else {
                    return false;
                }
                break;
            default:
                c = escaped;
                break;
            }
        }

        if (n + 1 >= out_len) {
            return false;
        }
        out[n++] = c;
    }

    if (*p != '"') {
        return false;
    }
    out[n] = '\0';
    return true;
}

static bool url_is_http(const char *url)
{
    return url != NULL &&
           (strncmp(url, "http://", 7) == 0 ||
            strncmp(url, "https://", 8) == 0);
}

static bool ota_trim_copy(char *dst, size_t dst_len, const char *src, int src_len)
{
    if (dst == NULL || dst_len == 0) {
        return false;
    }
    dst[0] = '\0';
    if (src == NULL || src_len <= 0) {
        return true;
    }

    size_t start = 0;
    size_t end = (size_t)src_len;
    while (start < end && isspace((unsigned char)src[start])) {
        start++;
    }
    while (end > start && isspace((unsigned char)src[end - 1])) {
        end--;
    }

    size_t len = end - start;
    if (len >= dst_len) {
        return false;
    }
    memcpy(dst, src + start, len);
    dst[len] = '\0';
    return true;
}

static bool ota_get_manifest_url(char *dst, size_t dst_len)
{
    bool found = false;
    if (s_ota_mutex != NULL &&
        xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_ota_manifest_url[0] != '\0') {
            snprintf(dst, dst_len, "%s", s_ota_manifest_url);
            found = true;
        }
        xSemaphoreGive(s_ota_mutex);
    }
    if (!found) {
        dst[0] = '\0';
    }
    return found;
}

static bool ota_get_image_url(char *dst, size_t dst_len)
{
    bool found = false;
    if (s_ota_mutex != NULL &&
        xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
        if (s_ota_image_url[0] != '\0') {
            snprintf(dst, dst_len, "%s", s_ota_image_url);
            found = true;
        }
        xSemaphoreGive(s_ota_mutex);
    }
    if (!found) {
        dst[0] = '\0';
    }
    return found;
}

static void save_ota_config(const char *manifest_url)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(WF_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not open NVS to save OTA URL (%s)",
                 esp_err_to_name(err));
        return;
    }

    if (manifest_url[0] != '\0') {
        err = nvs_set_str(handle, WF_NVS_KEY_OTA_MANIFEST, manifest_url);
    } else {
        err = nvs_erase_key(handle, WF_NVS_KEY_OTA_MANIFEST);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not save OTA URL to NVS (%s)",
                 esp_err_to_name(err));
    }
    nvs_close(handle);
}

static void load_ota_config(void)
{
    s_ota_manifest_url[0] = '\0';

    nvs_handle_t handle;
    if (nvs_open(WF_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    size_t len = sizeof(s_ota_manifest_url);
    if (nvs_get_str(handle, WF_NVS_KEY_OTA_MANIFEST, s_ota_manifest_url,
                    &len) != ESP_OK) {
        s_ota_manifest_url[0] = '\0';
    }
    nvs_close(handle);
}

static void publish_ota_status(const char *status)
{
    ESP_LOGI(TAG, "OTA: %s", status);
    if (s_mqtt_client != NULL && s_mqtt_connected) {
        esp_mqtt_client_publish(s_mqtt_client, WF_OTA_STATUS_TOPIC, status, 0,
                                1, 1);
    }
}

static void publish_ota_config(void)
{
    char manifest_url[WF_OTA_URL_MAX];
    ota_get_manifest_url(manifest_url, sizeof(manifest_url));

    if (s_mqtt_client != NULL && s_mqtt_connected) {
        esp_mqtt_client_publish(s_mqtt_client, WF_OTA_MANIFEST_TOPIC,
                                manifest_url, 0, 1, 1);
    }
}

static void publish_ota_state(void)
{
    if (s_mqtt_client == NULL || !s_mqtt_connected) {
        return;
    }

    char latest_version[WF_OTA_VERSION_MAX] = {0};
    char release_url[WF_OTA_TEXT_MAX] = {0};
    char release_summary[WF_OTA_TEXT_MAX] = {0};

    if (s_ota_mutex != NULL &&
        xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
        snprintf(latest_version, sizeof(latest_version), "%s",
                 s_ota_latest_version);
        snprintf(release_url, sizeof(release_url), "%s", s_ota_release_url);
        snprintf(release_summary, sizeof(release_summary), "%s",
                 s_ota_release_summary);
        xSemaphoreGive(s_ota_mutex);
    }

    const char *installed = esp_app_get_description()->version;
    if (latest_version[0] == '\0') {
        snprintf(latest_version, sizeof(latest_version), "%s", installed);
    }

    char installed_esc[WF_OTA_VERSION_MAX * 2];
    char latest_esc[WF_OTA_VERSION_MAX * 2];
    char release_url_esc[WF_OTA_TEXT_MAX * 2];
    char summary_esc[WF_OTA_TEXT_MAX * 2];
    json_escape(installed, installed_esc, sizeof(installed_esc));
    json_escape(latest_version, latest_esc, sizeof(latest_esc));
    json_escape(release_url, release_url_esc, sizeof(release_url_esc));
    json_escape(release_summary, summary_esc, sizeof(summary_esc));

    char percent[16];
    if (s_ota_progress_percent >= 0) {
        snprintf(percent, sizeof(percent), "%d", s_ota_progress_percent);
    } else {
        snprintf(percent, sizeof(percent), "null");
    }

    /* Build the JSON directly in one buffer. This runs on the MQTT task, so
     * avoid extra full-size stack buffers. */
    char payload[1600];
    int written = snprintf(payload, sizeof(payload),
                           "{\"installed_version\":\"%s\","
                           "\"latest_version\":\"%s\","
                           "\"title\":\"Water Feeder firmware\",",
                           installed_esc, latest_esc);
    size_t used = (written > 0) ? (size_t)written : 0;
    if (used >= sizeof(payload)) {
        used = sizeof(payload) - 1;
    }

    if (release_url_esc[0] != '\0') {
        written = snprintf(payload + used, sizeof(payload) - used,
                           "\"release_url\":\"%s\",", release_url_esc);
        if (written < 0 || (size_t)written >= sizeof(payload) - used) {
            payload[used] = '\0';
        } else {
            used += (size_t)written;
        }
    }

    if (summary_esc[0] != '\0' && used < sizeof(payload)) {
        written = snprintf(payload + used, sizeof(payload) - used,
                           "\"release_summary\":\"%s\",", summary_esc);
        if (written < 0 || (size_t)written >= sizeof(payload) - used) {
            payload[used] = '\0';
        } else {
            used += (size_t)written;
        }
    }

    snprintf(payload + used, sizeof(payload) - used,
             "\"in_progress\":%s,\"update_percentage\":%s}",
             js_bool(s_ota_in_progress), percent);

    esp_mqtt_client_publish(s_mqtt_client, WF_OTA_STATE_TOPIC, payload, 0, 1, 1);
}

static void ota_set_manifest_url(const char *data, int data_len)
{
    char manifest_url[WF_OTA_URL_MAX];
    if (!ota_trim_copy(manifest_url, sizeof(manifest_url), data, data_len)) {
        publish_ota_status("manifest_url_too_long");
        return;
    }
    if (manifest_url[0] != '\0' && !url_is_http(manifest_url)) {
        publish_ota_status("manifest_url_invalid");
        return;
    }

    if (s_ota_mutex != NULL &&
        xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
        snprintf(s_ota_manifest_url, sizeof(s_ota_manifest_url), "%s",
                 manifest_url);
        /* The old manifest's image/version no longer applies. */
        s_ota_image_url[0] = '\0';
        s_ota_latest_version[0] = '\0';
        s_ota_release_url[0] = '\0';
        s_ota_release_summary[0] = '\0';
        xSemaphoreGive(s_ota_mutex);
    }

    save_ota_config(manifest_url);
    publish_ota_config();
    publish_ota_state();

    if (manifest_url[0] != '\0') {
        xEventGroupSetBits(s_ota_events, WF_OTA_CHECK_BIT);
    } else {
        publish_ota_status("idle");
    }
}

static void ota_request_install(const char *data, int data_len)
{
    char image_url[WF_OTA_URL_MAX];
    if (!ota_trim_copy(image_url, sizeof(image_url), data, data_len)) {
        publish_ota_status("image_url_too_long");
        return;
    }

    if (image_url[0] != '\0' && strcmp(image_url, "install") != 0) {
        if (!url_is_http(image_url)) {
            publish_ota_status("image_url_invalid");
            return;
        }
        if (s_ota_mutex != NULL &&
            xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
            snprintf(s_ota_image_url, sizeof(s_ota_image_url), "%s",
                     image_url);
            xSemaphoreGive(s_ota_mutex);
        }
    } else if (!ota_get_image_url(image_url, sizeof(image_url))) {
        publish_ota_status("no_image_url");
        return;
    }

    ESP_LOGI(TAG, "OTA install queued for %s", image_url);
    publish_ota_status("queued");
    xEventGroupSetBits(s_ota_events, WF_OTA_INSTALL_BIT);
}

static esp_err_t ota_fetch_manifest(void)
{
    char manifest_url[WF_OTA_URL_MAX];
    if (!ota_get_manifest_url(manifest_url, sizeof(manifest_url))) {
        publish_ota_status("no_manifest_url");
        return ESP_ERR_INVALID_STATE;
    }
    if (strncmp(manifest_url, "http://", 7) == 0) {
        ESP_LOGW(TAG, "OTA: manifest uses plain HTTP (use HTTPS in production)");
    }

    publish_ota_status("checking");

    esp_http_client_config_t http_config = {
        .url = manifest_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 15000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .user_agent = "water_feeder/" WF_SW_VERSION,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_config);
    if (client == NULL) {
        publish_ota_status("manifest_failed: no memory");
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA manifest open failed: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        publish_ota_status("manifest_failed: connect");
        return err;
    }

    int64_t content_length = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    if (status_code != 200) {
        ESP_LOGE(TAG, "OTA manifest HTTP status %d", status_code);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        char status[48];
        snprintf(status, sizeof(status), "manifest_failed: HTTP %d",
                 status_code);
        publish_ota_status(status);
        return ESP_FAIL;
    }

    char body[2048];
    if (content_length >= (int64_t)sizeof(body)) {
        ESP_LOGE(TAG, "OTA manifest too large (%lld bytes)",
                 (long long)content_length);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        publish_ota_status("manifest_failed: too large");
        return ESP_ERR_INVALID_SIZE;
    }

    int total = 0;
    while (total < (int)sizeof(body) - 1) {
        int read = esp_http_client_read(client, body + total,
                                        (int)sizeof(body) - 1 - total);
        if (read < 0) {
            err = ESP_FAIL;
            break;
        }
        if (read == 0) {
            break;
        }
        total += read;
    }
    body[total] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        publish_ota_status("manifest_failed: read");
        return err;
    }
    if (content_length > 0 && total < (int)content_length) {
        publish_ota_status("manifest_failed: truncated");
        return ESP_ERR_INVALID_SIZE;
    }

    char version[WF_OTA_VERSION_MAX] = {0};
    char image_url[WF_OTA_URL_MAX] = {0};
    char release_url[WF_OTA_TEXT_MAX] = {0};
    char release_summary[WF_OTA_TEXT_MAX] = {0};

    if (!json_get_string(body, "version", version, sizeof(version)) ||
        version[0] == '\0') {
        publish_ota_status("manifest_failed: version");
        return ESP_ERR_INVALID_ARG;
    }
    if (!json_get_string(body, "url", image_url, sizeof(image_url)) ||
        !url_is_http(image_url)) {
        publish_ota_status("manifest_failed: url");
        return ESP_ERR_INVALID_ARG;
    }
    if (!json_get_string(body, "release_url", release_url,
                         sizeof(release_url))) {
        release_url[0] = '\0';
    }
    if (!json_get_string(body, "release_summary", release_summary,
                         sizeof(release_summary))) {
        release_summary[0] = '\0';
    }

    if (s_ota_mutex != NULL &&
        xSemaphoreTake(s_ota_mutex, portMAX_DELAY) == pdTRUE) {
        snprintf(s_ota_latest_version, sizeof(s_ota_latest_version), "%s",
                 version);
        snprintf(s_ota_image_url, sizeof(s_ota_image_url), "%s", image_url);
        snprintf(s_ota_release_url, sizeof(s_ota_release_url), "%s",
                 release_url);
        snprintf(s_ota_release_summary, sizeof(s_ota_release_summary), "%s",
                 release_summary);
        xSemaphoreGive(s_ota_mutex);
    }

    const char *installed = esp_app_get_description()->version;
    if (strcmp(version, installed) == 0) {
        publish_ota_status("up_to_date");
    } else {
        char status[96];
        snprintf(status, sizeof(status), "update_available: %s", version);
        publish_ota_status(status);
    }
    publish_ota_state();

    ESP_LOGI(TAG, "OTA manifest OK: version %s -> %s", installed, image_url);
    return ESP_OK;
}

static void ota_perform(const char *image_url)
{
    if (image_url == NULL || image_url[0] == '\0') {
        publish_ota_status("no_image_url");
        return;
    }
    if (s_ota_in_progress) {
        publish_ota_status("busy");
        return;
    }

    s_ota_in_progress = true;
    s_ota_progress_percent = 0;

    if (s_state.filling) {
        s_ota_in_progress = false;
        s_ota_progress_percent = -1;
        publish_ota_status("busy: filling");
        return;
    }

    if (strncmp(image_url, "http://", 7) == 0) {
        ESP_LOGW(TAG, "OTA: image uses plain HTTP (use HTTPS in production)");
    }

    ESP_LOGI(TAG, "OTA: downloading %s", image_url);
    publish_ota_status("downloading");
    publish_ota_state();

    esp_http_client_config_t http_config = {
        .url = image_url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = 30000,
        .buffer_size = 4096,
        .buffer_size_tx = 1024,
        .keep_alive_enable = true,
        .user_agent = "water_feeder/" WF_SW_VERSION,
    };
    esp_https_ota_config_t ota_config = {
        .http_config = &http_config,
        .bulk_flash_erase = false,
    };

    esp_https_ota_handle_t handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_config, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA begin failed: %s", esp_err_to_name(err));
        goto fail;
    }

    esp_app_desc_t new_app;
    if (esp_https_ota_get_img_desc(handle, &new_app) == ESP_OK) {
        ESP_LOGI(TAG, "OTA: image version %s", new_app.version);
        if (strcmp(new_app.version, esp_app_get_description()->version) == 0) {
            ESP_LOGW(TAG, "OTA: image has the same version as the running app");
        }
    }

    for (;;) {
        err = esp_https_ota_perform(handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }

        int total = esp_https_ota_get_image_size(handle);
        int written = esp_https_ota_get_image_len_read(handle);
        if (total > 0 && written >= 0) {
            int percent = (int)(((int64_t)written * 100) / total);
            if (percent > 99) {
                percent = 99;
            }
            if (percent != s_ota_progress_percent &&
                (s_ota_progress_percent < 0 ||
                 percent / 5 != s_ota_progress_percent / 5)) {
                s_ota_progress_percent = percent;
                publish_ota_state();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    if (err == ESP_OK && esp_https_ota_is_complete_data_received(handle)) {
        err = esp_https_ota_finish(handle);
        handle = NULL;
        if (err == ESP_OK) {
            s_ota_progress_percent = 100;
            publish_ota_state();
            publish_ota_status("success_rebooting");
            ESP_LOGI(TAG, "OTA complete, rebooting into the new image");
            vTaskDelay(pdMS_TO_TICKS(1000));
            publish_availability(false);
            vTaskDelay(pdMS_TO_TICKS(500));
            esp_restart();
        }
    } else {
        if (err == ESP_OK) {
            err = ESP_FAIL;
        }
    }

fail:
    if (handle != NULL) {
        esp_https_ota_abort(handle);
        handle = NULL;
    }
    s_ota_in_progress = false;
    s_ota_progress_percent = -1;

    char status[96];
    snprintf(status, sizeof(status), "failed: %s", esp_err_to_name(err));
    publish_ota_status(status);
    publish_ota_state();
}

static void ota_task(void *pvParameters)
{
    (void)pvParameters;

    const TickType_t check_interval = pdMS_TO_TICKS(
        (uint32_t)CONFIG_WATER_FEEDER_OTA_CHECK_INTERVAL_HOURS * 3600U * 1000U);

    for (;;) {
        EventBits_t bits = xEventGroupWaitBits(s_ota_events, WF_OTA_ALL_BITS,
                                               pdTRUE, pdFALSE, check_interval);

        if (bits == 0) {
            char manifest_url[WF_OTA_URL_MAX];
            if (s_mqtt_connected &&
                ota_get_manifest_url(manifest_url, sizeof(manifest_url))) {
                ota_fetch_manifest();
            }
            continue;
        }

        if (bits & WF_OTA_CHECK_BIT) {
            if (s_mqtt_connected) {
                ota_fetch_manifest();
            } else {
                ESP_LOGW(TAG, "OTA check skipped: MQTT is offline");
            }
        }

        if (bits & WF_OTA_INSTALL_BIT) {
            char image_url[WF_OTA_URL_MAX];
            if (ota_get_image_url(image_url, sizeof(image_url))) {
                ota_perform(image_url);
            } else {
                publish_ota_status("no_image_url");
            }
        }
    }
}

/* If rollback is configured for application-controlled confirmation, confirm
 * the running image here. With the default automatic confirmation this is a
 * no-op. */
static void ota_confirm_running_app(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    esp_ota_img_states_t state;
    if (running != NULL &&
        esp_ota_get_state_partition(running, &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "OTA image pending verification; marking it valid");
        esp_ota_mark_app_valid_cancel_rollback();
    }
}

#endif /* CONFIG_WATER_FEEDER_ENABLE_OTA */

/* -------------------------------------------------------------------------
 * Feeder logic
 * ---------------------------------------------------------------------- */
static void refresh_state(void)
{
    s_state.pump_on = s_pump_on;

    if (!s_state.enabled) {
        /* Do not touch a sensor that may be disconnected for maintenance. */
        ESP_LOGI(TAG, "Automation disabled: float sensor read skipped");
        publish_state();
        return;
    }

    s_state.water_full = is_full();
    ESP_LOGI(TAG, "Water state: %s", s_state.water_full ? "FULL" : "LOW");
    publish_state();
}

static void do_fill(const char *reason)
{
    if (!s_state.enabled) {
        ESP_LOGW(TAG, "%s fill refused: automation is disabled", reason);
        publish_state();
        return;
    }

#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
    if (s_ota_in_progress) {
        ESP_LOGW(TAG, "%s fill ignored: OTA update in progress", reason);
        publish_state();
        return;
    }
#endif

    s_state.water_full = is_full();

    if (s_state.water_full) {
        s_state.last_fill_seconds = 0;
        s_state.last_fill_result = FILL_RESULT_ALREADY_FULL;
        ESP_LOGI(TAG, "%s fill skipped: tank is already full", reason);
        publish_state();
        return;
    }

    ESP_LOGI(TAG, "Starting %s fill (max %d s)", reason,
             CONFIG_WATER_FEEDER_MAX_FILL_SECONDS);

    s_fill_abort = false;
    s_state.filling = true;
    s_state.pump_on = true;
    pump_on();
    publish_state();

    int seconds = 0;
    while (!is_full() && seconds < CONFIG_WATER_FEEDER_MAX_FILL_SECONDS) {
        vTaskDelay(fill_time_tick);
        if (s_fill_abort) {
            break;
        }
        seconds++;
        s_state.water_full = is_full();
        ESP_LOGI(TAG, "Filling water %ds (%s)", seconds,
                 s_state.water_full ? "full" : "low");
        publish_state();
    }

    bool aborted = s_fill_abort;
    s_fill_abort = false;

    pump_off();
    s_state.water_full = is_full();
    s_state.filling = false;
    s_state.pump_on = false;
    s_state.last_fill_seconds = seconds;
    s_state.last_fill_result =
        aborted ? FILL_RESULT_ABORTED
                : (s_state.water_full ? FILL_RESULT_FILLED
                                      : FILL_RESULT_MAX_TIME);
    s_state.fill_count++;
    s_state.total_fill_seconds += (uint32_t)seconds;
    save_statistics();

    if (aborted) {
        /* The emergency button or the disable command already stopped the
         * pump; consume the pending toggle so it cannot flip the relay back
         * on. */
        xEventGroupClearBits(s_events, WF_CMD_PUMP_TOGGLE_BIT);
        ESP_LOGW(TAG, "%s fill aborted after %ds by user command", reason,
                 seconds);
    } else {
        ESP_LOGI(TAG, "%s fill finished after %ds, tank is %s", reason, seconds,
                 s_state.water_full ? "full" : "still low");
    }
    publish_state();
}

static void set_automation_enabled(bool enabled)
{
    if (s_state.enabled == enabled) {
        publish_state();
        return;
    }

    s_state.enabled = enabled;
    save_enabled();

    if (!enabled) {
        /* A fill cannot be active here (the feeder task is handling this
         * command), but cover a pump that is believed to be running. */
        if (s_pump_on) {
            pump_off();
        }
        s_state.pump_on = false;
        ESP_LOGW(TAG,
                 "Automation DISABLED by user: sensor checks and fills stopped "
                 "until re-enabled (persisted in NVS)");
        publish_state();
        return;
    }

    ESP_LOGI(TAG, "Automation ENABLED by user: resuming normal operation");
    publish_state();

    /* Run a normal check immediately instead of waiting for the next wakeup. */
    refresh_state();
    if (!s_state.water_full) {
        do_fill("re-enabled");
    }
}

/* -------------------------------------------------------------------------
 * Wi-Fi station (credentials are compiled from .env)
 * ---------------------------------------------------------------------- */
#ifdef CONFIG_WATER_FEEDER_ENABLE_WIFI_MQTT

#define WF_WIFI_CONNECTED_BIT   BIT0
#define WF_WIFI_CONNECT_TIMEOUT pdMS_TO_TICKS(30000)

static EventGroupHandle_t s_wifi_events;

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT &&
               event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disconnected = event_data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason %d), reconnecting",
                 disconnected->reason);
        xEventGroupClearBits(s_wifi_events, WF_WIFI_CONNECTED_BIT);
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = event_data;
        ESP_LOGI(TAG, "Wi-Fi connected, got IP " IPSTR,
                 IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(s_wifi_events, WF_WIFI_CONNECTED_BIT);
    }
}

static void wifi_init_sta(void)
{
    s_wifi_events = xEventGroupCreate();
    configASSERT(s_wifi_events != NULL);

    esp_netif_t *netif = esp_netif_create_default_wifi_sta();
    configASSERT(netif != NULL);

    wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_cfg));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {0};
    snprintf((char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s",
             WIFI_SSID);
    snprintf((char *)wifi_config.sta.password,
             sizeof(wifi_config.sta.password), "%s", WIFI_PASSWORD);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WF_WIFI_CONNECTED_BIT,
                                           pdFALSE, pdFALSE,
                                           WF_WIFI_CONNECT_TIMEOUT);
    if (bits & WF_WIFI_CONNECTED_BIT) {
        ESP_LOGI(TAG, "Wi-Fi ready (SSID: %s)", WIFI_SSID);
    } else {
        ESP_LOGW(TAG,
                 "Wi-Fi not connected yet (SSID: %s); MQTT will keep retrying",
                 WIFI_SSID);
    }
}

#endif /* CONFIG_WATER_FEEDER_ENABLE_WIFI_MQTT */

/* -------------------------------------------------------------------------
 * MQTT command handling and Home Assistant discovery
 * ---------------------------------------------------------------------- */
#ifdef CONFIG_WATER_FEEDER_ENABLE_WIFI_MQTT

static bool topic_is(const char *topic, int topic_len, const char *expected)
{
    size_t expected_len = strlen(expected);
    return (size_t)topic_len == expected_len &&
           strncmp(topic, expected, expected_len) == 0;
}

static bool payload_is_off(const char *data, int data_len)
{
    if (data == NULL || data_len <= 0) {
        return true; /* empty payload = turn off */
    }

    char value[12];
    size_t start = 0;
    size_t end = (size_t)data_len;
    while (start < end && isspace((unsigned char)data[start])) {
        start++;
    }
    while (end > start && isspace((unsigned char)data[end - 1])) {
        end--;
    }

    size_t len = end - start;
    if (len == 0 || len >= sizeof(value)) {
        return true;
    }
    for (size_t i = 0; i < len; i++) {
        value[i] = (char)toupper((unsigned char)data[start + i]);
    }
    value[len] = '\0';

    return strcmp(value, "OFF") == 0 || strcmp(value, "0") == 0 ||
           strcmp(value, "FALSE") == 0 || strcmp(value, "DISABLE") == 0 ||
           strcmp(value, "DISABLED") == 0;
}

static void handle_command(const char *topic, int topic_len, const char *data,
                           int data_len)
{
    EventBits_t bit = 0;
    const char *action = NULL;

    if (topic_is(topic, topic_len, WF_CMD_PREFIX "fill")) {
        bit = WF_CMD_FILL_BIT;
        action = "fill";
    } else if (topic_is(topic, topic_len, WF_CMD_PREFIX "refresh")) {
        bit = WF_CMD_REFRESH_BIT;
        action = "refresh";
    } else if (topic_is(topic, topic_len, WF_CMD_PREFIX "reset")) {
        bit = WF_CMD_RESET_BIT;
        action = "reset";
    } else if (topic_is(topic, topic_len, WF_CMD_PREFIX "restart")) {
        bit = WF_CMD_RESTART_BIT;
        action = "restart";
    } else if (topic_is(topic, topic_len, WF_CMD_PUMP_TOGGLE_TOPIC)) {
        /* Interrupt a running fill right away; the feeder task will see the
         * abort within a second. */
        ESP_LOGW(TAG, "MQTT command 'pump_toggle' (emergency)");
        s_fill_abort = true;
        bit = WF_CMD_PUMP_TOGGLE_BIT;
        action = "pump_toggle";
    } else if (topic_is(topic, topic_len, WF_CMD_ENABLED_TOPIC)) {
        bool off = payload_is_off(data, data_len);
        ESP_LOGI(TAG, "MQTT command 'enabled' (payload: %.*s)", data_len,
                 data != NULL ? data : "");
        if (off) {
            bit = WF_CMD_DISABLE_BIT;
            action = "disable";
            s_fill_abort = true;
        } else {
            bit = WF_CMD_ENABLE_BIT;
            action = "enable";
        }
    }

#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
    if (topic_is(topic, topic_len, WF_OTA_MANIFEST_CMD)) {
        ESP_LOGI(TAG, "MQTT command 'ota_manifest' (payload: %.*s)", data_len,
                 data != NULL ? data : "");
        ota_set_manifest_url(data, data_len);
        return;
    }
    if (topic_is(topic, topic_len, WF_OTA_CHECK_CMD)) {
        ESP_LOGI(TAG, "MQTT command 'ota_check'");
        xEventGroupSetBits(s_ota_events, WF_OTA_CHECK_BIT);
        return;
    }
    if (topic_is(topic, topic_len, WF_OTA_CMD)) {
        ESP_LOGI(TAG, "MQTT command 'ota' (payload: %.*s)", data_len,
                 data != NULL ? data : "");
        ota_request_install(data, data_len);
        return;
    }
#endif /* CONFIG_WATER_FEEDER_ENABLE_OTA */

    if (bit == 0) {
        ESP_LOGW(TAG, "Unknown MQTT command topic: %.*s", topic_len, topic);
        return;
    }

    if (data == NULL) {
        data_len = 0;
    }
    ESP_LOGI(TAG, "MQTT command '%s' (payload: %.*s)", action, data_len,
             data != NULL ? data : "");
    xEventGroupSetBits(s_events, bit);
}

static void publish_discovery_config(const char *component, const char *object_id,
                                     const char *payload)
{
    char topic[160];
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", WF_DISCOVERY_PREFIX,
             component, WF_BASE_TOPIC, object_id);

    int msg_id = esp_mqtt_client_publish(s_mqtt_client, topic, payload, 0, 1, 1);
    if (msg_id < 0) {
        ESP_LOGW(TAG, "Failed to publish discovery config: %s", topic);
    }
}

static void publish_discovery(void)
{
    char payload[1024];

    /* Water level (full / low) */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Water level\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_water_level\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_water_level\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.level }}\","
             "\"icon\":\"mdi:water-percent\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "water_level", payload);

    /* Tank full binary sensor */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Tank full\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_tank_full\","
             "\"default_entity_id\":\"binary_sensor." WF_BASE_TOPIC "_tank_full\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ 'ON' if value_json.full == true else "
             "('OFF' if value_json.full == false else 'unknown') }}\","
             "\"icon\":\"mdi:water-check\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("binary_sensor", "tank_full", payload);

    /* Pump running binary sensor */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Pump running\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_pump_running\","
             "\"default_entity_id\":\"binary_sensor." WF_BASE_TOPIC "_pump_running\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ 'ON' if value_json.pump else 'OFF' }}\","
             "\"device_class\":\"running\","
             "\"icon\":\"mdi:pump\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("binary_sensor", "pump_running", payload);

    /* Current status */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Status\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_status\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_status\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.status }}\","
             "\"icon\":\"mdi:state-machine\","
             "\"entity_category\":\"diagnostic\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "status", payload);

    /* Duration of the last fill */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Last fill duration\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_last_fill_duration\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_last_fill_duration\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.last_fill_seconds }}\","
             "\"unit_of_measurement\":\"s\","
             "\"device_class\":\"duration\","
             "\"state_class\":\"measurement\","
             "\"icon\":\"mdi:timer-outline\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "last_fill_duration", payload);

    /* Result of the last fill */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Last fill result\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_last_fill_result\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_last_fill_result\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.last_fill_result }}\","
             "\"icon\":\"mdi:history\","
             "\"entity_category\":\"diagnostic\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "last_fill_result", payload);

    /* Number of fills (persisted) */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Fill count\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_fill_count\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_fill_count\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.fill_count }}\","
             "\"state_class\":\"total_increasing\","
             "\"icon\":\"mdi:counter\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "fill_count", payload);

    /* Total pump run time (persisted) */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Total fill time\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_total_fill_time\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_total_fill_time\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ value_json.total_fill_seconds }}\","
             "\"unit_of_measurement\":\"s\","
             "\"device_class\":\"duration\","
             "\"state_class\":\"total_increasing\","
             "\"icon\":\"mdi:timer-sand\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "total_fill_time", payload);

    /* Button: manual fill */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Manual fill\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_manual_fill\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC "_manual_fill\","
             "\"command_topic\":\"" WF_CMD_PREFIX "fill\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:water-plus\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "manual_fill", payload);

    /* Button: refresh state without filling */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Refresh state\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_refresh_state\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC "_refresh_state\","
             "\"command_topic\":\"" WF_CMD_PREFIX "refresh\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:refresh\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "refresh_state", payload);

    /* Button: reset fill statistics */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Reset statistics\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_reset_statistics\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC "_reset_statistics\","
             "\"command_topic\":\"" WF_CMD_PREFIX "reset\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:counter\","
             "\"entity_category\":\"config\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "reset_statistics", payload);

    /* Button: restart the ESP32 */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Restart\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_restart\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC "_restart\","
             "\"command_topic\":\"" WF_CMD_PREFIX "restart\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:restart\","
             "\"entity_category\":\"config\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "restart", payload);

    /* Button: emergency pump stop.
     *
     * The relay is a pulse/latching module, so this sends exactly one relay
     * pulse. It is intended for a pump that is stuck ON; the firmware records
     * the pump as OFF afterwards. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Emergency pump stop\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_emergency_pump_stop\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC
             "_emergency_pump_stop\","
             "\"command_topic\":\"" WF_CMD_PUMP_TOGGLE_TOPIC "\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:water-pump-off\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "emergency_pump_stop", payload);

    /* Switch: enable/disable automation. The flag is persisted, so the device
     * stays idle after a reboot until it is switched back on. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Automation\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_automation\","
             "\"default_entity_id\":\"switch." WF_BASE_TOPIC "_automation\","
             "\"state_topic\":\"" WF_STATE_TOPIC "\","
             "\"value_template\":\"{{ 'ON' if value_json.enabled else 'OFF' }}\","
             "\"command_topic\":\"" WF_CMD_ENABLED_TOPIC "\","
             "\"payload_on\":\"ON\","
             "\"payload_off\":\"OFF\","
             "\"state_on\":\"ON\","
             "\"state_off\":\"OFF\","
             "\"icon\":\"mdi:power\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("switch", "automation", payload);

#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
    /* Update entity: shows installed/latest version and starts the install. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Firmware\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_firmware_update\","
             "\"default_entity_id\":\"update." WF_BASE_TOPIC "_firmware\","
             "\"state_topic\":\"" WF_OTA_STATE_TOPIC "\","
             "\"device_class\":\"firmware\","
             "\"command_topic\":\"" WF_OTA_CMD "\","
             "\"payload_install\":\"install\","
             "\"title\":\"Water Feeder firmware\","
             "\"icon\":\"mdi:package-up\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("update", "firmware", payload);

    /* Text entity: where the JSON manifest lives. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"OTA manifest URL\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_ota_manifest_url\","
             "\"default_entity_id\":\"text." WF_BASE_TOPIC "_ota_manifest_url\","
             "\"command_topic\":\"" WF_OTA_MANIFEST_CMD "\","
             "\"state_topic\":\"" WF_OTA_MANIFEST_TOPIC "\","
             "\"max\":512,"
             "\"icon\":\"mdi:link-variant\","
             "\"entity_category\":\"config\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("text", "ota_manifest_url", payload);

    /* Button: refresh the manifest now. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"Check for update\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_ota_check\","
             "\"default_entity_id\":\"button." WF_BASE_TOPIC "_ota_check\","
             "\"command_topic\":\"" WF_OTA_CHECK_CMD "\","
             "\"payload_press\":\"PRESS\","
             "\"icon\":\"mdi:cloud-refresh\","
             "\"entity_category\":\"config\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("button", "ota_check", payload);

    /* Diagnostic sensor: human-readable OTA state. */
    snprintf(payload, sizeof(payload),
             "{\"name\":\"OTA status\","
             "\"unique_id\":\"" WF_BASE_TOPIC "_ota_status\","
             "\"default_entity_id\":\"sensor." WF_BASE_TOPIC "_ota_status\","
             "\"state_topic\":\"" WF_OTA_STATUS_TOPIC "\","
             "\"icon\":\"mdi:cloud-download\","
             "\"entity_category\":\"diagnostic\","
             WF_AVAILABILITY_JSON
             WF_ORIGIN_JSON
             "\"device\":" WF_DEVICE_JSON "}");
    publish_discovery_config("sensor", "ota_status", payload);
#endif /* CONFIG_WATER_FEEDER_ENABLE_OTA */

    ESP_LOGI(TAG, "Home Assistant discovery published on '%s'", WF_DISCOVERY_PREFIX);
}

static void mqtt_event_handler(void *handler_args, esp_event_base_t base,
                               int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT connected");
        s_mqtt_connected = true;
        publish_availability(true);
        publish_discovery();
        esp_mqtt_client_subscribe(event->client, WF_CMD_PREFIX "#", 1);
#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
        publish_ota_config();
        publish_ota_state();
        publish_ota_status(s_ota_in_progress ? "downloading" : "idle");
        if (!s_ota_in_progress) {
            char manifest_url[WF_OTA_URL_MAX];
            if (ota_get_manifest_url(manifest_url, sizeof(manifest_url))) {
                xEventGroupSetBits(s_ota_events, WF_OTA_CHECK_BIT);
            }
        }
#endif
        /* Ask the feeder task to publish the current state immediately. */
        xEventGroupSetBits(s_events, WF_CMD_REFRESH_BIT);
        break;

    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTT disconnected");
        s_mqtt_connected = false;
        break;

    case MQTT_EVENT_DATA:
        handle_command(event->topic, event->topic_len, event->data,
                       event->data_len);
        break;

    case MQTT_EVENT_ERROR:
        if (event->error_handle != NULL &&
            event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            ESP_LOGE(TAG, "MQTT transport error: %s",
                     esp_err_to_name(event->error_handle->esp_tls_last_esp_err));
        }
        break;

    default:
        break;
    }
}

static void mqtt_app_start(void)
{
    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address = {
                .uri = CONFIG_WATER_FEEDER_MQTT_BROKER_URI,
            },
            .verification = {
                /* Used for mqtts://; ignored for plain mqtt://. */
                .crt_bundle_attach = esp_crt_bundle_attach,
            },
        },
        .credentials = {
            .username = (CONFIG_WATER_FEEDER_MQTT_USERNAME[0] != '\0')
                            ? CONFIG_WATER_FEEDER_MQTT_USERNAME
                            : NULL,
            .authentication = {
                .password = (CONFIG_WATER_FEEDER_MQTT_PASSWORD[0] != '\0')
                                ? CONFIG_WATER_FEEDER_MQTT_PASSWORD
                                : NULL,
            },
        },
        .session = {
            .keepalive = 30,
            .last_will = {
                .topic = WF_AVAIL_TOPIC,
                .msg = "offline",
                .qos = 1,
                .retain = 1,
            },
        },
        .task = {
            /* Discovery and the OTA state JSON are published from the MQTT
             * event handler, which runs on this task. Keep enough headroom
             * for the largest payload plus the MQTT client internals. */
            .stack_size = 12288,
        },
    };

    s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    ESP_ERROR_CHECK(s_mqtt_client != NULL ? ESP_OK : ESP_FAIL);
    ESP_ERROR_CHECK(esp_mqtt_client_register_event(
        s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL));
    ESP_ERROR_CHECK(esp_mqtt_client_start(s_mqtt_client));
}

#endif /* CONFIG_WATER_FEEDER_ENABLE_WIFI_MQTT */

/* -------------------------------------------------------------------------
 * Feeder task
 * ---------------------------------------------------------------------- */
static void water_feeder_task(void *pvParameters)
{
    (void)pvParameters;

    ESP_LOGI(TAG, "Water feeder task started (float GPIO%d, relay GPIO%d)",
             FLOATER_PIN, RELAY_PIN);

    for (;;) {
        /* Scheduled wakeup: report the level and fill if necessary. */
        if (s_state.enabled) {
            ESP_LOGI(TAG, "Wakeup: checking water level");
            refresh_state();

            if (!s_state.water_full) {
                do_fill("automatic");
            } else {
                ESP_LOGI(TAG, "Tank is full, no fill needed");
            }
        } else {
            ESP_LOGI(TAG,
                     "Wakeup skipped: automation is disabled (sensor is not read)");
            publish_state();
        }

        /* Sleep until the next scheduled check or an MQTT command arrives. */
        for (;;) {
            EventBits_t bits = xEventGroupWaitBits(
                s_events, WF_CMD_ALL_BITS, pdTRUE, pdFALSE, check_interval_ticks);

            if (bits == 0) {
                break; /* timeout -> next scheduled wakeup */
            }

            if (bits & WF_CMD_RESTART_BIT) {
                ESP_LOGW(TAG, "Restart requested over MQTT");
                if (s_pump_on) {
                    /* A latching relay keeps its state through a reboot. */
                    pump_off();
                    s_state.pump_on = false;
                }
                publish_state();
                publish_availability(false);
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
            if (bits & WF_CMD_PUMP_TOGGLE_BIT) {
                pump_emergency_stop();
                publish_state();
            }
            if (bits & WF_CMD_DISABLE_BIT) {
                set_automation_enabled(false);
            }
            if (bits & WF_CMD_ENABLE_BIT) {
                set_automation_enabled(true);
            }
            if (bits & WF_CMD_RESET_BIT) {
                reset_statistics();
                refresh_state();
            }
            if (bits & WF_CMD_FILL_BIT) {
                do_fill("manual");
            }
            if (bits & WF_CMD_REFRESH_BIT) {
                refresh_state();
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * Application entry point
 * ---------------------------------------------------------------------- */
void app_main(void)
{
    ESP_LOGI(TAG, "[APP] Startup..");
    ESP_LOGI(TAG, "[APP] Firmware version: %s", WF_SW_VERSION);
    ESP_LOGI(TAG, "[APP] Free memory: %" PRIu32 " bytes", esp_get_free_heap_size());
    ESP_LOGI(TAG, "[APP] IDF version: %s", esp_get_idf_version());

    esp_log_level_set("*", ESP_LOG_INFO);

    /* Initialize hardware first so the relay is disabled as early as possible. */
    init_hardware();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    load_statistics();
    load_enabled();
    if (!s_state.enabled) {
        ESP_LOGW(TAG,
                 "Automation is DISABLED (persisted); enable it from Home "
                 "Assistant to resume checks and fills");
    }

#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
    load_ota_config();
    ota_confirm_running_app();
#endif

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_events = xEventGroupCreate();
    configASSERT(s_events != NULL);

#ifdef CONFIG_WATER_FEEDER_ENABLE_OTA
    s_ota_events = xEventGroupCreate();
    configASSERT(s_ota_events != NULL);
    s_ota_mutex = xSemaphoreCreateMutex();
    configASSERT(s_ota_mutex != NULL);

    BaseType_t ota_created =
        xTaskCreate(ota_task, "ota", 12288, NULL, 4, NULL);
    configASSERT(ota_created == pdPASS);
#endif

    /* Start the feeder before connecting to Wi-Fi so a low tank is filled even
     * when the network or broker is unavailable. */
    BaseType_t created = xTaskCreate(water_feeder_task, "water_feeder", 6144, NULL, 5, NULL);
    configASSERT(created == pdPASS);

#ifdef CONFIG_WATER_FEEDER_ENABLE_WIFI_MQTT
    /* Wi-Fi/MQTT problems must not stop the feeder from working. */
    wifi_init_sta();
    mqtt_app_start();
#else
    ESP_LOGW(TAG,
             "Wi-Fi/MQTT disabled - sensor/relay test mode (float GPIO%d, relay GPIO%d)",
             FLOATER_PIN, RELAY_PIN);
#endif
}
