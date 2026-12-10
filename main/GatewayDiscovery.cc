#include "GatewayDiscovery.h"

#include <cstring>

#include "esp_log.h"
#include "esp_netif_ip_addr.h"
#include "mdns.h"

#include "Config.h"

namespace {
const char* TAG = "GatewayDiscovery";

std::string environment(const mdns_result_t* result)
{
    for (size_t i = 0; i < result->txt_count; ++i) {
        if (strcmp(result->txt[i].key, "environment") == 0 && result->txt[i].value) {
            return result->txt[i].value;
        }
    }
    return "production";
}

bool ipv4Address(const mdns_result_t* result, std::string& host)
{
    for (mdns_ip_addr_t* address = result->addr; address; address = address->next) {
        if (address->addr.type != ESP_IPADDR_TYPE_V4) {
            continue;
        }
        char buffer[IP4ADDR_STRLEN_MAX] = {};
        if (esp_ip4addr_ntoa(&address->addr.u_addr.ip4, buffer, sizeof(buffer))) {
            host = buffer;
            return true;
        }
    }
    return false;
}
} // namespace

Gateway discoverGateway()
{
    static bool initialized = false;
    if (!initialized) {
        esp_err_t rv = mdns_init();
        if (rv != ESP_OK) {
            ESP_LOGW(TAG, "mDNS initialization failed: %s", esp_err_to_name(rv));
        } else {
            initialized = true;
        }
    }

    Gateway fallback{
        Config::instance().endpoint(),
        Config::instance().port(),
        "NVS fallback",
        "fallback",
        false,
    };
    if (!initialized) {
        return fallback;
    }

    mdns_result_t* results = nullptr;
    esp_err_t rv = mdns_query_ptr("_pixelgw", "_tcp", 2000, 8, &results);
    if (rv != ESP_OK || !results) {
        ESP_LOGW(TAG, "No PixelGW mDNS service found; using %s:%u",
                 fallback.host.c_str(), fallback.port);
        mdns_query_results_free(results);
        return fallback;
    }

    Gateway production;
    Gateway development;
    for (mdns_result_t* result = results; result; result = result->next) {
        Gateway candidate;
        if (!ipv4Address(result, candidate.host)) {
            continue;
        }
        candidate.port = result->port;
        candidate.instance = result->instance_name ? result->instance_name : "PixelGW";
        candidate.environment = environment(result);
        candidate.discovered = true;
        if (candidate.environment == "development" && development.host.empty()) {
            development = candidate;
        } else if (candidate.environment == "production" && production.host.empty()) {
            production = candidate;
        }
    }
    mdns_query_results_free(results);

    Gateway selected = !development.host.empty() ? development :
                       !production.host.empty() ? production : fallback;
    ESP_LOGI(TAG, "Selected %s (%s) at %s:%u",
             selected.instance.c_str(), selected.environment.c_str(),
             selected.host.c_str(), selected.port);
    return selected;
}
