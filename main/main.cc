#define INCLUDE_vTaskDelay 1

#include <iterator>
#include <string>

#include "driver/gpio.h"
#include "rom/gpio.h"
#include "nvs_flash.h"
#include "cJSON.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_websocket_client.h"
#include "esp_app_desc.h"
#include "esp_https_ota.h"
#include "esp_ota_ops.h"
#include "freertos/event_groups.h"

#include <NetManager.h>
#include <HttpServer.h>

#include <Animation.h>
#include "GatewayDiscovery.h"
#include "Config.h"
#include "RootPage.h"
#include "Display.h"
#include "Hub75Display.h"
#include "WebPImage.h"
#include "NvsFlash.h"

static const char* TAG = "PIXEL";
static const size_t CAPACITY = 68*1024;
static uint8_t imgbuf[CAPACITY];

extern const uint8_t nyan_webp_start[] asm("_binary_nyan_64x32_webp_start");
extern const uint8_t nyan_webp_end[] asm("_binary_nyan_64x32_webp_end");

StaticImageSource NyanWebPSrc(nyan_webp_start, nyan_webp_end);

const gpio_num_t LED_BUILTIN = GPIO_NUM_12;

std::unique_ptr<NetManager> netMgr;
std::unique_ptr<httpd::Server> httpServer;
EventGroupHandle_t wsEvents;
constexpr EventBits_t WS_DISCONNECTED = BIT0;
constexpr TickType_t SCREEN_TIMEOUT = pdMS_TO_TICKS(2 * 60 * 1000);
TaskHandle_t screenTimeoutTaskHandle;

void screenTimeoutTask(void*)
{
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, SCREEN_TIMEOUT) == 0) {
            ESP_LOGI(TAG, "No image update for two minutes; blanking display");
            animationStart(nullptr);
            // Stay blank without repeatedly redrawing. The next valid image
            // wakes us and starts a fresh two-minute interval.
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        }
    }
}

// Simple fixed allocation buffer with a used size we can append chunks to as
// they come in from the network.
class ImageBuffer {
    public:
        ImageBuffer() : buf_(imgbuf) {};
        bool append(const uint8_t* buf, size_t len)
        {
            if (len && !overrun_) {
                if (size_ + len < CAPACITY) {
                    memcpy(buf_ + size_, buf, len);
                    size_ += len;
                } else {
                    overrun_ = true;
                }
            }
            return !overrun_;
        }

        void reset() {
            size_ = 0;
            overrun_ = false;
        }

        const uint8_t* begin() const { return buf_; }
        const uint8_t* end() const { return overrun_ ? buf_ : buf_ + size_; }
        size_t size() const { return size_; }

    private:
        uint8_t* buf_;
        size_t size_{0};
        bool overrun_{false};
};

struct user_ctx {
    ImageBuffer buffer;
    Gateway gateway;
    uint32_t delay = 10000;
    bool valid{true};

    void reset() {
        buffer.reset();
        valid = true;
    }
};

struct OTARequest {
    std::string url;
};

void otaTask(void* arg)
{
    std::unique_ptr<OTARequest> request(static_cast<OTARequest*>(arg));
    ESP_LOGI(TAG, "Starting OTA from %s", request->url.c_str());

    esp_http_client_config_t httpConfig = {};
    httpConfig.url = request->url.c_str();
    httpConfig.timeout_ms = 15000;
    httpConfig.keep_alive_enable = true;
    esp_https_ota_config_t otaConfig = {};
    otaConfig.http_config = &httpConfig;

    esp_err_t rv = esp_https_ota(&otaConfig);
    if (rv == ESP_OK) {
        ESP_LOGI(TAG, "OTA complete; restarting");
        esp_restart();
    }
    ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(rv));
    vTaskDelete(nullptr);
}

