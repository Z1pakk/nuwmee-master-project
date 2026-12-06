// Dailu Button - ESP32 firmware (C, ESP-IDF v5.x)
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/param.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/event_groups.h"
#include "driver/gpio.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "esp_random.h"
#include "esp_sntp.h"
#include "esp_http_client.h"
#include "esp_http_server.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "nvs.h"

#define BUTTON_GPIO      GPIO_NUM_0
#define LED_GREEN_GPIO   GPIO_NUM_25
#define LED_RED_GPIO     GPIO_NUM_26
#define DEBOUNCE_MS      300
#define RESET_HOLD_MS    10000
#define QUEUE_LEN        16
#define MAX_BACKOFF_MS   300000
#define API_URL          "https://api.dailu.dev/integrations/devices/events"
#define AP_SSID          "Dailu-Setup"

#define WIFI_CONNECTED_BIT BIT0

static const char *TAG = "dailu";

typedef struct {
    char ssid[33];
    char pass[65];
    char key[65];
} settings_t;

typedef struct {
    char id[17];        // random hex, becomes external_id on the server
    char at[21];        // ISO 8601 UTC
} press_event_t;

static settings_t s_settings;
static QueueHandle_t s_isr_queue;    // tick count of each falling edge
static QueueHandle_t s_send_queue;   // press_event_t waiting to be sent
static EventGroupHandle_t s_wifi_events;

/* ---------- settings (NVS) ---------- */

static bool settings_load(settings_t *s)
{
    nvs_handle_t h;
    if (nvs_open("dailu", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(s->ssid);
    esp_err_t e1 = nvs_get_str(h, "ssid", s->ssid, &len);
    len = sizeof(s->pass);
    esp_err_t e2 = nvs_get_str(h, "pass", s->pass, &len);
    len = sizeof(s->key);
    esp_err_t e3 = nvs_get_str(h, "key", s->key, &len);
    nvs_close(h);
    return e1 == ESP_OK && e2 == ESP_OK && e3 == ESP_OK && s->key[0] != '\0';
}

static void settings_save(const settings_t *s)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open("dailu", NVS_READWRITE, &h));
    nvs_set_str(h, "ssid", s->ssid);
    nvs_set_str(h, "pass", s->pass);
    nvs_set_str(h, "key", s->key);
    nvs_commit(h);
    nvs_close(h);
}

static void settings_clear_and_restart(void)
{
    nvs_handle_t h;
    if (nvs_open("dailu", NVS_READWRITE, &h) == ESP_OK) {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
    esp_restart();
}

/* ---------- feedback ---------- */

static void blink(gpio_num_t pin, int times)
{
    for (int i = 0; i < times; i++) {
        gpio_set_level(pin, 1);
        vTaskDelay(pdMS_TO_TICKS(120));
        gpio_set_level(pin, 0);
        vTaskDelay(pdMS_TO_TICKS(120));
    }
}

/* ---------- provisioning: access point + HTML form ---------- */

static void url_decode(char *s)
{
    char *out = s;
    for (; *s; s++, out++) {
        if (*s == '+') {
            *out = ' ';
        } else if (*s == '%' && s[1] && s[2]) {
            char hex[3] = { s[1], s[2], 0 };
            *out = (char)strtol(hex, NULL, 16);
            s += 2;
        } else {
            *out = *s;
        }
    }
    *out = '\0';
}

static esp_err_t form_get(httpd_req_t *req)
{
    const char *html =
        "<form method='POST' action='/save'>"
        "Wi-Fi SSID <input name='ssid'><br>"
        "Password <input name='pass' type='password'><br>"
        "Device key <input name='key'><br>"
        "<button>Save</button></form>";
    return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t form_post(httpd_req_t *req)
{
    char body[256] = { 0 };
    int len = httpd_req_recv(req, body, sizeof(body) - 1);
    if (len <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
    }

    settings_t s = { 0 };
    httpd_query_key_value(body, "ssid", s.ssid, sizeof(s.ssid));
    httpd_query_key_value(body, "pass", s.pass, sizeof(s.pass));
    httpd_query_key_value(body, "key", s.key, sizeof(s.key));
    url_decode(s.ssid);
    url_decode(s.pass);
    url_decode(s.key);

    settings_save(&s);
    httpd_resp_sendstr(req, "Saved. Restarting...");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
    return ESP_OK;
}

static void run_provisioning(void)
{
    esp_wifi_stop();                 // may still be running in STA mode
    esp_wifi_deinit();
    esp_netif_create_default_wifi_ap();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    wifi_config_t ap = { .ap = { .ssid = AP_SSID, .ssid_len = strlen(AP_SSID),
                                 .max_connection = 2, .authmode = WIFI_AUTH_OPEN } };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap));
    ESP_ERROR_CHECK(esp_wifi_start());

    httpd_handle_t server = NULL;
    httpd_config_t hcfg = HTTPD_DEFAULT_CONFIG();
    ESP_ERROR_CHECK(httpd_start(&server, &hcfg));
    httpd_uri_t get = { .uri = "/", .method = HTTP_GET, .handler = form_get };
    httpd_uri_t post = { .uri = "/save", .method = HTTP_POST, .handler = form_post };
    httpd_register_uri_handler(server, &get);
    httpd_register_uri_handler(server, &post);

    ESP_LOGI(TAG, "provisioning mode, connect to %s", AP_SSID);
    for (;;) {                       // slow red blink = setup mode
        gpio_set_level(LED_RED_GPIO, 1);
        vTaskDelay(pdMS_TO_TICKS(500));
        gpio_set_level(LED_RED_GPIO, 0);
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* ---------- Wi-Fi station ---------- */

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(s_wifi_events, WIFI_CONNECTED_BIT);
        esp_wifi_connect();          // queued presses wait in sender_task meanwhile
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(s_wifi_events, WIFI_CONNECTED_BIT);
    }
}

