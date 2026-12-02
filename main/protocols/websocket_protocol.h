#ifndef _WEBSOCKET_PROTOCOL_H_
#define _WEBSOCKET_PROTOCOL_H_


#include "protocol.h"

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <web_socket.h>

#define WEBSOCKET_PROTOCOL_SERVER_HELLO_EVENT (1 << 0)

class WebsocketProtocol : public Protocol {
public:
    WebsocketProtocol();
    ~WebsocketProtocol();

    bool Start() override;
    bool SendAudio(std::unique_ptr<AudioStreamPacket> packet) override;
    bool OpenAudioChannel() override;
    void CloseAudioChannel(bool send_goodbye = true) override;
    bool IsAudioChannelOpened() const override;

private:
    EventGroupHandle_t event_group_handle_;
    std::shared_ptr<WebSocket> websocket_;
    int version_ = 1;
#if CONFIG_WEBSOCKET_PING_INTERVAL_SECONDS > 0
    esp_timer_handle_t ping_timer_ = nullptr;
#endif

    void ParseServerHello(const cJSON* root);
    bool SendText(const std::string& text) override;
    std::string GetHelloMessage();
#if CONFIG_WEBSOCKET_PING_INTERVAL_SECONDS > 0
    void StartPingTimer();
    void StopPingTimer();
    static void PingTimerCallback(void* arg);
#endif
};
#endif
