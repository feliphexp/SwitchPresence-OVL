#include "ws_client.hpp"

#include <curl/curl.h>
#include <poll.h>
#include <switch.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace sp {

namespace {

constexpr size_t kMaxFullBuffer = 8192;
constexpr size_t kHeadKeepBytes = 1024;
constexpr size_t kTailKeepBytes = 512;

uint64_t nowMs()
{
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

void fillRandomBytes(uint8_t* out, size_t len)
{
    if (R_SUCCEEDED(csrngGetRandomBytes(out, len))) {
        return;
    }
    uint64_t seed = armGetSystemTick() ^ 0x9E3779B97F4A7C15ULL;
    for (size_t i = 0; i < len; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 7;
        seed ^= seed << 17;
        out[i] = static_cast<uint8_t>(seed & 0xFF);
    }
}

std::string base64Encode(const uint8_t* data, size_t len)
{
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
        if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
        out.push_back(kTable[(v >> 18) & 0x3F]);
        out.push_back(kTable[(v >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kTable[(v >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kTable[v & 0x3F] : '=');
    }
    return out;
}

}  // namespace

WsClient::~WsClient()
{
    close();
}

void WsClient::close()
{
    if (curl_) {
        if (open_ && !closeSent_) {
            sendClose(1000);
        }
        curl_easy_cleanup(static_cast<CURL*>(curl_));
        curl_ = nullptr;
    }
    sockfd_ = -1;
    open_ = false;
    closeSent_ = false;
    rxBuf_.clear();
    rxPos_ = 0;
}

bool WsClient::connect(const std::string& host, int port, const std::string& path, std::string& errOut)
{
    close();

    CURL* c = curl_easy_init();
    if (!c) {
        errOut = "curl_easy_init falhou";
        return false;
    }
    curl_ = c;

    char urlBuf[256];
    std::snprintf(urlBuf, sizeof(urlBuf), "%s://%s:%d/", (port == 80) ? "http" : "https", host.c_str(), port);

    curl_easy_setopt(c, CURLOPT_URL, urlBuf);
    curl_easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
    curl_easy_setopt(c, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);

    CURLcode rc = curl_easy_perform(c);
    if (rc != CURLE_OK) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "TLS connect erro (%d)", static_cast<int>(rc));
        errOut = buf;
        close();
        return false;
    }

    curl_socket_t sock = CURL_SOCKET_BAD;
    rc = curl_easy_getinfo(c, CURLINFO_ACTIVESOCKET, &sock);
    if (rc != CURLE_OK || sock == CURL_SOCKET_BAD) {
        errOut = "Socket ativo invalido";
        close();
        return false;
    }
    sockfd_ = static_cast<int>(sock);

    uint8_t keyRaw[16];
    fillRandomBytes(keyRaw, sizeof(keyRaw));
    std::string wsKey = base64Encode(keyRaw, sizeof(keyRaw));

    std::string req;
    req.reserve(512);
    req += "GET " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Upgrade: websocket\r\n";
    req += "Connection: Upgrade\r\n";
    req += "Sec-WebSocket-Key: " + wsKey + "\r\n";
    req += "Sec-WebSocket-Version: 13\r\n";
    req += "Origin: https://discord.com\r\n";
    req += "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36\r\n\r\n";

    if (!sendRawAll(reinterpret_cast<const uint8_t*>(req.data()), req.size(), 8000)) {
        errOut = "Falha envio HTTP Upgrade";
        close();
        return false;
    }

    // Le cabecalho HTTP 101 Switching Protocols
    std::string hdr;
    hdr.reserve(1024);
    uint64_t deadline = nowMs() + 8000;
    size_t hdrEnd = std::string::npos;

    while (nowMs() < deadline && hdr.size() < 4096) {
        uint8_t tmp[512];
        int rem = static_cast<int>(deadline - nowMs());
        if (rem < 50) rem = 50;
        int n = recvRawSome(tmp, sizeof(tmp), rem);
        if (n < 0) {
            errOut = "Conexao encerrada no handshake";
            close();
            return false;
        }
        if (n == 0) continue;
        hdr.append(reinterpret_cast<const char*>(tmp), static_cast<size_t>(n));
        hdrEnd = hdr.find("\r\n\r\n");
        if (hdrEnd != std::string::npos) break;
    }

    if (hdrEnd == std::string::npos || hdr.find(" 101 ") == std::string::npos) {
        errOut = "Handshake WebSocket rejeitado";
        close();
        return false;
    }

    // Guarda bytes extras ja recebidos apos o cabecalho HTTP 101
    if (hdrEnd + 4 < hdr.size()) {
        rxBuf_.assign(hdr.data() + hdrEnd + 4, hdr.size() - (hdrEnd + 4));
        rxPos_ = 0;
    }

    open_ = true;
    return true;
}

bool WsClient::sendRawAll(const uint8_t* data, size_t len, int timeoutMs)
{
    if (!curl_ || sockfd_ < 0) return false;
    size_t sentTotal = 0;
    uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);

    while (sentTotal < len) {
        size_t sentNow = 0;
        CURLcode rc = curl_easy_send(static_cast<CURL*>(curl_), data + sentTotal, len - sentTotal, &sentNow);
        if (rc == CURLE_OK) {
            sentTotal += sentNow;
            continue;
        }
        if (rc == CURLE_AGAIN) {
            uint64_t cur = nowMs();
            if (cur >= deadline) return false;
            struct pollfd pfd{};
            pfd.fd = sockfd_;
            pfd.events = POLLOUT;
            int waitMs = static_cast<int>(std::min<uint64_t>(deadline - cur, 250));
            int pr = poll(&pfd, 1, waitMs);
            if (pr < 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

int WsClient::recvRawSome(uint8_t* dst, size_t maxLen, int timeoutMs)
{
    if (!curl_ || sockfd_ < 0) return -1;

    // 1. Primeiro drena o buffer residual do handshake/leitura anterior
    if (rxPos_ < rxBuf_.size()) {
        size_t avail = rxBuf_.size() - rxPos_;
        size_t take = std::min(avail, maxLen);
        std::memcpy(dst, rxBuf_.data() + rxPos_, take);
        rxPos_ += take;
        if (rxPos_ >= rxBuf_.size()) {
            rxBuf_.clear();
            rxPos_ = 0;
        }
        return static_cast<int>(take);
    }

    // 2. Tenta leitura direta (SSL pode ja ter dados descriptografados em buffer interno)
    size_t nread = 0;
    CURLcode rc = curl_easy_recv(static_cast<CURL*>(curl_), dst, maxLen, &nread);
    if (rc == CURLE_OK) {
        return (nread == 0) ? -1 : static_cast<int>(nread);
    }
    if (rc != CURLE_AGAIN) {
        return -1;
    }

    if (timeoutMs <= 0) return 0;

    // 3. Aguarda dados no socket via poll()
    struct pollfd pfd{};
    pfd.fd = sockfd_;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, timeoutMs);
    if (pr < 0) return -1;
    if (pr == 0) return 0;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
        // Ainda tenta ler dados pendentes (ex: frame CLOSE) antes de falhar
        nread = 0;
        rc = curl_easy_recv(static_cast<CURL*>(curl_), dst, maxLen, &nread);
        if (rc == CURLE_OK && nread > 0) return static_cast<int>(nread);
        return -1;
    }

    nread = 0;
    rc = curl_easy_recv(static_cast<CURL*>(curl_), dst, maxLen, &nread);
    if (rc == CURLE_OK) {
        return (nread == 0) ? -1 : static_cast<int>(nread);
    }
    if (rc == CURLE_AGAIN) return 0;
    return -1;
}

bool WsClient::readExact(uint8_t* dst, size_t len, int timeoutMs)
{
    size_t got = 0;
    uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);
    while (got < len) {
        uint64_t cur = nowMs();
        if (cur >= deadline) return false;
        int waitMs = static_cast<int>(std::min<uint64_t>(deadline - cur, 500));
        int n = recvRawSome(dst + got, len - got, waitMs);
        if (n < 0) return false;
        got += static_cast<size_t>(n);
    }
    return true;
}

bool WsClient::drainAndCapture(uint64_t totalLen, std::string& headOut, std::string& tailOut, bool& truncatedOut, int timeoutMs)
{
    uint64_t remaining = totalLen;
    uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);

    if (totalLen <= kMaxFullBuffer && !truncatedOut && headOut.size() + totalLen <= kMaxFullBuffer) {
        size_t oldSize = headOut.size();
        headOut.resize(oldSize + static_cast<size_t>(totalLen));
        if (!readExact(reinterpret_cast<uint8_t*>(&headOut[oldSize]), static_cast<size_t>(totalLen), timeoutMs)) {
            return false;
        }
        return true;
    }

    truncatedOut = true;
    uint8_t chunk[2048];
    while (remaining > 0) {
        uint64_t cur = nowMs();
        if (cur >= deadline) return false;
        size_t want = static_cast<size_t>(std::min<uint64_t>(remaining, sizeof(chunk)));
        int waitMs = static_cast<int>(std::min<uint64_t>(deadline - cur, 1000));
        int n = recvRawSome(chunk, want, waitMs);
        if (n < 0) return false;
        if (n == 0) continue;

        size_t got = static_cast<size_t>(n);
        if (headOut.size() < kHeadKeepBytes) {
            size_t add = std::min(got, kHeadKeepBytes - headOut.size());
            headOut.append(reinterpret_cast<const char*>(chunk), add);
        }

        // Mantem os ultimos kTailKeepBytes bytes (onde o Discord geralmente coloca "s":<seq>,"t":"READY")
        if (got >= kTailKeepBytes) {
            tailOut.assign(reinterpret_cast<const char*>(chunk + got - kTailKeepBytes), kTailKeepBytes);
        } else {
            if (tailOut.size() + got > kTailKeepBytes) {
                size_t drop = (tailOut.size() + got) - kTailKeepBytes;
                tailOut.erase(0, drop);
            }
            tailOut.append(reinterpret_cast<const char*>(chunk), got);
        }

        remaining -= got;
    }
    return true;
}

bool WsClient::sendFrame(uint8_t opcode, const uint8_t* payload, size_t len)
{
    if (!open_) return false;
    std::vector<uint8_t> frame;
    frame.reserve(len + 14);
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0F)));

    if (len < 126) {
        frame.push_back(static_cast<uint8_t>(0x80 | len));
    } else if (len <= 0xFFFF) {
        frame.push_back(static_cast<uint8_t>(0x80 | 126));
        frame.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
        frame.push_back(static_cast<uint8_t>(len & 0xFF));
    } else {
        frame.push_back(static_cast<uint8_t>(0x80 | 127));
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<uint8_t>((static_cast<uint64_t>(len) >> shift) & 0xFF));
        }
    }

    uint8_t mask[4];
    fillRandomBytes(mask, 4);
    frame.insert(frame.end(), mask, mask + 4);

    size_t start = frame.size();
    frame.resize(start + len);
    for (size_t i = 0; i < len; ++i) {
        frame[start + i] = payload[i] ^ mask[i & 3];
    }

    return sendRawAll(frame.data(), frame.size(), 5000);
}

