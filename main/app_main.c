#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

#include "protocol_examples_common.h"

#include "esp_crt_bundle.h"
#include "mqtt_client.h"

#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "water_feeder";
static const TickType_t time_check_tick = pdMS_TO_TICKS(1000*60*30); //30 minutes
static const TickType_t fill_time_tick = pdMS_TO_TICKS(1000); // 1 second
static const int check_seconds = 10;
static bool is_pump_on = false;

/* --- Temporary test switch ---
 * 0 = no Wi-Fi/MQTT, GPIO sensor & relay test only (serial monitor)
 * 1 = normal operation (connect Wi-Fi and start MQTT)
 */
#define ENABLE_WIFI_MQTT 0

/* --- GPIO Configuration --- */
#define FLOATER_PIN     GPIO_NUM_12
#define RELAY_PIN       GPIO_NUM_23

#define GPIO_INPUT_PIN_SEL  (1ULL << FLOATER_PIN)

/* --- Relay wiring ---
 * This relay module expects:
 *   ON  = input driven to 3.3 V
 *   OFF = input high-impedance (floating, not driven low)
 * Set to 0 if you replace it with a normal push-pull relay.
 */
#define RELAY_OFF_IS_HIGH_Z 1

/* Drive the relay input to 3.3 V (relay ON). */
static void relay_enable(void)
{
    // Set the output latch first so the pin goes straight to 3.3 V when enabled
    gpio_set_level(RELAY_PIN, 1);
    gpio_set_direction(RELAY_PIN, GPIO_MODE_OUTPUT);
}


/* Release the relay input to high impedance (relay OFF). */
static void relay_disable(void)
{
#if RELAY_OFF_IS_HIGH_Z
    // Input mode with no pull-up/pull-down -> high impedance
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
    if(is_pump_on) return;
    pump_toggle();
    is_pump_on = true;
}

static void pump_off(void)
{
    if(!is_pump_on) return;
    pump_toggle();
    is_pump_on = false;
}



static bool is_full(void){
    int switch_state = gpio_get_level(FLOATER_PIN);
    return switch_state == 0 ? true : false;
}


#if ENABLE_WIFI_MQTT
#if CONFIG_EXAMPLE_BROKER_CERTIFICATE_OVERRIDDEN
static const char cert_override_pem[] =
    "-----BEGIN CERTIFICATE-----\n"
    CONFIG_EXAMPLE_BROKER_CERTIFICATE_OVERRIDE "\n"
    "-----END CERTIFICATE----";
#endif

#if CONFIG_EXAMPLE_CERT_VALIDATE_MOSQUITTO_CA
extern const uint8_t mosquitto_org_crt_start[] asm("_binary_mosquitto_org_crt_start");
extern const uint8_t mosquitto_org_crt_end[] asm("_binary_mosquitto_org_crt_end");
#endif
#endif /* ENABLE_WIFI_MQTT */

/* --- Water Feeder Control Task --- */
static void water_feeder_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Water feeder monitoring task started (floater GPIO%d).", FLOATER_PIN);

    while (1) {
        int seconds = 0;
        while(is_full() == false && seconds < check_seconds){
            pump_on();
            ESP_LOGI(TAG, "Filling water %ds", seconds);
            vTaskDelay(fill_time_tick);
            seconds++;
        }
        pump_off(); 
        ESP_LOGI(TAG, "Stop filling");

        vTaskDelay(time_check_tick);
    }
}

static void init_hardware(void)
{
    // 1. Relay MUST be disabled (high-impedance) before anything else
    relay_disable();
    is_pump_on = false;
    ESP_LOGI(TAG, "Relay initial state: DISABLED (high-Z)");

    // 2. Configure Floater Pin as Input with Internal Pull-Up
    gpio_config_t io_conf = {
        .intr_type = GPIO_INTR_DISABLE,
        .mode = GPIO_MODE_INPUT,
        .pin_bit_mask = GPIO_INPUT_PIN_SEL,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .pull_up_en = GPIO_PULLUP_ENABLE, // Internal pull-up enabled as requested
    };
    gpio_config(&io_conf);
}

#if ENABLE_WIFI_MQTT
static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    ESP_LOGD(TAG, "Event dispatched from event loop base=%s, event_id=%" PRIi32, base, event_id);
    esp_mqtt_event_handle_t event = event_data;
    esp_mqtt_client_handle_t client = event->client;
    int msg_id;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_CONNECTED");
        msg_id = esp_mqtt_client_subscribe(client, "topic/qos0", 0);
        ESP_LOGI(TAG, "sent subscribe successful, msg_id=%d", msg_id);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "MQTT_EVENT_DISCONNECTED");
        break;
    case MQTT_EVENT_DATA:
        ESP_LOGI(TAG, "MQTT_EVENT_DATA");
        printf("TOPIC=%.*s\r\n", event->topic_len, event->topic);
        printf("DATA=%.*s\r\n", event->data_len, event->data);
        break;
    default:
        break;
    }
}

static void mqtt_app_start(void)
{
    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address.uri = CONFIG_EXAMPLE_MQTT_BROKER_URI,
#if CONFIG_EXAMPLE_BROKER_CERTIFICATE_OVERRIDDEN
            .verification.certificate = cert_override_pem,
#elif CONFIG_EXAMPLE_CERT_VALIDATE_MOSQUITTO_CA
            .verification.certificate = (const char *)mosquitto_org_crt_start,
#else
            .verification.crt_bundle_attach = esp_crt_bundle_attach,
#endif
        },
    };

    esp_mqtt_client_handle_t client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(client);
}
#endif /* ENABLE_WIFI_MQTT */

void app_main(void)
{
    ESP_LOGI(TAG, "[APP] Startup..");
    ESP_LOGI(TAG, "[APP] Free memory: %" PRIu32 " bytes", esp_get_free_heap_size());
    ESP_LOGI(TAG, "[APP] IDF version: %s", esp_get_idf_version());

    esp_log_level_set("*", ESP_LOG_INFO);

    // Initialize hardware first of all, so the relay is disabled as early as possible
    init_hardware();

    ESP_ERROR_CHECK(nvs_flash_init());
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

#if ENABLE_WIFI_MQTT
    // Connect to Wi-Fi
    ESP_ERROR_CHECK(example_connect());

    // Start MQTT client
    mqtt_app_start();
#else
    ESP_LOGW(TAG, "Wi-Fi/MQTT disabled - GPIO test mode (floater=%d, relay=%d)",
             FLOATER_PIN, RELAY_PIN);
#endif

    // Spawn the FreeRTOS task to manage the water level logic
    xTaskCreate(water_feeder_task, "water_feeder_task", 2048, NULL, 5, NULL);
}