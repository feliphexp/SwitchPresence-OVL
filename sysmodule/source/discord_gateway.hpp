#pragma once

#include <cstdint>
#include <ctime>
#include <string>

#include "game_detector.hpp"
#include "ws_client.hpp"

namespace sp {

enum class GatewayTickResult {
    Ok,
    Disconnected,
    AuthFailed
};

// Cliente leve do Discord Gateway v9 (OP 10 HELLO, OP 2 IDENTIFY, OP 1 HEARTBEAT, OP 3 PRESENCE_UPDATE)
// Suporta Rich Presence completo com Application ID do Nintendo Switch, logo Switch e capa real do jogo!
class DiscordGateway {
public:
    DiscordGateway() = default;
    ~DiscordGateway() { disconnect(); }

    // Pre-busca a capa oficial do jogo via external-assets (sem travar IDENTIFY/WebSocket!)
    // Retorna true se encontrou uma capa nova (mp:external/...) para este jogo.
    bool prefetchGameIcon(const std::string& token, const ActiveGameInfo& game);

    bool connectAndIdentify(const std::string& token,
                            const ActiveGameInfo& initialGame,
                            bool showHomeMenu,
                            std::time_t gameStartTime,
                            std::string& errOut,
                            bool& outAuthFailed,
                            WsClient::StepCallback stepCb = nullptr,
                            void* stepCtx = nullptr);

    GatewayTickResult pollAndMaintain(int timeoutMs, std::string& errOut);

    bool updatePresence(const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime);
    bool clearPresence();
    void disconnect();

    bool isConnected() const { return ws_.isOpen() && identified_; }
    bool isReady() const { return ws_.isOpen() && ready_; }

private:
    std::string getCachedOrBuiltinImage(const ActiveGameInfo& game) const;
    std::string buildPresenceObject(const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime) const;
    std::string buildIdentifyPayload(const std::string& token, const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime) const;
    bool sendHeartbeat();

    WsClient ws_;
    uint64_t cachedAssetProgramId_ = 0;
    std::string cachedLargeImage_;

    bool identified_ = false;
    bool ready_ = false;
    bool ackPending_ = false;
    bool hasSeq_ = false;
    int64_t lastSeq_ = 0;
    uint64_t heartbeatIntervalMs_ = 41250;
    uint64_t nextHeartbeatMs_ = 0;
};

}  // namespace sp
