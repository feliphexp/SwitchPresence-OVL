#pragma once

#include <switch.h>
#include <cstdint>
#include <string>

namespace sp {

enum class WsPollStatus {
    NoData,
    Message,
    Closed,
    Error
};

// Cliente WebSocket RFC 6455 ultra-leve usando apenas socket + ssl nativos do libnx (zero libcurl/mbedtls!).
// Frames maiores que 8 KB sao drenados em streaming mantendo inicio+fim para caber em 256 KB de heap.
class WsClient {
public:
    WsClient() = default;
    ~WsClient();

    WsClient(const WsClient&) = delete;
    WsClient& operator=(const WsClient&) = delete;

    using StepCallback = void (*)(const char* step, void* ctx);

    bool connect(const std::string& host, int port, const std::string& path, std::string& errOut,
                 StepCallback stepCb = nullptr, void* stepCtx = nullptr);
    void close();
    bool isOpen() const { return open_; }

    bool sendText(const std::string& payload);
    bool sendPong(const std::string& payload);
    void sendClose(uint16_t code);

    WsPollStatus pollMessage(int timeoutMs, std::string& outHead, std::string& outTail, bool& outTruncated, uint16_t& outCloseCode);

    // Helper HTTPS POST JSON leve usando o mesmo stack socket + ssl:s nativo (usado p/ external-assets do Discord)
    static bool httpsPostJson(const std::string& host,
                              int port,
                              const std::string& path,
                              const std::string& authHeader,
                              const std::string& jsonBody,
                              std::string& respBodyOut,
                              int timeoutMs = 6000);

private:
    bool sendRawAll(const uint8_t* data, size_t len, int timeoutMs);
    int recvRawSome(uint8_t* dst, size_t maxLen, int timeoutMs);
    bool readExact(uint8_t* dst, size_t len, int timeoutMs);
    bool drainAndCapture(uint64_t totalLen, std::string& headOut, std::string& tailOut, bool& truncatedOut, int timeoutMs);
    bool sendFrame(uint8_t opcode, const uint8_t* payload, size_t len);

    SslContext sslCtx_{};
    SslConnection sslConn_{};
    bool sslCtxOpen_ = false;
    bool sslConnOpen_ = false;

    int sockfd_ = -1;
    bool open_ = false;
    bool closeSent_ = false;

    std::string rxBuf_;
    size_t rxPos_ = 0;
};

}  // namespace sp
