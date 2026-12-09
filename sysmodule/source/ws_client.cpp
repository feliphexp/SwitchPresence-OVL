#include "ws_client.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace sp {

namespace {

constexpr size_t kMaxFullBuffer = 8192;
constexpr size_t kHeadKeepBytes = 1024;
constexpr size_t kTailKeepBytes = 512;

// Codigos SSL nativos do Horizon OS (Module_Ssl = 123)
constexpr Result kSslWouldBlock = MAKERESULT(123, 204);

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

// Fallback DNS UDP direto (registro A IPv4) caso sfdnsres falhe por qualquer motivo
bool resolveIpv4ViaUdpDns(const std::string& host, const char* dnsServerIp, struct in_addr& outAddr)
{
    uint8_t query[256];
    std::memset(query, 0, sizeof(query));
    uint16_t txId = static_cast<uint16_t>(armGetSystemTick() & 0xFFFF);
    query[0] = static_cast<uint8_t>(txId >> 8);
    query[1] = static_cast<uint8_t>(txId & 0xFF);
    query[2] = 0x01;  // Standard query + recursion desired
    query[5] = 0x01;  // QDCOUNT = 1

    size_t pos = 12;
    size_t start = 0;
    while (start < host.size()) {
        size_t dot = host.find('.', start);
        if (dot == std::string::npos) dot = host.size();
        size_t labelLen = dot - start;
        if (labelLen == 0 || labelLen > 63 || pos + 1 + labelLen + 6 >= sizeof(query)) return false;
        query[pos++] = static_cast<uint8_t>(labelLen);
        std::memcpy(query + pos, host.data() + start, labelLen);
        pos += labelLen;
        start = dot + 1;
    }
    query[pos++] = 0x00;  // End of QNAME
    query[pos++] = 0x00; query[pos++] = 0x01;  // QTYPE = A
    query[pos++] = 0x00; query[pos++] = 0x01;  // QCLASS = IN

    int udp = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (udp < 0) return false;
    int uflags = fcntl(udp, F_GETFL, 0);
    fcntl(udp, F_SETFL, uflags | O_NONBLOCK);

    struct sockaddr_in srv{};
    srv.sin_family = AF_INET;
    srv.sin_port = htons(53);
    if (inet_pton(AF_INET, dnsServerIp, &srv.sin_addr) != 1) {
        ::close(udp);
        return false;
    }

    if (::sendto(udp, query, pos, 0, reinterpret_cast<struct sockaddr*>(&srv), sizeof(srv)) < 0) {
        ::close(udp);
        return false;
    }

    struct pollfd pfd{};
    pfd.fd = udp;
    pfd.events = POLLIN;
    if (poll(&pfd, 1, 2500) <= 0) {
        ::close(udp);
        return false;
    }

    uint8_t resp[512];
    ssize_t rlen = ::recvfrom(udp, resp, sizeof(resp), 0, nullptr, nullptr);
    ::close(udp);
    if (rlen < 12) return false;

    uint16_t anCount = (static_cast<uint16_t>(resp[6]) << 8) | resp[7];
    if (anCount == 0) return false;

    // Pula header (12) + secao Question
    size_t p = 12;
    while (p < static_cast<size_t>(rlen) && resp[p] != 0) {
        if ((resp[p] & 0xC0) == 0xC0) { p += 2; goto q_done; }
        p += 1 + resp[p];
    }
    ++p;  // null byte
q_done:
    p += 4;  // QTYPE + QCLASS

    for (uint16_t i = 0; i < anCount && p + 12 <= static_cast<size_t>(rlen); ++i) {
        if ((resp[p] & 0xC0) == 0xC0) {
            p += 2;
        } else {
            while (p < static_cast<size_t>(rlen) && resp[p] != 0) p += 1 + resp[p];
            ++p;
        }
        if (p + 10 > static_cast<size_t>(rlen)) break;
        uint16_t rtype = (static_cast<uint16_t>(resp[p]) << 8) | resp[p + 1];
        uint16_t rdlen = (static_cast<uint16_t>(resp[p + 8]) << 8) | resp[p + 9];
        p += 10;
        if (p + rdlen > static_cast<size_t>(rlen)) break;
        if (rtype == 1 && rdlen == 4) {  // A record (IPv4)
            std::memcpy(&outAddr.s_addr, resp + p, 4);
            return true;
        }
        p += rdlen;
    }
    return false;
}

}  // namespace

WsClient::~WsClient()
{
    close();
}