void handleControlMessage(esp_websocket_event_data_t* data, user_ctx* ctx)
{
    if (!data->fin || data->payload_offset != 0 || data->data_len == 0) {
        ESP_LOGW(TAG, "Ignoring fragmented or empty control message");
        return;
    }

    cJSON* message = cJSON_ParseWithLength(data->data_ptr, data->data_len);
    if (!message) {
        ESP_LOGW(TAG, "Ignoring malformed control message");
        return;
    }
    cJSON* cmd = cJSON_GetObjectItemCaseSensitive(message, "cmd");
    cJSON* path = cJSON_GetObjectItemCaseSensitive(message, "path");
    if (cJSON_IsString(cmd) && strcmp(cmd->valuestring, "display") == 0) {
        cJSON* enabled = cJSON_GetObjectItemCaseSensitive(message, "enabled");
        cJSON* brightness = cJSON_GetObjectItemCaseSensitive(message, "brightness");
        bool hasEnabled = cJSON_IsBool(enabled);
        bool hasBrightness = cJSON_IsNumber(brightness) &&
                             brightness->valuedouble == brightness->valueint &&
                             brightness->valueint >= 1 && brightness->valueint <= 64;
        if ((!hasEnabled && !hasBrightness) ||
            (enabled && !hasEnabled) || (brightness && !hasBrightness)) {
            ESP_LOGW(TAG, "Ignoring invalid display command");
            cJSON_Delete(message);
            return;
        }
        if (hasBrightness) {
            hub75DisplaySetBrightness(brightness->valueint);
            if (Config::instance().setBrightness(brightness->valueint) != ESP_OK) {
                ESP_LOGW(TAG, "Unable to persist display brightness");
            }
        }
        if (hasEnabled) {
            hub75DisplaySetEnabled(cJSON_IsTrue(enabled));
            if (Config::instance().setDisplayEnabled(cJSON_IsTrue(enabled)) != ESP_OK) {
                ESP_LOGW(TAG, "Unable to persist display state");
            }
        }
        char ack[96];
        snprintf(ack, sizeof(ack),
                 "{\"ack\":\"display\",\"enabled\":%s,\"brightness\":%u}",
                 hub75DisplayIsEnabled() ? "true" : "false",
                 hub75DisplayGetBrightness());
        esp_websocket_client_send_text(data->client, ack, strlen(ack),
                                       pdMS_TO_TICKS(5000));
        ESP_LOGI(TAG, "Display %s, brightness %u",
                 hub75DisplayIsEnabled() ? "enabled" : "disabled",
                 hub75DisplayGetBrightness());
        cJSON_Delete(message);
        return;
    }

    bool validOTA = cJSON_IsString(cmd) && strcmp(cmd->valuestring, "ota") == 0 &&
                    cJSON_IsString(path) &&
                    strncmp(path->valuestring, "/firmware/", 10) == 0 &&
                    strstr(path->valuestring, "://") == nullptr;
    if (!validOTA) {
        ESP_LOGW(TAG, "Ignoring unknown or invalid control command");
        cJSON_Delete(message);
        return;
    }

    const char ack[] = "{\"ack\":\"ota\"}";
    esp_websocket_client_send_text(data->client, ack, strlen(ack), pdMS_TO_TICKS(5000));

    auto request = std::make_unique<OTARequest>();
    request->url = "http://" + ctx->gateway.host + ":" +
                   std::to_string(ctx->gateway.port) + path->valuestring;
    cJSON_Delete(message);
    OTARequest* raw = request.release();
    if (xTaskCreate(otaTask, "pixel-ota", 8192, raw, 5, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "Unable to create OTA task");
        delete raw;
    }
}

void wsEventHandler(void *args, esp_event_base_t base, int32_t eventId, void* eventData)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t*)eventData;
    user_ctx* ctx = (user_ctx*)data->user_context;

    switch (eventId) {
        case WEBSOCKET_EVENT_CONNECTED: {
            ESP_LOGI(TAG, "Websocket connected");
            xEventGroupClearBits(wsEvents, WS_DISCONNECTED);

            // Send device info to server
            const esp_app_desc_t* app = esp_app_get_description();
            char sha_hex[65] = {0};
            for (int i = 0; i < 32; i++) {
                sprintf(sha_hex + i*2, "%02x", app->app_elf_sha256[i]);
            }

            char json[512];
            snprintf(json, sizeof(json),
                "{\"device\":\"esp32\",\"version\":\"%s\",\"sha256\":\"%s\","
                "\"compiled\":\"%s %s\",\"free-heap\":%lu,"
                "\"display-enabled\":%s,\"brightness\":%u}",
                app->version, sha_hex, app->date, app->time,
                (unsigned long)esp_get_free_heap_size(),
                hub75DisplayIsEnabled() ? "true" : "false",
                hub75DisplayGetBrightness());

            esp_websocket_client_send_text(data->client, json, strlen(json), pdMS_TO_TICKS(5000));
            break;
        }
        case WEBSOCKET_EVENT_DISCONNECTED:
            ESP_LOGI(TAG, "Websocket disconnected");
            xEventGroupSetBits(wsEvents, WS_DISCONNECTED);
            break;
        case WEBSOCKET_EVENT_DATA:
            ESP_LOGI(TAG,
                     "WS Recv op_code: %X, fin: %d, payload_len: %u, "
                     "payload_offset: %u, data_len: %u",
                     data->op_code, data->fin, data->payload_len,
                     data->payload_offset, data->data_len);
            switch (data->op_code) {
                case 0x1: // Text
                    handleControlMessage(data, ctx);
                    break;
                case 0x2: // BINARY
                    if (!data->payload_offset) {
                        // This stops the current animation on the current
                        // frame, and releases the underlying WebP buffers
                        // so we have as much RAM as possible to load the
                        // incoming animation into.
                        animationStart(nullptr);
                        ctx->reset();
                    }
                    /* fallthrough */
                case 0x0: // Continue
                    if (!ctx->valid) {
                        ESP_LOGE(TAG, "No buffer for incoming WS data");
                        return;
                    }
                    if (!ctx->buffer.append((uint8_t*)data->data_ptr, data->data_len)) {
                        ESP_LOGE(
                            TAG,
                            "Image buffer overrun for %u bytes at offset %u",
                            data->data_len, ctx->buffer.size());
                        ctx->valid = false;
                    } 
                    if (ctx->valid && data->fin) {
                        // This is really a hack to prove not reallocating the
                        // incoming buffer every time and should be cleaned up.
                        std::unique_ptr<Image> img =
                            std::make_unique<WebPImage>(
                                std::make_unique<StaticImageSource>(
                                    ctx->buffer.begin(), ctx->buffer.end()));
                        if (img->valid()) {
                            animationStart(std::move(img));
                            xTaskNotifyGive(screenTimeoutTaskHandle);
                        }
                        ctx->valid = false;
                    }
                    break;
                case 0x9: // Ping
                case 0xA: // Pong
                    break;
                default:
                    ESP_LOGE(TAG, "Invalid frame opcode %X", data->op_code);
                    // If we're in the middle of a payload, it's likely garbage now.
                    ctx->reset();
                    break;
            }
            break;
        case WEBSOCKET_EVENT_ERROR:
            ESP_LOGI(TAG, "Websocket error");
            break;
    }
}

