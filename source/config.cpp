#include "config.hpp"
#include "json_utils.hpp"

#include <sys/stat.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <fstream>
#include <sstream>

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
    std::ifstream in(kConfigPath);
    if (!in.is_open()) {
        // Cria arquivo padrao na primeira execucao para facilitar a edicao no SD
        saveConfig(out);
        return false;
    }

    std::string line;
    while (std::getline(in, line)) {
        std::string trimmed = trimString(line);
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
    return true;
}

bool saveConfig(const AppConfig& cfg)
{
    ensureParentDirs();
    std::ofstream out(kConfigPath, std::ios::out | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }

    out << "# SwitchPresence-OVL - Configuracao\n";
    out << "# Caminho no SD: sdmc:/config/SwitchPresence-OVL/config.ini\n\n";
    out << "[presence]\n";
    out << "# Fonte da conta: auto_cardsnx | cardsnx_only | manual_config\n";
    out << "account_source=" << AppConfig::accountSourceToString(cfg.accountSource) << "\n";
    out << "# Caminhos extras para buscar a sessao do Discord do CardsNX (separados por ';')\n";
    out << "cardsnx_scan_paths=" << cfg.cardsnxScanPaths << "\n";
    out << "# URL do Discord Webhook ou endpoint JSON local/bridge\n";
    out << "webhook_url=" << cfg.webhookUrl << "\n";
    out << "# Token opcional de fallback (usado em manual_config ou se CardsNX nao for encontrado)\n";
    out << "fallback_token=" << cfg.fallbackToken << "\n";
    out << "# Modo de payload: discord_webhook | custom_json\n";
    out << "mode=" << AppConfig::payloadModeToString(cfg.mode) << "\n";
    out << "# Nome exibido no webhook/payload (quando nao usar o usuario do CardsNX)\n";
    out << "username=" << cfg.username << "\n";
    out << "# Enviar automaticamente ao abrir o overlay: 1 ou 0\n";
    out << "auto_send_on_open=" << (cfg.autoSendOnOpen ? "1" : "0") << "\n";
    out << "# Verificar certificado SSL (1 = estrito, 0 = permissivo p/ redes locais/Switch)\n";
    out << "verify_ssl=" << (cfg.verifySsl ? "1" : "0") << "\n";
    out << "# Incluir token no corpo custom_json (use apenas com bridge/servidor local confiavel): 1 ou 0\n";
    out << "send_token_in_custom_json=" << (cfg.sendTokenInCustomJson ? "1" : "0") << "\n";
    out.flush();
    return out.good();
}

}  // namespace sp