bool WsClient::sendText(const std::string& payload)
{
    return sendFrame(0x1, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
}

bool WsClient::sendPong(const std::string& payload)
{
    return sendFrame(0xA, reinterpret_cast<const uint8_t*>(payload.data()), payload.size());
}

void WsClient::sendClose(uint16_t code)
{
    if (!open_ || closeSent_) return;
    closeSent_ = true;
    uint8_t body[2] = { static_cast<uint8_t>((code >> 8) & 0xFF), static_cast<uint8_t>(code & 0xFF) };
    sendFrame(0x8, body, 2);
}

WsPollStatus WsClient::pollMessage(int timeoutMs, std::string& outHead, std::string& outTail, bool& outTruncated, uint16_t& outCloseCode)
{
    outHead.clear();
    outTail.clear();
    outTruncated = false;
    outCloseCode = 0;

    if (!open_) return WsPollStatus::Closed;

    bool inMessage = false;
    while (true) {
        uint8_t hdr[2];
        int firstTimeout = inMessage ? 10000 : timeoutMs;
        int n = recvRawSome(&hdr[0], 1, firstTimeout);
        if (n == 0) {
            return inMessage ? WsPollStatus::Error : WsPollStatus::NoData;
        }
        if (n < 0) {
            open_ = false;
            return WsPollStatus::Closed;
        }
        if (!readExact(&hdr[1], 1, 5000)) {
            open_ = false;
            return WsPollStatus::Error;
        }

        bool fin = (hdr[0] & 0x80) != 0;
        uint8_t opcode = hdr[0] & 0x0F;
        bool masked = (hdr[1] & 0x80) != 0;
        uint64_t payLen = hdr[1] & 0x7F;

        if (payLen == 126) {
            uint8_t ext[2];
            if (!readExact(ext, 2, 5000)) { open_ = false; return WsPollStatus::Error; }
            payLen = (static_cast<uint64_t>(ext[0]) << 8) | ext[1];
        } else if (payLen == 127) {
            uint8_t ext[8];
            if (!readExact(ext, 8, 5000)) { open_ = false; return WsPollStatus::Error; }
            payLen = 0;
            for (int i = 0; i < 8; ++i) payLen = (payLen << 8) | ext[i];
        }

        uint8_t maskKey[4] = {0, 0, 0, 0};
        if (masked) {
            if (!readExact(maskKey, 4, 5000)) { open_ = false; return WsPollStatus::Error; }
        }

        // Control frames (PING / PONG / CLOSE)
        if (opcode >= 0x8) {
            std::string ctrl;
            if (payLen > 0 && payLen <= 256) {
                ctrl.resize(static_cast<size_t>(payLen));
                if (!readExact(reinterpret_cast<uint8_t*>(&ctrl[0]), static_cast<size_t>(payLen), 5000)) {
                    open_ = false;
                    return WsPollStatus::Error;
                }
                if (masked) {
                    for (size_t i = 0; i < ctrl.size(); ++i) ctrl[i] ^= maskKey[i & 3];
                }
            } else if (payLen > 256) {
                std::string dummyH, dummyT;
                bool dummyTr = true;
                if (!drainAndCapture(payLen, dummyH, dummyT, dummyTr, 5000)) {
                    open_ = false;
                    return WsPollStatus::Error;
                }
            }

            if (opcode == 0x9) {  // PING -> PONG
                sendPong(ctrl);
                continue;
            }
            if (opcode == 0xA) {  // PONG
                continue;
            }
            if (opcode == 0x8) {  // CLOSE
                if (ctrl.size() >= 2) {
                    outCloseCode = (static_cast<uint16_t>(static_cast<uint8_t>(ctrl[0])) << 8) |
                                   static_cast<uint16_t>(static_cast<uint8_t>(ctrl[1]));
                }
                sendClose(1000);
                open_ = false;
                return WsPollStatus::Closed;
            }
            continue;
        }

        // Data frame (TEXT 0x1, BINARY 0x2, CONTINUATION 0x0)
        if (payLen > 0) {
            if (!drainAndCapture(payLen, outHead, outTail, outTruncated, 15000)) {
                open_ = false;
                return WsPollStatus::Error;
            }
        }
        inMessage = true;
        if (fin) {
            return WsPollStatus::Message;
        }
    }
}

}  // namespace sp
