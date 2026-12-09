#include "config.hpp"
#include "json_utils.hpp"

#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <cstdio>

namespace sp {

namespace {

std::string toLowerCopy(const std::string& s)
{
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool parseBool(const std::string& v, bool fallback)
{
    std::string low = toLowerCopy(trimString(v));
    if (low == "1" || low == "true" || low == "yes" || low == "on") return true;
    if (low == "0" || low == "false" || low == "no" || low == "off") return false;
    return fallback;
}

void ensureParentDirs()
{
    mkdir("sdmc:/config", 0777);
    mkdir(kConfigDir, 0777);
}

}  // namespace

const char* AppConfig::accountSourceToString(AccountSource src)
{
    switch (src) {
        case AccountSource::AutoCardsNX:  return "auto_cardsnx";
        case AccountSource::CardsNXOnly:  return "cardsnx_only";
        case AccountSource::ManualConfig: return "manual_config";
    }
    return "auto_cardsnx";
}

const char* AppConfig::accountSourceLabel(AccountSource src)
{
    switch (src) {
        case AccountSource::AutoCardsNX:  return "Auto CardsNX";
        case AccountSource::CardsNXOnly:  return "Apenas CardsNX";
        case AccountSource::ManualConfig: return "Manual INI";
    }
    return "Auto CardsNX";
}

AccountSource AppConfig::accountSourceFromString(const std::string& s)
{
    std::string low = toLowerCopy(trimString(s));
    if (low == "cardsnx_only") return AccountSource::CardsNXOnly;
    if (low == "manual_config") return AccountSource::ManualConfig;
    return AccountSource::AutoCardsNX;
}

const char* AppConfig::payloadModeToString(PayloadMode m)
{
    switch (m) {
        case PayloadMode::DiscordWebhook: return "discord_webhook";
        case PayloadMode::CustomJson:     return "custom_json";
    }
    return "discord_webhook";
}

const char* AppConfig::payloadModeLabel(PayloadMode m)
{
    switch (m) {
        case PayloadMode::DiscordWebhook: return "Discord Webhook";
        case PayloadMode::CustomJson:     return "JSON Raw API";
    }
    return "Discord Webhook";
}

PayloadMode AppConfig::payloadModeFromString(const std::string& s)
{
    std::string low = toLowerCopy(trimString(s));
    if (low == "custom_json" || low == "json" || low == "raw") {
        return PayloadMode::CustomJson;
    }
    return PayloadMode::DiscordWebhook;
}

std::vector<std::string> AppConfig::splitScanPaths() const
{
    std::vector<std::string> paths;
    std::string current;
    for (char c : cardsnxScanPaths) {
        if (c == ';' || c == ',') {
            std::string t = trimString(current);
            if (!t.empty()) paths.push_back(t);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    std::string t = trimString(current);
    if (!t.empty()) paths.push_back(t);
    return paths;
}

bool loadConfig(AppConfig& out)
{
    out = AppConfig{};
    FILE* fp = std::fopen(kConfigPath, "rb");
    if (!fp) {
        // Cria arquivo padrao na primeira execucao para facilitar a edicao no SD
        saveConfig(out);
        return false;
    }

    char rawLine[1024];
    while (std::fgets(rawLine, sizeof(rawLine), fp) != nullptr) {
        std::string trimmed = trimString(rawLine);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';' || trimmed[0] == '[') {
            continue;
        }
        size_t eq = trimmed.find('=');
        if (eq == std::string::npos) continue;

        std::string key = toLowerCopy(trimString(trimmed.substr(0, eq)));
        std::string val = trimString(trimmed.substr(eq + 1));

        // Remove aspas opcionais envolvendo o valor
        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') || (val.front() == '\'' && val.back() == '\''))) {
            val = val.substr(1, val.size() - 2);
        }

        if (key == "account_source") {
            out.accountSource = AppConfig::accountSourceFromString(val);
        } else if (key == "cardsnx_scan_paths") {
            if (!val.empty()) out.cardsnxScanPaths = val;
        } else if (key == "webhook_url") {
            out.webhookUrl = val;
        } else if (key == "fallback_token") {
            out.fallbackToken = val;
        } else if (key == "mode") {
            out.mode = AppConfig::payloadModeFromString(val);
        } else if (key == "username") {
            if (!val.empty()) out.username = val;
        } else if (key == "auto_send_on_open") {
            out.autoSendOnOpen = parseBool(val, false);
        } else if (key == "verify_ssl") {
            out.verifySsl = parseBool(val, false);
        } else if (key == "send_token_in_custom_json") {
            out.sendTokenInCustomJson = parseBool(val, false);
        }
    }
    std::fclose(fp);
    return true;
}

bool saveConfig(const AppConfig& cfg)
{
    ensureParentDirs();
    FILE* fp = std::fopen(kConfigPath, "wb");
    if (!fp) {
        return false;
    }

    std::fprintf(fp, "# SwitchPresence-OVL - Configuracao\n");
    std::fprintf(fp, "# Caminho no SD: sdmc:/config/SwitchPresence-OVL/config.ini\n\n");
    std::fprintf(fp, "[presence]\n");
    std::fprintf(fp, "# Fonte da conta: auto_cardsnx | cardsnx_only | manual_config\n");
    std::fprintf(fp, "account_source=%s\n", AppConfig::accountSourceToString(cfg.accountSource));
    std::fprintf(fp, "# Caminhos extras para buscar a sessao do Discord do CardsNX (separados por ';')\n");
    std::fprintf(fp, "cardsnx_scan_paths=%s\n", cfg.cardsnxScanPaths.c_str());
    std::fprintf(fp, "# URL do Discord Webhook ou endpoint JSON local/bridge\n");
    std::fprintf(fp, "webhook_url=%s\n", cfg.webhookUrl.c_str());
    std::fprintf(fp, "# Token opcional de fallback (usado em manual_config ou se CardsNX nao for encontrado)\n");
    std::fprintf(fp, "fallback_token=%s\n", cfg.fallbackToken.c_str());
    std::fprintf(fp, "# Modo de payload: discord_webhook | custom_json\n");
    std::fprintf(fp, "mode=%s\n", AppConfig::payloadModeToString(cfg.mode));
    std::fprintf(fp, "# Nome exibido no webhook/payload (quando nao usar o usuario do CardsNX)\n");
    std::fprintf(fp, "username=%s\n", cfg.username.c_str());
    std::fprintf(fp, "# Enviar automaticamente ao abrir o overlay: 1 ou 0\n");
    std::fprintf(fp, "auto_send_on_open=%s\n", cfg.autoSendOnOpen ? "1" : "0");
    std::fprintf(fp, "# Verificar certificado SSL (1 = estrito, 0 = permissivo p/ redes locais/Switch)\n");
    std::fprintf(fp, "verify_ssl=%s\n", cfg.verifySsl ? "1" : "0");
    std::fprintf(fp, "# Incluir token no corpo custom_json (use apenas com bridge/servidor local confiavel): 1 ou 0\n");
    std::fprintf(fp, "send_token_in_custom_json=%s\n", cfg.sendTokenInCustomJson ? "1" : "0");
    int rc = std::fclose(fp);
    return rc == 0;
}

}  // namespace sp
