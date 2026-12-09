#pragma once

#include <string>
#include <vector>

namespace sp {

constexpr const char* kConfigDir  = "sdmc:/config/SwitchPresence-OVL";
constexpr const char* kConfigPath = "sdmc:/config/SwitchPresence-OVL/config.ini";

enum class AccountSource : int {
    AutoCardsNX  = 0,  // Prioriza conta/token do CardsNX; fallback para config.ini
    CardsNXOnly  = 1,  // Usa exclusivamente a sessao do CardsNX
    ManualConfig = 2   // Usa apenas webhook_url / fallback_token do config.ini
};

enum class PayloadMode : int {
    DiscordWebhook = 0,  // JSON com embeds nativos do Discord
    CustomJson     = 1   // JSON raw para bots/endpoints proprios na rede
};

struct AppConfig {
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

bool loadConfig(AppConfig& out);
bool saveConfig(const AppConfig& cfg);

}  // namespace sp
