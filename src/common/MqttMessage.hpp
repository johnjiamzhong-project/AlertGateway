#pragma once
#include <string>

struct MqttMessage {
    std::string channel_id;
    std::string topic;
    std::string payload;
};
