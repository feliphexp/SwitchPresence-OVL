#include "discord_gateway.hpp"
#include "json_utils.hpp"

#include <switch.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace sp {

namespace {

uint64_t monoMs()
{
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

// Extrai numero inteiro de uma chave JSON simples (ex: "op":10, "heartbeat_interval":41250, "s":1)
bool extractJsonInt(const std::string& text, const char* key, int64_t& out)
{
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = 0;
    while (pos < text.size()) {
        size_t found = text.find(needle, pos);
        if (found == std::string::npos) return false;
        size_t p = found + needle.size();
        while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
        if (p >= text.size() || text[p] != ':') {
            pos = found + needle.size();
            continue;
        }
        ++p;
        while (p < text.size() && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
        if (p >= text.size()) return false;
        if (text[p] == '-' || std::isdigit(static_cast<unsigned char>(text[p]))) {
            char* endp = nullptr;
            long long val = std::strtoll(text.c_str() + p, &endp, 10);
            if (endp != text.c_str() + p) {
                out = static_cast<int64_t>(val);
                return true;
            }
        }
        pos = found + needle.size();
    }
    return false;
}

bool containsDispatchType(const std::string& head, const std::string& tail, const char* eventName)
{
    std::string pat1 = std::string("\"t\":\"") + eventName + "\"";
    std::string pat2 = std::string("\"t\": \"") + eventName + "\"";
    return head.find(pat1) != std::string::npos || head.find(pat2) != std::string::npos ||
           tail.find(pat1) != std::string::npos || tail.find(pat2) != std::string::npos;
}

}  // namespace

void DiscordGateway::disconnect()
{
    ws_.close();
    identified_ = false;
    ready_ = false;
    ackPending_ = false;
    hasSeq_ = false;
    lastSeq_ = 0;
    nextHeartbeatMs_ = 0;
}

std::string DiscordGateway::buildPresenceObject(const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime) const
{
    if (game.isHomeMenu && !showHomeMenu) {
        return "{\"since\":0,\"activities\":[],\"status\":\"online\",\"afk\":false}";
    }

    std::string actName = game.isHomeMenu ? "Nintendo Switch" : game.gameName;
    std::string details = game.isHomeMenu ? "Home Menu" : "Nintendo Switch";
    std::string state   = game.isHomeMenu ? "Menu Principal" : game.publisher;

    if (actName.empty()) actName = "Nintendo Switch";
    if (actName.size() > 120) actName.resize(120);
    if (state.size() > 120) state.resize(120);

    bool validStart = (gameStartTime >= 1577836800 && gameStartTime <= 4102444800);

    std::string out;
    out.reserve(512);
    out += "{\"since\":0,\"activities\":[{\"name\":\"";
    out += jsonEscape(actName);
    out += "\",\"type\":0,\"details\":\"";
    out += jsonEscape(details);
    out += "\",\"state\":\"";
    out += jsonEscape(state);
    out += "\"";
    if (validStart) {
        long long startMs = static_cast<long long>(gameStartTime) * 1000LL;
        out += ",\"timestamps\":{\"start\":";
        out += std::to_string(startMs);
        out += "}";
    }
    out += "}],\"status\":\"online\",\"afk\":false}";
    return out;
}

std::string DiscordGateway::buildIdentifyPayload(
    const std::string& token, const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime) const
{
    std::string presence = buildPresenceObject(game, showHomeMenu, gameStartTime);
    std::string out;
    out.reserve(presence.size() + token.size() + 256);
    out += "{\"op\":2,\"d\":{\"token\":\"";
    out += jsonEscape(token);
    out += "\",\"capabilities\":0,\"properties\":{\"os\":\"Windows\",\"browser\":\"Chrome\",\"device\":\"\"},\"presence\":";
    out += presence;
    out += ",\"compress\":false}}";
    return out;
}

bool DiscordGateway::sendHeartbeat()
{
    char buf[64];
    if (hasSeq_) {
        std::snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":%lld}", static_cast<long long>(lastSeq_));
    } else {
        std::snprintf(buf, sizeof(buf), "{\"op\":1,\"d\":null}");
    }
    if (!ws_.sendText(buf)) {
        return false;
    }
    ackPending_ = true;
    nextHeartbeatMs_ = monoMs() + heartbeatIntervalMs_;
    return true;
}

bool DiscordGateway::connectAndIdentify(
    const std::string& token,
    const ActiveGameInfo& initialGame,
    bool showHomeMenu,
    std::time_t gameStartTime,
    std::string& errOut,
    bool& outAuthFailed,
    WsClient::StepCallback stepCb,
    void* stepCtx)
{
    disconnect();
    outAuthFailed = false;

    if (token.empty()) {
        errOut = "Token vazio";
        return false;
    }

    if (!ws_.connect("gateway.discord.gg", 443, "/?v=9&encoding=json", errOut, stepCb, stepCtx)) {
        return false;
    }

    // 1. Aguarda OP 10 (HELLO) com heartbeat_interval
    if (stepCb) stepCb("5/5 Login Discord...", stepCtx);
    std::string head, tail;
    bool truncated = false;
    uint16_t closeCode = 0;
    WsPollStatus st = ws_.pollMessage(10000, head, tail, truncated, closeCode);
    if (st != WsPollStatus::Message) {
        if (closeCode == 4004) outAuthFailed = true;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "Sem HELLO do Gateway (%u)", static_cast<unsigned int>(closeCode));
        errOut = buf;
        disconnect();
        return false;
    }

