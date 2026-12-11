#pragma once
#include "esp_err.h"
#include <cstdint>
#include <string>

class Config
{
public:
    static Config& instance();

    std::string imageUri() const;
    const std::string& deviceUUID() const { return deviceUUID_; }
    const std::string& endpoint() const { return endpoint_; }
    uint16_t port() const { return port_; }
    bool displayEnabled() const { return displayEnabled_; }
    uint8_t brightness() const { return brightness_; }
    esp_err_t setDisplayEnabled(bool enabled);
    esp_err_t setBrightness(uint8_t brightness);

private:
    Config();

    std::string endpoint_;
    uint16_t port_;
    std::string deviceUUID_;
    bool displayEnabled_{true};
    uint8_t brightness_{16};
};
