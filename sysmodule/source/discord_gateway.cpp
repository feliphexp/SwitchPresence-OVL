#include "discord_gateway.hpp"
#include "json_utils.hpp"

#include <switch.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>

namespace sp {

namespace {

// Aplicacao publica de Rich Presence do Nintendo Switch (ja contem o logo oficial + 32 jogos populares no CDN do Discord!)
constexpr const char* kSwitchDiscordAppId = "637692124539650048";
constexpr const char* kSwitchLogoAssetId  = "637734623694028833";  // "online_logo" oficial do Nintendo Switch

struct BuiltinAsset {
    uint64_t tid;
    const char* assetId;
};

// Capas ja hospedadas diretamente no CDN do Discord para App 637692124539650048 (zero requisicao HTTPS!)
constexpr BuiltinAsset kBuiltinAssets[] = {
    { 0x01006F8002326000ULL, "692076455424950272" },  // Animal Crossing: New Horizons
    { 0x01007EF00011E000ULL, "637720469331771442" },  // Zelda: Breath of the Wild
    { 0x0100152000022000ULL, "637720469289828372" },  // Mario Kart 8 Deluxe
    { 0x0100000000010000ULL, "637720469235302405" },  // Super Mario Odyssey
    { 0x01006A800016E000ULL, "637720469159804928" },  // Super Smash Bros. Ultimate
    { 0x0100ABF008968000ULL, "637734623694028833" },
    { 0x01003A400C3DA000ULL, "637720464348676097" },  // Luigi's Mansion 3
    { 0x0100A66003384000ULL, "637720464571236382" },  // Super Mario Party
    { 0x010025400AECE000ULL, "637720464856317982" },  // Super Mario Maker 2
    { 0x0100A2700A86E000ULL, "637720465548247070" },  // Pokemon Sword
    { 0x0100D870045B6000ULL, "637720465716150292" },  // Pokemon Shield
    { 0x010096000B3EA000ULL, "637720465917476864" },  // Zelda: Link's Awakening
    { 0x0100679006532000ULL, "637720465938448411" },  // Fire Emblem: Three Houses
    { 0x01008D300C50C000ULL, "637720466345164820" },  // Pokemon Let's Go Pikachu
    { 0x010021D00812A000ULL, "637720467226230784" },  // Pokemon Let's Go Eevee
    { 0x0100E65002BB8000ULL, "637720467524026398" },  // Splatoon 2
    { 0x010009E001D90000ULL, "637720467603456030" },  // Xenoblade Chronicles 2
    { 0x0100FC5009952000ULL, "637720467695992852" },  // Astral Chain
    { 0x01005D100807A000ULL, "637720468098514974" },  // New Super Mario Bros. U Deluxe
    { 0x0100830008426000ULL, "637720468194852914" },  // Yoshi's Crafted World
    { 0x01006BD001E06000ULL, "637720468287389756" },  // Kirby Star Allies
    { 0x0100D71004694000ULL, "637720468694237214" },  // Mario Tennis Aces
    { 0x0100BA3003B70000ULL, "637720468706820132" },  // Donkey Kong Country: Tropical Freeze
    { 0x0100187003A36000ULL, "637720468828323850" },  // Captain Toad
    { 0x0100E46006708000ULL, "637720468857552958" },  // Bayonetta 2
    { 0x010040600C5CE000ULL, "637720468903821312" },  // Ring Fit Adventure
    { 0x0100618004096000ULL, "637720469105016845" },  // ARMS
    { 0x01003FB00C5A8000ULL, "637720469243559957" },  // Tetris 99
    { 0x01009B90006DC000ULL, "637720469251817473" },  // 1-2-Switch
    { 0x01003BC0000A0000ULL, "637720469302280203" },  // Minecraft
    { 0x01000320000CC000ULL, "637720469377908736" },  // Hollow Knight
    { 0x01005EE0036EC000ULL, "637720469411201024" },  // Stardew Valley
    { 0x01005A70096FA000ULL, "637720469415526410" },  // Fortnite
};

const char* findBuiltinAsset(uint64_t tid)
{
    for (const auto& entry : kBuiltinAssets) {
        if (entry.tid == tid) return entry.assetId;
    }
    return nullptr;
}

uint64_t monoMs()
{
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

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

bool extractJsonString(const std::string& text, const char* key, std::string& out)
{
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = text.find(needle);
    if (pos == std::string::npos) return false;
    size_t colon = text.find(':', pos + needle.size());
    if (colon == std::string::npos) return false;
    size_t q1 = text.find('"', colon + 1);
    if (q1 == std::string::npos) return false;
    size_t p = q1 + 1;
    std::string val;
    while (p < text.size()) {
        if (text[p] == '\\' && p + 1 < text.size()) {
            val.push_back(text[p + 1]);
            p += 2;
            continue;
        }
        if (text[p] == '"') {
            out = val;
            return true;
        }
        val.push_back(text[p]);
        ++p;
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

std::string DiscordGateway::getCachedOrBuiltinImage(const ActiveGameInfo& game) const
{
    if (game.isHomeMenu || game.titleIdHex.size() != 16) {
        return kSwitchLogoAssetId;
    }
    if (const char* builtin = findBuiltinAsset(game.programId)) {
        return builtin;
    }
    if (cachedAssetProgramId_ == game.programId && !cachedLargeImage_.empty()) {
        return cachedLargeImage_;
    }
    return kSwitchLogoAssetId;
}

bool DiscordGateway::prefetchGameIcon(const std::string& token, const ActiveGameInfo& game)
{
    if (game.isHomeMenu || game.titleIdHex.size() != 16 || token.empty()) {
        return false;
    }
    if (findBuiltinAsset(game.programId) != nullptr) {
        return false;  // Ja tem capa nativa no CDN do Discord!
    }
    if (cachedAssetProgramId_ == game.programId) {
        return false;  // Ja tentamos este jogo
    }

    // Marca como ja tentado para nao repetir a requisicao
    cachedAssetProgramId_ = game.programId;
    cachedLargeImage_ = kSwitchLogoAssetId;

    std::string iconUrl = "https://tinfoil.media/ti/" + game.titleIdHex + "/256/256/";
    std::string reqBody = "{\"urls\":[\"" + iconUrl + "\"]}";
    std::string path = std::string("/api/v9/applications/") + kSwitchDiscordAppId + "/external-assets";
    std::string resp;

    // Timeout curto (2.5s) para nunca atrasar heartbeats nem travar reconexao!
    if (WsClient::httpsPostJson("discord.com", 443, path, token, reqBody, resp, 2500)) {
        std::string extPath;
        if (extractJsonString(resp, "external_asset_path", extPath) && !extPath.empty()) {
            cachedLargeImage_ = (extPath.rfind("mp:", 0) == 0) ? extPath : ("mp:" + extPath);
            return true;
        }
    }
    return false;
}

std::string DiscordGateway::buildPresenceObject(const ActiveGameInfo& game, bool showHomeMenu, std::time_t gameStartTime) const
{
    if (game.isHomeMenu && !showHomeMenu) {
        return "{\"since\":null,\"activities\":[],\"status\":\"online\",\"afk\":false}";
    }

    std::string actName   = game.isHomeMenu ? "Nintendo Switch" : game.gameName;
    std::string details   = game.isHomeMenu ? "Home Menu" : game.gameName;
    std::string state     = game.isHomeMenu ? "Menu Principal" : ("Nintendo Switch • " + game.publisher);
    std::string largeText = game.isHomeMenu ? "Nintendo Switch — Home Menu" : game.gameName;
    std::string largeImg  = getCachedOrBuiltinImage(game);

    if (actName.empty()) actName = "Nintendo Switch";
    if (actName.size() > 120) actName.resize(120);
    if (details.size() > 120) details.resize(120);
    if (state.size() > 120) state.resize(120);
    if (largeText.size() > 120) largeText.resize(120);

    bool validStart = (gameStartTime >= 1577836800 && gameStartTime <= 4102444800);

    std::string out;
    out.reserve(768);
    out += "{\"since\":null,\"activities\":[{\"application_id\":\"";
    out += kSwitchDiscordAppId;
    out += "\",\"name\":\"";
    out += jsonEscape(actName);
    out += "\",\"type\":0,\"details\":\"";
    out += jsonEscape(details);
    out += "\",\"state\":\"";
    out += jsonEscape(state);
    out += "\",\"assets\":{\"large_image\":\"";
    out += jsonEscape(largeImg);
    out += "\",\"large_text\":\"";
    out += jsonEscape(largeText);
    out += "\"";
    if (!game.isHomeMenu && largeImg != kSwitchLogoAssetId) {
        out += ",\"small_image\":\"";
        out += kSwitchLogoAssetId;
        out += "\",\"small_text\":\"Nintendo Switch\"";
    }
    out += "}";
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

    // 2. Envia OP 2 (IDENTIFY) IMEDIATAMENTE (sem nenhuma chamada HTTP bloqueante no meio!)
    std::string identify = buildIdentifyPayload(token, initialGame, showHomeMenu, gameStartTime);
    if (!ws_.sendText(identify)) {
        errOut = "Falha ao enviar IDENTIFY";
        disconnect();
        return false;
    }

    identified_ = true;
    ready_ = false;
    ackPending_ = false;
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
        case 11:
            ackPending_ = false;
            break;
        case 1:
            if (!sendHeartbeat()) {
                errOut = "Erro heartbeat sob demanda";
                disconnect();
                return GatewayTickResult::Disconnected;
            }
            break;
        case 7:
            errOut = "Discord pediu reconexao";
            disconnect();
            return GatewayTickResult::Disconnected;
        case 9:
            errOut = "Sessao expirada (OP 9)";
            disconnect();
            return GatewayTickResult::Disconnected;
        case 0:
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
    return ws_.sendText("{\"op\":3,\"d\":{\"since\":null,\"activities\":[],\"status\":\"online\",\"afk\":false}}");
}

}  // namespace sp
