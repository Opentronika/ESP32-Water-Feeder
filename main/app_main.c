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
 *      <base>/cmd/fill     run one fill cycle now
 *      <base>/cmd/refresh  read the float and publish the current state
 *      <base>/cmd/reset    reset the persisted fill statistics
 *      <base>/cmd/restart  reboot the ESP32
 *
 * Home Assistant entities are created automatically through MQTT discovery.
 */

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

#include "esp_crt_bundle.h"
#include "mqtt_client.h"

#include "wifi_config.h" /* generated from .env by the build */

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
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

#define WF_DISCOVERY_PREFIX CONFIG_WATER_FEEDER_HA_DISCOVERY_PREFIX
#define WF_DEVICE_NAME      CONFIG_WATER_FEEDER_DEVICE_NAME
#define WF_SW_VERSION       "1.0.0"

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

#define WF_CMD_ALL_BITS                                                       \
    (WF_CMD_FILL_BIT | WF_CMD_REFRESH_BIT | WF_CMD_RESET_BIT | WF_CMD_RESTART_BIT)

static EventGroupHandle_t s_events;

/* -------------------------------------------------------------------------
 * State reported to Home Assistant
 * ---------------------------------------------------------------------- */
typedef enum {
    FILL_RESULT_NONE = 0,
    FILL_RESULT_FILLED,
    FILL_RESULT_MAX_TIME,
    FILL_RESULT_ALREADY_FULL,
} fill_result_t;

typedef struct {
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
static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static volatile bool s_mqtt_connected = false;

/* -------------------------------------------------------------------------
 * NVS persistence for the fill statistics
 * ---------------------------------------------------------------------- */
#define WF_NVS_NAMESPACE      "water_feeder"
#define WF_NVS_KEY_FILL_COUNT "fill_count"
#define WF_NVS_KEY_TOTAL_SECS "total_seconds"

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
    vTaskDelay(pdMS_TO_TICKS(50));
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
    case FILL_RESULT_NONE:
    default:
        return "none";
    }
}

static const char *status_str(void)
{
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

    char payload[512];
    snprintf(payload, sizeof(payload),
             "{\"level\":\"%s\",\"full\":%s,\"pump\":%s,\"status\":\"%s\","
             "\"last_fill_seconds\":%d,\"last_fill_result\":\"%s\","
             "\"fill_count\":%" PRIu32 ",\"total_fill_seconds\":%" PRIu32 "}",
             s_state.water_full ? "full" : "low",
             js_bool(s_state.water_full),
             js_bool(s_state.pump_on),
             status_str(),
             s_state.last_fill_seconds,
             fill_result_str(s_state.last_fill_result),
             s_state.fill_count,
             s_state.total_fill_seconds);

    esp_mqtt_client_publish(s_mqtt_client, WF_STATE_TOPIC, payload, 0, 1, 1);
}

/* -------------------------------------------------------------------------
 * Feeder logic
 * ---------------------------------------------------------------------- */
static void refresh_state(void)
{
    s_state.water_full = is_full();
    s_state.pump_on = s_pump_on;
    ESP_LOGI(TAG, "Water state: %s", s_state.water_full ? "FULL" : "LOW");
    publish_state();
}

static void do_fill(const char *reason)
{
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

    s_state.filling = true;
    s_state.pump_on = true;
    pump_on();
    publish_state();

    int seconds = 0;
    while (!is_full() && seconds < CONFIG_WATER_FEEDER_MAX_FILL_SECONDS) {
        vTaskDelay(fill_time_tick);
        seconds++;
        s_state.water_full = is_full();
        ESP_LOGI(TAG, "Filling water %ds (%s)", seconds,
                 s_state.water_full ? "full" : "low");
        publish_state();
    }

    pump_off();
    s_state.water_full = is_full();
    s_state.filling = false;
    s_state.pump_on = false;
    s_state.last_fill_seconds = seconds;
    s_state.last_fill_result =
        s_state.water_full ? FILL_RESULT_FILLED : FILL_RESULT_MAX_TIME;
    s_state.fill_count++;
    s_state.total_fill_seconds += (uint32_t)seconds;
    save_statistics();

    ESP_LOGI(TAG, "%s fill finished after %ds, tank is %s", reason, seconds,
             s_state.water_full ? "full" : "still low");
    publish_state();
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
    }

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
             "\"value_template\":\"{{ 'ON' if value_json.full else 'OFF' }}\","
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
        ESP_LOGI(TAG, "Wakeup: checking water level");
        refresh_state();

        if (!s_state.water_full) {
            do_fill("automatic");
        } else {
            ESP_LOGI(TAG, "Tank is full, no fill needed");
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
                publish_availability(false);
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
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

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_events = xEventGroupCreate();
    configASSERT(s_events != NULL);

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
