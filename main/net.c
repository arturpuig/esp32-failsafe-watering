/*
 * SPDX-License-Identifier: MIT
 */
#include "net.h"

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mqtt_client.h"
#include "sdkconfig.h"

static const char *TAG = "net";
static esp_mqtt_client_handle_t s_mqtt;
static atomic_bool s_online;
static char s_status_topic[96];

typedef struct {
    char suffix[16];
    char payload[192];
    bool retain;
} message_t;

static QueueHandle_t s_queue;

#define TRY(x)                                                       \
    do {                                                             \
        esp_err_t err_ = (x);                                        \
        if (err_ != ESP_OK) {                                        \
            ESP_LOGE(TAG, "%s: %s", #x, esp_err_to_name(err_));      \
            return; /* no network; the controller keeps working */   \
        }                                                            \
    } while (0)

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED)) {
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "Wi-Fi connected");
    }
}

static void on_mqtt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == MQTT_EVENT_CONNECTED) {
        atomic_store(&s_online, true);
        esp_mqtt_client_enqueue(s_mqtt, s_status_topic, "online", 0, 1, 1, true);
        ESP_LOGI(TAG, "MQTT connected");
    } else if (id == MQTT_EVENT_DISCONNECTED) {
        atomic_store(&s_online, false);
    }
}

/*
 * esp_mqtt_client_enqueue() takes the client lock, which the MQTT task holds
 * while it connects or writes to the socket, for up to the network timeout
 * (10 s by default). Only this task waits for it, never the control task.
 */
static void publish_task(void *arg)
{
    message_t msg;
    char topic[128];
    for (;;) {
        xQueueReceive(s_queue, &msg, portMAX_DELAY);
        if (!atomic_load(&s_online)) {
            continue;
        }
        snprintf(topic, sizeof(topic), "%s/%s", CONFIG_WATERING_MQTT_TOPIC, msg.suffix);
        esp_mqtt_client_enqueue(s_mqtt, topic, msg.payload, 0, 1, msg.retain, true);
    }
}

void net_start(void)
{
    if (strlen(CONFIG_WATERING_WIFI_SSID) == 0) {
        ESP_LOGW(TAG, "no Wi-Fi SSID configured, running offline");
        return;
    }
    TRY(esp_netif_init());
    TRY(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    TRY(esp_wifi_init(&init));
    TRY(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL, NULL));
    TRY(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL, NULL));

    wifi_config_t sta = {0};
    strlcpy((char *)sta.sta.ssid, CONFIG_WATERING_WIFI_SSID, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, CONFIG_WATERING_WIFI_PASSWORD, sizeof(sta.sta.password));
    TRY(esp_wifi_set_mode(WIFI_MODE_STA));
    TRY(esp_wifi_set_config(WIFI_IF_STA, &sta));
    TRY(esp_wifi_start());

    if (strlen(CONFIG_WATERING_MQTT_URI) == 0) {
        return;
    }
    snprintf(s_status_topic, sizeof(s_status_topic), "%s/status", CONFIG_WATERING_MQTT_TOPIC);
    const esp_mqtt_client_config_t mqtt = {
        .broker.address.uri = CONFIG_WATERING_MQTT_URI,
        /* The broker announces "offline" if the controller disappears. */
        .session.last_will = {.topic = s_status_topic, .msg = "offline", .qos = 1, .retain = 1},
    };
    s_mqtt = esp_mqtt_client_init(&mqtt);
    if (s_mqtt == NULL) {
        ESP_LOGE(TAG, "esp_mqtt_client_init failed");
        return;
    }
    s_queue = xQueueCreate(4, sizeof(message_t));
    if (s_queue == NULL || xTaskCreate(publish_task, "publish", 3072, NULL, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "cannot start the publish task");
        return;
    }
    TRY(esp_mqtt_client_register_event(s_mqtt, ESP_EVENT_ANY_ID, on_mqtt, NULL));
    TRY(esp_mqtt_client_start(s_mqtt));
}

void net_publish(const char *suffix, const char *payload, bool retain)
{
    if (!atomic_load(&s_online)) {
        return;
    }
    message_t msg = {.retain = retain};
    strlcpy(msg.suffix, suffix, sizeof(msg.suffix));
    strlcpy(msg.payload, payload, sizeof(msg.payload));
    xQueueSend(s_queue, &msg, 0); /* queue full: drop the message */
}
