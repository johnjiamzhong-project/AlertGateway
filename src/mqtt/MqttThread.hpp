#pragma once
#include <string>
#include <thread>
#include <atomic>
#include <mqtt/async_client.h>
#include "common/BlockingQueue.hpp"
#include "common/MqttMessage.hpp"

struct MqttConfig {
    std::string broker;
    int         port;
    std::string client_id;
};

class MqttThread {
public:
    MqttThread(const MqttConfig& cfg, BlockingQueue<MqttMessage>& in_queue);
    ~MqttThread();

    void start();
    void stop();

private:
    void run();

    MqttConfig                  cfg_;
    BlockingQueue<MqttMessage>& in_queue_;
    std::thread                 thread_;
    std::atomic<bool>           running_{false};
};
