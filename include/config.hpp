#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace sp {

constexpr const char* kConfigDir          = "sdmc:/config/SwitchPresence-OVL";
constexpr const char* kConfigPath         = "sdmc:/config/SwitchPresence-OVL/config.ini";
constexpr const char* kStatusPath         = "sdmc:/config/SwitchPresence-OVL/status.txt";
constexpr const char* kReloadFlagPath     = "sdmc:/config/SwitchPresence-OVL/reload.flag";

constexpr uint64_t    kSysmoduleTitleId   = 0x0100F54013370000ULL;
constexpr const char* kSysmoduleDir       = "sdmc:/atmosphere/contents/0100F54013370000";
constexpr const char* kSysmoduleNspPath   = "sdmc:/atmosphere/contents/0100F54013370000/exefs.nsp";
constexpr const char* kSysmoduleFlagsDir  = "sdmc:/atmosphere/contents/0100F54013370000/flags";
constexpr const char* kSysmoduleBootFlag  = "sdmc:/atmosphere/contents/0100F54013370000/flags/boot2.flag";

enum class AccountSource : int {
    AutoCardsNX  = 0,  // Prioriza conta/token do CardsNX; fallback para config.ini
    CardsNXOnly  = 1,  // Usa exclusivamente a sessao do CardsNX
    ManualConfig = 2   // Usa apenas fallback_token / webhook_url do config.ini
};

enum class PayloadMode : int {
    DiscordWebhook = 0,  // JSON com embeds nativos do Discord
    CustomJson     = 1   // JSON raw para bots/endpoints proprios na rede
};

struct AppConfig {
    bool sysmoduleEnabled = true;   // Ativa/pausa presence automatica no perfil do Discord via sysmodule
    bool showHomeMenu     = true;   // Mostra "Home Menu" quando nenhum jogo estiver aberto

    AccountSource accountSource = AccountSource::AutoCardsNX;
    std::string cardsnxScanPaths =
        "sdmc:/config/CardsNX;sdmc:/config/HomeNX;sdmc:/switch/CardsNX;sdmc:/switch/SwitchU;sdmc:/switch/SwitchCord;sdmc:/CardsNX";
    std::string webhookUrl;
    std::string fallbackToken;
    PayloadMode mode = PayloadMode::DiscordWebhook;
    std::string username = "Nintendo Switch";
    bool autoSendOnOpen = false;
    bool verifySsl = false;
    bool sendTokenInCustomJson = false;

    static const char* accountSourceToString(AccountSource src);
    static const char* accountSourceLabel(AccountSource src);
    static AccountSource accountSourceFromString(const std::string& s);

    static const char* payloadModeToString(PayloadMode m);
    static const char* payloadModeLabel(PayloadMode m);
    static PayloadMode payloadModeFromString(const std::string& s);

    std::vector<std::string> splitScanPaths() const;
};

struct SysmoduleStatus {
    bool valid = false;
    bool connected = false;
    std::string state = "Aguardando...";
    std::string account;
    std::string game;
    std::string tid;
    std::string detail;
};

bool loadConfig(AppConfig& out);
bool saveConfig(const AppConfig& cfg);

bool loadSysmoduleStatus(SysmoduleStatus& out);
bool saveSysmoduleStatus(const SysmoduleStatus& st);
void triggerSysmoduleReload();

}  // namespace sp