    int64_t op = -1;
    int64_t hb = 41250;
    extractJsonInt(head, "op", op);
    if (op != 10) {
        errOut = "Resposta inicial inesperada";
        disconnect();
        return false;
    }
    if (extractJsonInt(head, "heartbeat_interval", hb) && hb >= 5000 && hb <= 120000) {
        heartbeatIntervalMs_ = static_cast<uint64_t>(hb);
    } else {
        heartbeatIntervalMs_ = 41250;
    }

    // 2. Envia OP 2 (IDENTIFY) ja com a presence inicial do jogo
    std::string identify = buildIdentifyPayload(token, initialGame, showHomeMenu, gameStartTime);
    if (!ws_.sendText(identify)) {
        errOut = "Falha ao enviar IDENTIFY";
        disconnect();
        return false;
    }

    identified_ = true;
    ready_ = false;
    ackPending_ = false;
    // Primeiro heartbeat em ~5s para manter sessao viva rapidamente
    nextHeartbeatMs_ = monoMs() + (heartbeatIntervalMs_ / 4);
    return true;
}

GatewayTickResult DiscordGateway::pollAndMaintain(int timeoutMs, std::string& errOut)
{
    if (!ws_.isOpen()) {
        errOut = "Desconectado";
        return GatewayTickResult::Disconnected;
    }

    uint64_t now = monoMs();
    if (now >= nextHeartbeatMs_) {
        if (ackPending_) {
            errOut = "Timeout de heartbeat";
            disconnect();
            return GatewayTickResult::Disconnected;
        }
        if (!sendHeartbeat()) {
            errOut = "Erro ao enviar heartbeat";
            disconnect();
            return GatewayTickResult::Disconnected;
        }
    }

    std::string head, tail;
    bool truncated = false;
    uint16_t closeCode = 0;
    WsPollStatus st = ws_.pollMessage(timeoutMs, head, tail, truncated, closeCode);

    if (st == WsPollStatus::NoData) {
        return GatewayTickResult::Ok;
    }
    if (st == WsPollStatus::Closed || st == WsPollStatus::Error) {
        if (closeCode == 4004) {
            errOut = "Token invalido (4004)";
            disconnect();
            return GatewayTickResult::AuthFailed;
        }
        char buf[64];
        if (closeCode != 0) {
            std::snprintf(buf, sizeof(buf), "Gateway fechou (%u)", static_cast<unsigned int>(closeCode));
        } else {
            std::snprintf(buf, sizeof(buf), "Conexao perdida");
        }
        errOut = buf;
        disconnect();
        return GatewayTickResult::Disconnected;
    }

    // Atualiza ultimo sequence number ("s") se presente no inicio ou fim do frame
    int64_t seq = 0;
    if (extractJsonInt(head, "s", seq) || (!tail.empty() && extractJsonInt(tail, "s", seq))) {
        if (seq > 0) {
            lastSeq_ = seq;
            hasSeq_ = true;
        }
    }

    int64_t op = -1;
    if (!extractJsonInt(head, "op", op) && !tail.empty()) {
        extractJsonInt(tail, "op", op);
    }

    switch (op) {
        case 11:  // HEARTBEAT_ACK
            ackPending_ = false;
            break;
        case 1:   // HEARTBEAT solicitado pelo servidor
            if (!sendHeartbeat()) {
                errOut = "Erro heartbeat sob demanda";
                disconnect();
                return GatewayTickResult::Disconnected;
            }
            break;
        case 7:   // RECONNECT
            errOut = "Discord pediu reconexao";
            disconnect();
            return GatewayTickResult::Disconnected;
        case 9:   // INVALID_SESSION
            errOut = "Sessao expirada (OP 9)";
            disconnect();
            return GatewayTickResult::Disconnected;
        case 0:   // DISPATCH
            if (!ready_ && containsDispatchType(head, tail, "READY")) {
                ready_ = true;
            }
            break;
        default:
            break;
    }

    return GatewayTickResult::Ok;
}

bool DiscordGateway::updatePresence(const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime)
{
    if (!ws_.isOpen() || !identified_) return false;
    std::string payload = "{\"op\":3,\"d\":" + buildPresenceObject(game, showHomeMenu, gameStartTime) + "}";
    return ws_.sendText(payload);
}

bool DiscordGateway::clearPresence()
{
    if (!ws_.isOpen() || !identified_) return false;
    return ws_.sendText("{\"op\":3,\"d\":{\"since\":0,\"activities\":[],\"status\":\"online\",\"afk\":false}}");
}

}  // namespace sp