void WsClient::close()
{
    if (open_ && !closeSent_) {
        sendClose(1000);
    }
    open_ = false;
    closeSent_ = false;

    if (sslConnOpen_) {
        sslConnectionClose(&sslConn_);
        sslConnOpen_ = false;
    }
    if (sslCtxOpen_) {
        sslContextClose(&sslCtx_);
        sslCtxOpen_ = false;
    }
    if (sockfd_ >= 0) {
        ::close(sockfd_);
        sockfd_ = -1;
    }

    rxBuf_.clear();
    rxPos_ = 0;
}

bool WsClient::connect(const std::string& host, int port, const std::string& path, std::string& errOut,
                       StepCallback stepCb, void* stepCtx)
{
    close();

    auto reportStep = [&](const char* msg) {
        if (stepCb) stepCb(msg, stepCtx);
    };

    // 1. Resolve DNS: tenta UDP direto (1.1.1.1 / 8.8.8.8, ~20ms com timeout rigido) primeiro,
    // depois fallback para getaddrinfo (sfdnsres com SM ativo).
    reportStep("1/5 Resolvendo DNS...");
    struct sockaddr_in targetAddr{};
    targetAddr.sin_family = AF_INET;
    targetAddr.sin_port = htons(static_cast<uint16_t>(port));
    bool resolved = false;
    int lastGaiRc = 0;

    if (resolveIpv4ViaUdpDns(host, "1.1.1.1", targetAddr.sin_addr) ||
        resolveIpv4ViaUdpDns(host, "8.8.8.8", targetAddr.sin_addr)) {
        resolved = true;
    }

    if (!resolved) {
        bool smForDns = R_SUCCEEDED(smInitialize());
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;

        char portStr[16];
        std::snprintf(portStr, sizeof(portStr), "%d", port);

        struct addrinfo* res = nullptr;
        lastGaiRc = getaddrinfo(host.c_str(), portStr, &hints, &res);
        if (lastGaiRc == 0 && res && res->ai_addr && res->ai_addrlen >= sizeof(struct sockaddr_in)) {
            std::memcpy(&targetAddr, res->ai_addr, sizeof(struct sockaddr_in));
            resolved = true;
        }
        if (res) freeaddrinfo(res);
        if (smForDns) smExit();
    }

    if (!resolved) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "DNS falhou (%d)", lastGaiRc);
        errOut = buf;
        return false;
    }

    // 2. Abre TCP com timeout nao-bloqueante (8s)
    reportStep("2/5 Conectando TCP...");
    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        errOut = "socket() falhou";
        return false;
    }

    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int crc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&targetAddr), sizeof(targetAddr));

    if (crc < 0 && errno != EINPROGRESS) {
        ::close(fd);
        errOut = "TCP connect falhou";
        return false;
    }

    if (crc < 0) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int pr = poll(&pfd, 1, 8000);
        int soErr = 0;
        socklen_t soLen = sizeof(soErr);
        if (pr <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) != 0 || soErr != 0) {
            ::close(fd);
            errOut = "TCP timeout/recusado";
            return false;
        }
    }

    sockfd_ = fd;

    // 3. Cria contexto e conexao TLS nativa do Switch (exata ordem do switch-curl libnx backend)
    reportStep("3/5 Handshake TLS...");
    Result rc = sslCreateContext(&sslCtx_, SslVersion_Auto);
    if (R_FAILED(rc)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sslCreateContext 0x%X", static_cast<unsigned int>(rc));
        errOut = buf;
        close();
        return false;
    }
    sslCtxOpen_ = true;

    rc = sslContextCreateConnection(&sslCtx_, &sslConn_);
    if (R_FAILED(rc)) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "sslCreateConn 0x%X", static_cast<unsigned int>(rc));
        errOut = buf;
        close();
        return false;
    }
    sslConnOpen_ = true;

    sslConnectionSetOption(&sslConn_, SslOptionType_DoNotCloseSocket, true);

    int outFd = socketSslConnectionSetSocketDescriptor(&sslConn_, sockfd_);
    if (outFd < 0 && errno != ENOENT) {
        errOut = "sslSetSocket falhou";
        close();
        return false;
    }

    rc = sslConnectionSetHostName(&sslConn_, host.c_str(), static_cast<u32>(host.size()));
    if (R_FAILED(rc)) {
        errOut = "sslSetHostName falhou";
        close();
        return false;
    }

    sslConnectionSetOption(&sslConn_, SslOptionType_SkipDefaultVerify, true);
    sslConnectionSetVerifyOption(&sslConn_, 0);
    sslConnectionSetSessionCacheMode(&sslConn_, SslSessionCacheMode_None);
    sslConnectionSetIoMode(&sslConn_, SslIoMode_NonBlocking);

    // 4. TLS Handshake (ate 10s)
    uint64_t hsDeadline = nowMs() + 10000;
    while (true) {
        rc = sslConnectionDoHandshake(&sslConn_, nullptr, nullptr, nullptr, 0);
        if (R_SUCCEEDED(rc)) break;
        if (R_VALUE(rc) == kSslWouldBlock) {
            if (nowMs() >= hsDeadline) {
                errOut = "TLS handshake timeout";
                close();
                return false;
            }
            struct pollfd pfd{};
            pfd.fd = sockfd_;
            pfd.events = POLLIN | POLLOUT;
            poll(&pfd, 1, 100);
            svcSleepThread(5'000'000ULL);
            continue;
        }
        char buf[64];
        std::snprintf(buf, sizeof(buf), "TLS handshake 0x%X", static_cast<unsigned int>(rc));
        errOut = buf;
        close();
        return false;
    }

    // 5. Envia HTTP/1.1 Upgrade WebSocket
    reportStep("4/5 Upgrade WebSocket...");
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

    // 6. Le HTTP 101 Switching Protocols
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

    if (hdrEnd + 4 < hdr.size()) {
        rxBuf_.assign(hdr.data() + hdrEnd + 4, hdr.size() - (hdrEnd + 4));
        rxPos_ = 0;
    }

    open_ = true;
    return true;
}