static bool wifi_connect(void)
{
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL));

    wifi_config_t sta = { 0 };
    strlcpy((char *)sta.sta.ssid, s_settings.ssid, sizeof(sta.sta.ssid));
    strlcpy((char *)sta.sta.password, s_settings.pass, sizeof(sta.sta.password));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta));
    ESP_ERROR_CHECK(esp_wifi_start());

    EventBits_t bits = xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT,
                                           pdFALSE, pdTRUE, pdMS_TO_TICKS(45000));
    return (bits & WIFI_CONNECTED_BIT) != 0;
}

static void time_sync(void)
{
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();
    for (int i = 0; i < 20 && sntp_get_sync_status() != SNTP_SYNC_STATUS_COMPLETED; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

/* ---------- press events ---------- */

static void press_event_make(press_event_t *ev)
{
    snprintf(ev->id, sizeof(ev->id), "%08lx%08lx",
             (unsigned long)esp_random(), (unsigned long)esp_random());
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    strftime(ev->at, sizeof(ev->at), "%Y-%m-%dT%H:%M:%SZ", &utc);
}

// Returns the HTTP status, or -1 on a network/TLS error.
static int press_event_send(const press_event_t *ev)
{
    char body[96];
    snprintf(body, sizeof(body), "{\"pressId\":\"%s\",\"pressedAt\":\"%s\"}", ev->id, ev->at);

    esp_http_client_config_t cfg = {
        .url = API_URL,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 8000,
        .crt_bundle_attach = esp_crt_bundle_attach,   // verify the server certificate
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_header(client, "X-Device-Key", s_settings.key);
    esp_http_client_set_post_field(client, body, strlen(body));

    esp_err_t err = esp_http_client_perform(client);
    int status = err == ESP_OK ? esp_http_client_get_status_code(client) : -1;
    esp_http_client_cleanup(client);
    return status;
}

/* ---------- tasks ---------- */

static void IRAM_ATTR button_isr(void *arg)
{
    TickType_t now = xTaskGetTickCountFromISR();
    xQueueSendFromISR(s_isr_queue, &now, NULL);
}

// Debounces edges, detects the 10 s hold for factory reset, enqueues presses.
static void button_task(void *arg)
{
    TickType_t last_press = 0;
    TickType_t edge;
    for (;;) {
        if (xQueueReceive(s_isr_queue, &edge, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        if ((edge - last_press) < pdMS_TO_TICKS(DEBOUNCE_MS)) {
            continue;
        }
        last_press = edge;

        TickType_t held_since = xTaskGetTickCount();
        while (gpio_get_level(BUTTON_GPIO) == 0) {
            if (xTaskGetTickCount() - held_since > pdMS_TO_TICKS(RESET_HOLD_MS)) {
                blink(LED_RED_GPIO, 5);
                settings_clear_and_restart();
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }

        press_event_t ev;
        press_event_make(&ev);
        if (xQueueSend(s_send_queue, &ev, 0) != pdTRUE) {
            press_event_t dropped;                     // queue full: drop the oldest
            xQueueReceive(s_send_queue, &dropped, 0);
            xQueueSend(s_send_queue, &ev, 0);
        }
    }
}

// Sends queued presses in order; on failure keeps the press and backs off.
static void sender_task(void *arg)
{
    uint32_t backoff_ms = 2000;
    press_event_t ev;
    for (;;) {
        if (xQueuePeek(s_send_queue, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        xEventGroupWaitBits(s_wifi_events, WIFI_CONNECTED_BIT, pdFALSE, pdTRUE, portMAX_DELAY);

        int status = press_event_send(&ev);
        if (status >= 200 && status < 300) {
            xQueueReceive(s_send_queue, &ev, 0);
            backoff_ms = 2000;
            blink(LED_GREEN_GPIO, 1);
        } else if (status == 401) {
            ESP_LOGW(TAG, "device key revoked");
            settings_clear_and_restart();
        } else {
            ESP_LOGW(TAG, "send failed (%d), retry in %lu ms", status, (unsigned long)backoff_ms);
            blink(LED_RED_GPIO, 3);
            vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            backoff_ms = MIN(backoff_ms * 2, MAX_BACKOFF_MS);
        }
    }
}

/* ---------- entry point ---------- */

static void gpio_setup(void)
{
    gpio_config_t leds = { .pin_bit_mask = (1ULL << LED_GREEN_GPIO) | (1ULL << LED_RED_GPIO),
                           .mode = GPIO_MODE_OUTPUT };
    gpio_config(&leds);

    gpio_config_t btn = { .pin_bit_mask = 1ULL << BUTTON_GPIO, .mode = GPIO_MODE_INPUT,
                          .pull_up_en = GPIO_PULLUP_ENABLE, .intr_type = GPIO_INTR_NEGEDGE };
    gpio_config(&btn);
    gpio_install_isr_service(0);
    gpio_isr_handler_add(BUTTON_GPIO, button_isr, NULL);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    s_wifi_events = xEventGroupCreate();
    s_isr_queue = xQueueCreate(8, sizeof(TickType_t));
    s_send_queue = xQueueCreate(QUEUE_LEN, sizeof(press_event_t));
    gpio_setup();

    if (!settings_load(&s_settings) || !wifi_connect()) {
        run_provisioning();          // never returns
    }
    time_sync();
    blink(LED_GREEN_GPIO, 2);

    xTaskCreate(button_task, "button", 3072, NULL, 10, NULL);
    xTaskCreate(sender_task, "sender", 8192, NULL, 5, NULL);
}
