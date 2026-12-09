#pragma once

#include <cstdio>
#include <string>

namespace sp {

// Escapa caracteres especiais para embutir strings com seguranca em JSON sem libs pesadas
inline std::string jsonEscape(const std::string& input)
{
    std::string out;
    out.reserve(input.size() + 16);
    for (unsigned char c : input) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

// Mascara um token para exibicao segura (nunca expoe o segredo completo)
inline std::string maskSecret(const std::string& token)
{
    if (token.empty()) return "(vazio)";
    if (token.size() <= 8) return "****";
    return token.substr(0, 4) + "..." + token.substr(token.size() - 4);
}

// Trunca texto longo para caber nos limites horizontais do Tesla Overlay (~448px)
inline std::string truncateUi(const std::string& text, size_t maxChars)
{
    if (text.size() <= maxChars) return text;
    if (maxChars <= 3) return text.substr(0, maxChars);
    return text.substr(0, maxChars - 3) + "...";
}

inline std::string trimString(const std::string& s)
{
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

}  // namespace sp