extern "C" {
void app_main(void)
{
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    // Config and the animation task read persisted settings during startup.
    // Initialize the NVS partition before either can construct Config;
    // NetManager initializes NVS later, which is too late for this path.
    NvsFlash::init();

    animationSetup();

    auto nyan = std::make_unique<WebPImage>(
        std::make_unique<StaticImageSource>(NyanWebPSrc));
    if (nyan->valid()) {
        animationStart(std::move(nyan));
    }
    if (xTaskCreate(screenTimeoutTask, "screen-timeout", 2048, nullptr, 5,
                    &screenTimeoutTaskHandle) != pdPASS) {
        ESP_LOGE(TAG, "Unable to create screen timeout task");
        abort();
    }

    gpio_pad_select_gpio(LED_BUILTIN);
    gpio_set_direction(LED_BUILTIN, GPIO_MODE_OUTPUT);
    gpio_set_level(LED_BUILTIN, 0);

    netMgr = std::make_unique<NetManager>();
    netMgr->start();

    ESP_LOGI(TAG, "WiFi up");

    const esp_partition_t* running = esp_ota_get_running_partition();
    esp_ota_img_states_t otaState;
    if (esp_ota_get_state_partition(running, &otaState) == ESP_OK &&
        otaState == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_ERROR_CHECK(esp_ota_mark_app_valid_cancel_rollback());
        ESP_LOGI(TAG, "Marked OTA image valid");
    }

    RootPage root;

    httpServer = std::make_unique<httpd::Server>();
    httpServer->registerHandler("/", root);

    gpio_set_level(LED_BUILTIN, 1);
    wsEvents = xEventGroupCreate();
    ESP_ERROR_CHECK(wsEvents ? ESP_OK : ESP_ERR_NO_MEM);

    // Re-discover after each failed or closed connection. A healthy connection
    // is never interrupted merely because a development server appears.
    for (;;) {
        Gateway gateway = discoverGateway();
        std::string uri = "ws://" + gateway.host + ":" +
                          std::to_string(gateway.port) + "/ws?device=" +
                          Config::instance().deviceUUID();

        auto ctx = std::make_unique<user_ctx>();
        ctx->gateway = gateway;
        esp_websocket_client_config_t wsCfg = {};
        wsCfg.uri = uri.c_str();
        wsCfg.user_context = ctx.get();
        wsCfg.buffer_size = 0;
        wsCfg.disable_auto_reconnect = true;

        ESP_LOGI(TAG, "Websocket connect %s", uri.c_str());
        esp_websocket_client_handle_t client = esp_websocket_client_init(&wsCfg);
        if (!client) {
            ESP_LOGE(TAG, "Failed to initialize WebSocket client");
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }
        xEventGroupClearBits(wsEvents, WS_DISCONNECTED);
        esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, wsEventHandler, client);
        esp_websocket_client_start(client);
        xEventGroupWaitBits(wsEvents, WS_DISCONNECTED, pdTRUE, pdFALSE, portMAX_DELAY);
        esp_websocket_client_stop(client);
        esp_websocket_client_destroy(client);
        vTaskDelay(pdMS_TO_TICKS(3000));
    }
}

} // extern "C"
