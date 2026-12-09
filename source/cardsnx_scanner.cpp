#include "cardsnx_scanner.hpp"
#include "json_utils.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cctype>
#include <cstdio>

namespace sp {

namespace {

constexpr size_t kMaxScanFileBytes = 128 * 1024;  // 128 KB max para preservar heap do ovlloader
constexpr int kMaxFilesPerDir      = 16;

std::string toLowerCopy(const std::string& s)
{
    std::string out = s;
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool hasSupportedExt(const std::string& filename)
{
    std::string low = toLowerCopy(filename);
    const char* exts[] = {".json", ".bak", ".ini", ".cfg", ".dat", ".txt"};
    for (const char* ext : exts) {
        size_t elen = std::char_traits<char>::length(ext);
        if (low.size() >= elen && low.compare(low.size() - elen, elen, ext) == 0) {
            return true;
        }
    }
    return false;
}

bool readFileLimited(const std::string& path, std::string& out)
{
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
        return false;
    }
    if (st.st_size <= 0 || static_cast<size_t>(st.st_size) > kMaxScanFileBytes) {
        return false;
    }

    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) return false;

    out.resize(static_cast<size_t>(st.st_size));
    size_t readBytes = std::fread(&out[0], 1, out.size(), fp);
    std::fclose(fp);
    out.resize(readBytes);
    return !out.empty();
}

// Decodifica escapes basicos de string JSON (\" \\ \/ \n \t)
std::string unescapeJsonString(const std::string& raw)
{
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\\' && i + 1 < raw.size()) {
            char next = raw[++i];
            switch (next) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                default:   out.push_back(next); break;
            }
        } else {
            out.push_back(raw[i]);
        }
    }
    return out;
}

// Extrai o valor string de uma chave JSON dentro de um recorte [startPos, endPos)
bool extractJsonStringField(const std::string& text, size_t startPos, size_t endPos, const std::string& key, std::string& out)
{
    std::string needle = "\"" + key + "\"";
    size_t pos = startPos;
    while (pos < endPos) {
        size_t found = text.find(needle, pos);
        if (found == std::string::npos || found >= endPos) return false;

        size_t p = found + needle.size();
        while (p < endPos && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
        if (p >= endPos || text[p] != ':') {
            pos = found + needle.size();
            continue;
        }
        ++p;
        while (p < endPos && std::isspace(static_cast<unsigned char>(text[p]))) ++p;
        if (p >= endPos) return false;

        if (text[p] == '"') {
            ++p;
            std::string raw;
            while (p < endPos) {
                if (text[p] == '\\' && p + 1 < endPos) {
                    raw.push_back(text[p]);
                    raw.push_back(text[p + 1]);
                    p += 2;
                    continue;
                }
                if (text[p] == '"') {
                    out = unescapeJsonString(raw);
                    return true;
                }
                raw.push_back(text[p]);
                ++p;
            }
            return false;
        }
        // Caso o campo seja numerico (ex: "active": 0 ou "id": 123456)
        if (std::isdigit(static_cast<unsigned char>(text[p]))) {
            size_t numStart = p;
            while (p < endPos && (std::isdigit(static_cast<unsigned char>(text[p])) || text[p] == '-')) ++p;
            out = text.substr(numStart, p - numStart);
            return true;
        }
        pos = found + needle.size();
    }
    return false;
}

// Extrai os objetos individuais {...} de dentro do array JSON "accounts": [ ... ]
std::vector<std::pair<size_t, size_t>> findAccountsObjects(const std::string& text)
{
    std::vector<std::pair<size_t, size_t>> objs;
    size_t keyPos = text.find("\"accounts\"");
    if (keyPos == std::string::npos) return objs;

    size_t arrStart = text.find('[', keyPos);
    if (arrStart == std::string::npos) return objs;

    bool inString = false;
    int braceDepth = 0;
    size_t objStart = std::string::npos;

    for (size_t i = arrStart + 1; i < text.size(); ++i) {
        char c = text[i];
        if (inString) {
            if (c == '\\') {
                ++i;
            } else if (c == '"') {
                inString = false;
            }
            continue;
        }
        if (c == '"') {
            inString = true;
            continue;
        }
        if (c == '{') {
            if (braceDepth == 0) objStart = i;
            ++braceDepth;
        } else if (c == '}') {
            --braceDepth;
            if (braceDepth == 0 && objStart != std::string::npos) {
                objs.emplace_back(objStart, i + 1);
                objStart = std::string::npos;
            }
        } else if (c == ']' && braceDepth == 0) {
            break;
        }
    }
    return objs;
}

void fillFieldsFromJsonSlice(const std::string& text, size_t s, size_t e, CardsNxAccount& acc)
{
    const char* tokenKeys[] = {"token", "discord_token", "user_token", "access_token", "auth_token"};
    for (const char* k : tokenKeys) {
        std::string v;
        if (extractJsonStringField(text, s, e, k, v) && !v.empty() && v != "null") {
            acc.token = v;
            break;
        }
    }

    const char* idKeys[] = {"user_id", "id", "discord_id"};
    for (const char* k : idKeys) {
        std::string v;
        if (extractJsonStringField(text, s, e, k, v) && !v.empty()) {
            acc.userId = v;
            break;
        }
    }

    std::string v;
    if (extractJsonStringField(text, s, e, "global_name", v) && !v.empty()) acc.globalName = v;
    if (extractJsonStringField(text, s, e, "username", v) && !v.empty()) acc.username = v;
    if (extractJsonStringField(text, s, e, "discriminator", v) && !v.empty()) acc.discriminator = v;
    if (extractJsonStringField(text, s, e, "avatar", v) && !v.empty()) acc.avatar = v;
    if (extractJsonStringField(text, s, e, "webhook_url", v) && !v.empty()) acc.webhookUrl = v;
    else if (extractJsonStringField(text, s, e, "webhook", v) && !v.empty()) acc.webhookUrl = v;
}

// Parser de linhas chave=valor ou chave: valor (INI / CFG / TXT)
void fillFieldsFromKeyValueText(const std::string& text, CardsNxAccount& acc)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        std::string line = trimString(text.substr(pos, nl - pos));
        pos = nl + 1;

        if (line.empty() || line[0] == '#' || line[0] == ';' || line[0] == '[') continue;

        size_t sep = line.find('=');
        if (sep == std::string::npos) sep = line.find(':');
        if (sep == std::string::npos) continue;

        std::string key = toLowerCopy(trimString(line.substr(0, sep)));
        std::string val = trimString(line.substr(sep + 1));

        // Remove aspas e virgula final se vier de trecho JSON-like
        if (!val.empty() && val.back() == ',') val.pop_back();
        val = trimString(val);
        if (val.size() >= 2 && ((val.front() == '"' && val.back() == '"') || (val.front() == '\'' && val.back() == '\''))) {
            val = val.substr(1, val.size() - 2);
        }
        if (val.empty() || val == "null") continue;

        if ((key == "token" || key == "discord_token" || key == "user_token" || key == "access_token" || key == "auth_token") && acc.token.empty()) {
            acc.token = val;
        } else if ((key == "user_id" || key == "discord_id" || key == "id") && acc.userId.empty()) {
            acc.userId = val;
        } else if (key == "username" && acc.username.empty()) {
            acc.username = val;
        } else if (key == "global_name" && acc.globalName.empty()) {
            acc.globalName = val;
        } else if (key == "discriminator" && acc.discriminator.empty()) {
            acc.discriminator = val;
        } else if (key == "avatar" && acc.avatar.empty()) {
            acc.avatar = val;
        } else if ((key == "webhook_url" || key == "webhook") && acc.webhookUrl.empty()) {
            acc.webhookUrl = val;
        }
    }
}

