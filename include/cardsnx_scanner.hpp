#pragma once

#include <string>
#include <vector>

namespace sp {

struct CardsNxAccount {
    bool found = false;
    std::string sourceFile;     // Arquivo onde a sessao foi localizada no SD
    std::string token;          // Nunca exibir completo na UI ou logs
    std::string userId;
    std::string username;
    std::string globalName;
    std::string discriminator;
    std::string avatar;
    std::string webhookUrl;     // Caso algum arquivo de config tenha webhook_url
    std::string statusNote;     // Descricao segura para exibir na UI

    std::string displayName() const;
    std::string safeUiSummary() const;
};

// Varre o cartao SD de forma segura e tolerante procurando a conta/sessao do Discord do CardsNX.
// Prioriza o formato oficial (sdmc:/config/CardsNX/discord.json e .bak) e formatos alternativos JSON/INI/KV.
CardsNxAccount scanCardsNxDiscordAccount(const std::vector<std::string>& extraScanPaths);

}  // namespace sp