bool WsClient::sendRawAll(const uint8_t* data, size_t len, int timeoutMs)
{
    if (!sslConnOpen_ || sockfd_ < 0) return false;
    size_t sentTotal = 0;
    uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);

    while (sentTotal < len) {
        u32 written = 0;
        Result rc = sslConnectionWrite(&sslConn_, data + sentTotal, static_cast<u32>(len - sentTotal), &written);
        if (R_SUCCEEDED(rc)) {
            if (written == 0) return false;
            sentTotal += written;
            continue;
        }
        if (R_VALUE(rc) == kSslWouldBlock) {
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
    if (!sslConnOpen_ || sockfd_ < 0) return -1;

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

    // 1. Tenta ler direto (caso ja haja bytes descriptografados no buffer interno do ssl:s)
    u32 nread = 0;
    Result rc = sslConnectionRead(&sslConn_, dst, static_cast<u32>(maxLen), &nread);
    if (R_SUCCEEDED(rc)) {
        return (nread == 0) ? -1 : static_cast<int>(nread);
    }
    if (R_VALUE(rc) != kSslWouldBlock) {
        return -1;
    }

    if (timeoutMs <= 0) return 0;

    // 2. Usa poll() POSIX no sockfd (nunca trata timeout normal como desconexao!)
    struct pollfd pfd{};
    pfd.fd = sockfd_;
    pfd.events = POLLIN;
    int pr = poll(&pfd, 1, timeoutMs);
    if (pr < 0) return -1;
    if (pr == 0) return 0;

    nread = 0;
    rc = sslConnectionRead(&sslConn_, dst, static_cast<u32>(maxLen), &nread);
    if (R_SUCCEEDED(rc)) {
        return (nread == 0) ? -1 : static_cast<int>(nread);
    }
    if (R_VALUE(rc) == kSslWouldBlock) {
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) return -1;
        return 0;
    }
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
        return readExact(reinterpret_cast<uint8_t*>(&headOut[oldSize]), static_cast<size_t>(totalLen), timeoutMs);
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

            if (opcode == 0x9) {
                sendPong(ctrl);
                continue;
            }
            if (opcode == 0xA) {
                continue;
            }
            if (opcode == 0x8) {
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

bool WsClient::httpsPostJson(const std::string& host,
                             int port,
                             const std::string& path,
                             const std::string& authHeader,
                             const std::string& jsonBody,
                             std::string& respBodyOut,
                             int timeoutMs)
{
    respBodyOut.clear();

    struct sockaddr_in targetAddr{};
    targetAddr.sin_family = AF_INET;
    targetAddr.sin_port = htons(static_cast<uint16_t>(port));
    bool resolved = resolveIpv4ViaUdpDns(host, "1.1.1.1", targetAddr.sin_addr) ||
                    resolveIpv4ViaUdpDns(host, "8.8.8.8", targetAddr.sin_addr);
    if (!resolved) {
        bool smOk = R_SUCCEEDED(smInitialize());
        struct addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        char portStr[16];
        std::snprintf(portStr, sizeof(portStr), "%d", port);
        struct addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), portStr, &hints, &res) == 0 && res && res->ai_addr) {
            std::memcpy(&targetAddr, res->ai_addr, sizeof(struct sockaddr_in));
            resolved = true;
        }
        if (res) freeaddrinfo(res);
        if (smOk) smExit();
    }
    if (!resolved) return false;

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    int crc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&targetAddr), sizeof(targetAddr));
    if (crc < 0 && errno != EINPROGRESS) { ::close(fd); return false; }
    if (crc < 0) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        int soErr = 0;
        socklen_t soLen = sizeof(soErr);
        if (poll(&pfd, 1, timeoutMs) <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &soErr, &soLen) != 0 || soErr != 0) {
            ::close(fd);
            return false;
        }
    }

    SslContext ctx{};
    SslConnection conn{};
    bool ctxOpen = false;
    bool connOpen = false;
    auto cleanup = [&]() {
        if (connOpen) sslConnectionClose(&conn);
        if (ctxOpen) sslContextClose(&ctx);
        ::close(fd);
    };

    if (R_FAILED(sslCreateContext(&ctx, SslVersion_Auto))) { cleanup(); return false; }
    ctxOpen = true;
    if (R_FAILED(sslContextCreateConnection(&ctx, &conn))) { cleanup(); return false; }
    connOpen = true;

    sslConnectionSetOption(&conn, SslOptionType_DoNotCloseSocket, true);
    int outFd = socketSslConnectionSetSocketDescriptor(&conn, fd);
    if (outFd < 0 && errno != ENOENT) { cleanup(); return false; }
    if (R_FAILED(sslConnectionSetHostName(&conn, host.c_str(), static_cast<u32>(host.size())))) { cleanup(); return false; }
    sslConnectionSetOption(&conn, SslOptionType_SkipDefaultVerify, true);
    sslConnectionSetVerifyOption(&conn, 0);
    sslConnectionSetSessionCacheMode(&conn, SslSessionCacheMode_None);
    sslConnectionSetIoMode(&conn, SslIoMode_NonBlocking);

    uint64_t deadline = nowMs() + static_cast<uint64_t>(timeoutMs);
    while (true) {
        Result rc = sslConnectionDoHandshake(&conn, nullptr, nullptr, nullptr, 0);
        if (R_SUCCEEDED(rc)) break;
        if (R_VALUE(rc) == kSslWouldBlock) {
            if (nowMs() >= deadline) { cleanup(); return false; }
            struct pollfd pfd{ fd, POLLIN | POLLOUT, 0 };
            poll(&pfd, 1, 100);
            svcSleepThread(5'000'000ULL);
            continue;
        }
        cleanup();
        return false;
    }

    char lenBuf[32];
    std::snprintf(lenBuf, sizeof(lenBuf), "%u", static_cast<unsigned int>(jsonBody.size()));
    std::string req;
    req.reserve(jsonBody.size() + 384);
    req += "POST " + path + " HTTP/1.1\r\n";
    req += "Host: " + host + "\r\n";
    req += "Authorization: " + authHeader + "\r\n";
    req += "Content-Type: application/json\r\n";
    req += "Content-Length: " + std::string(lenBuf) + "\r\n";
    req += "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36\r\n";
    req += "Connection: close\r\n\r\n";
    req += jsonBody;

    size_t sent = 0;
    while (sent < req.size()) {
        u32 w = 0;
        Result rc = sslConnectionWrite(&conn, req.data() + sent, static_cast<u32>(req.size() - sent), &w);
        if (R_SUCCEEDED(rc)) {
            if (w == 0) { cleanup(); return false; }
            sent += w;
        } else if (R_VALUE(rc) == kSslWouldBlock) {
            if (nowMs() >= deadline) { cleanup(); return false; }
            struct pollfd pfd{ fd, POLLOUT, 0 };
            poll(&pfd, 1, 150);
        } else {
            cleanup();
            return false;
        }
    }

    std::string raw;
    raw.reserve(2048);
    uint8_t tmp[512];
    while (nowMs() < deadline && raw.size() < 4096) {
        u32 r = 0;
        Result rc = sslConnectionRead(&conn, tmp, sizeof(tmp), &r);
        if (R_SUCCEEDED(rc)) {
            if (r == 0) break;
            raw.append(reinterpret_cast<const char*>(tmp), r);
        } else if (R_VALUE(rc) == kSslWouldBlock) {
            struct pollfd pfd{ fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, 200);
            if (pr < 0) break;
            if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR))) {
                u32 r2 = 0;
                if (R_SUCCEEDED(sslConnectionRead(&conn, tmp, sizeof(tmp), &r2)) && r2 > 0) {
                    raw.append(reinterpret_cast<const char*>(tmp), r2);
                }
                break;
            }
        } else {
            break;
        }
    }

    cleanup();

    size_t sep = raw.find("\r\n\r\n");
    if (sep == std::string::npos) return false;
    if (raw.find(" 200 ") == std::string::npos && raw.find(" 201 ") == std::string::npos) {
        return false;
    }
    respBodyOut = raw.substr(sep + 4);
    return !respBodyOut.empty();
}

}  // namespace sp