bool tryParseCandidateFile(const std::string& path, CardsNxAccount& out)
{
    std::string content;
    if (!readFileLimited(path, content)) return false;

    // 1. Formato oficial do CardsNX / SwitchCord: { "active": "...", "accounts": [ { id, username, global_name, avatar, token } ] }
    auto accObjs = findAccountsObjects(content);
    if (!accObjs.empty()) {
        std::string activeKey;
        extractJsonStringField(content, 0, content.size(), "active", activeKey);

        CardsNxAccount firstValid;
        for (size_t idx = 0; idx < accObjs.size(); ++idx) {
            CardsNxAccount cand;
            fillFieldsFromJsonSlice(content, accObjs[idx].first, accObjs[idx].second, cand);
            if (cand.token.empty() && cand.webhookUrl.empty()) continue;

            if (!firstValid.found) {
                firstValid = cand;
                firstValid.found = true;
            }
            // Seleciona a conta correspondente ao campo "active" (por id, username ou indice)
            if (!activeKey.empty() &&
                (cand.userId == activeKey || cand.username == activeKey || std::to_string(idx) == activeKey)) {
                out = cand;
                out.found = true;
                out.sourceFile = path;
                return true;
            }
        }
        if (firstValid.found) {
            out = firstValid;
            out.sourceFile = path;
            return true;
        }
    }

    // 2. JSON simples ou aninhado generico
    CardsNxAccount cand;
    if (content.find('{') != std::string::npos) {
        fillFieldsFromJsonSlice(content, 0, content.size(), cand);
    }

    // 3. Fallback para INI / CFG / TXT (chave=valor ou chave: valor)
    if (cand.token.empty() && cand.webhookUrl.empty()) {
        fillFieldsFromKeyValueText(content, cand);
    }

    if (!cand.token.empty() || !cand.webhookUrl.empty()) {
        out = cand;
        out.found = true;
        out.sourceFile = path;
        return true;
    }
    return false;
}

void addUniquePath(std::vector<std::string>& list, const std::string& path)
{
    if (std::find(list.begin(), list.end(), path) == list.end()) {
        list.push_back(path);
    }
}

void collectDirCandidates(const std::string& dirPath, std::vector<std::string>& files, int depth)
{
    if (depth > 1) return;
    DIR* dir = opendir(dirPath.c_str());
    if (!dir) return;

    int count = 0;
    struct dirent* ent = nullptr;
    while ((ent = readdir(dir)) != nullptr && count < kMaxFilesPerDir) {
        std::string name = ent->d_name;
        if (name == "." || name == "..") continue;

        std::string full = dirPath;
        if (!full.empty() && full.back() != '/') full.push_back('/');
        full += name;

        struct stat st{};
        if (stat(full.c_str(), &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            std::string low = toLowerCopy(name);
            // Desce apenas 1 nivel em subpastas relevantes para nunca travar o SD
            if (depth < 1 && (low.find("discord") != std::string::npos ||
                              low.find("card") != std::string::npos ||
                              low.find("auth") != std::string::npos ||
                              low.find("account") != std::string::npos)) {
                collectDirCandidates(full, files, depth + 1);
            }
        } else if (S_ISREG(st.st_mode) && hasSupportedExt(name)) {
            addUniquePath(files, full);
            ++count;
        }
    }
    closedir(dir);
}

}  // namespace

std::string CardsNxAccount::displayName() const
{
    if (!globalName.empty()) return globalName;
    if (!username.empty()) {
        if (!discriminator.empty() && discriminator != "0") {
            return username + "#" + discriminator;
        }
        return username;
    }
    if (!userId.empty()) return "ID " + userId;
    return "";
}

std::string CardsNxAccount::safeUiSummary() const
{
    if (!found) {
        return statusNote.empty() ? "CardsNX: Nao encontrado / Sem sessao" : statusNote;
    }
    if (!username.empty()) {
        return "CardsNX: Conectado (@" + username + ")";
    }
    if (!globalName.empty()) {
        return "CardsNX: Conectado (" + globalName + ")";
    }
    if (!token.empty()) {
        return "CardsNX: Token encontrado (" + maskSecret(token) + ")";
    }
    if (!webhookUrl.empty()) {
        return "CardsNX: Webhook encontrado no SD";
    }
    return "CardsNX: Sessao parcial encontrada";
}

CardsNxAccount scanCardsNxDiscordAccount(const std::vector<std::string>& extraScanPaths)
{
    CardsNxAccount result;

    // 1. Testa PRIMEIRO os arquivos oficiais exatos (< 2ms, zero varredura de diretorios se encontrar!)
    const char* exactFiles[] = {
        "sdmc:/config/CardsNX/discord.json",
        "sdmc:/config/CardsNX/discord.json.bak",
        "sdmc:/switch/SwitchCord/accounts.json",
        "sdmc:/config/HomeNX/discord.json",
        "sdmc:/switch/CardsNX/discord.json",
        "sdmc:/switch/SwitchU/discord.json",
        "sdmc:/CardsNX/discord.json"
    };

    for (const char* f : exactFiles) {
        if (tryParseCandidateFile(f, result)) {
            result.statusNote = result.safeUiSummary();
            return result;
        }
    }

    // 2. Se o usuario informou arquivos diretos em cardsnx_scan_paths, testa antes de abrir pastas
    std::vector<std::string> dirsToScan;
    const char* defaultDirs[] = {
        "sdmc:/config/CardsNX",
        "sdmc:/config/HomeNX",
        "sdmc:/switch/CardsNX",
        "sdmc:/switch/SwitchU",
        "sdmc:/CardsNX"
    };
    for (const char* d : defaultDirs) {
        addUniquePath(dirsToScan, d);
    }
    for (const auto& p : extraScanPaths) {
        if (p.empty()) continue;
        if (hasSupportedExt(p)) {
            if (tryParseCandidateFile(p, result)) {
                result.statusNote = result.safeUiSummary();
                return result;
            }
        } else {
            addUniquePath(dirsToScan, p);
        }
    }

    // 3. Fallback: varredura rasa (profundidade <= 1, max 16 arquivos/pasta)
    std::vector<std::string> candidateFiles;
    for (const auto& dir : dirsToScan) {
        collectDirCandidates(dir, candidateFiles, 0);
    }

    for (const auto& file : candidateFiles) {
        if (tryParseCandidateFile(file, result)) {
            result.statusNote = result.safeUiSummary();
            return result;
        }
    }

    result.found = false;
    result.statusNote = "CardsNX: Nao encontrado / Sem sessao";
    return result;
}

}  // namespace sp
