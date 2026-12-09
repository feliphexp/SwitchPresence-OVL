#include "presence_client.hpp"
#include "json_utils.hpp"

#include <curl/curl.h>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace sp {

namespace {

// Stack enxuta dedicada para a thread libnx (48 KB: seguro para libcurl + mbedTLS + scanner sem estourar heap do ovlloader)
constexpr size_t kWorkerStackSize = 0xC000;
// Prioridade menor que a UI do Tesla (0x2C) para nunca travar renderizacao/input no Core 3
constexpr int kWorkerThreadPrio = 0x3B;

size_t captureErrorWriteCallback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    size_t total = size * nmemb;
    auto* resp = static_cast<std::string*>(userdata);
    if (resp && ptr && resp->size() < 256) {
        size_t take = 256 - resp->size();
        if (total < take) take = total;
        resp->append(static_cast<const char*>(ptr), take);
    }
    return total;
}

std::string extractJsonErrorMessage(const std::string& body)
{
    size_t pos = body.find("\"message\"");
    if (pos == std::string::npos) return "";
    size_t colon = body.find(':', pos + 9);
    if (colon == std::string::npos) return "";
    size_t q1 = body.find('"', colon + 1);
    if (q1 == std::string::npos) return "";
    size_t q2 = body.find('"', q1 + 1);
    if (q2 == std::string::npos || q2 <= q1 + 1) return "";
    return body.substr(q1 + 1, q2 - q1 - 1);
}

int cancelProgressCallback(void* clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow)
{
    (void)dltotal;
    (void)dlnow;
    (void)ultotal;
    (void)ulnow;
    auto* cancelFlag = static_cast<std::atomic<bool>*>(clientp);
    return (cancelFlag && cancelFlag->load()) ? 1 : 0;
}

// Formata timestamp UTC ISO-8601 para embeds do Discord e custom_json
std::string formatIso8601Utc(std::time_t now)
{
    struct tm utcTm{};
    gmtime_r(&now, &utcTm);
    char buf[80];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02dZ",
                  utcTm.tm_year + 1900, utcTm.tm_mon + 1, utcTm.tm_mday,
                  utcTm.tm_hour, utcTm.tm_min, utcTm.tm_sec);
    return std::string(buf);
}

bool isDiscordWebhookUrl(const std::string& url)
{
    return url.find("discord.com/api/webhooks/") != std::string::npos ||
           url.find("discordapp.com/api/webhooks/") != std::string::npos;
}

// Inicializa rede enxuta + csrng + curl/SSL (com SM ativo para bsd:u e ssl:s) sob demanda
struct ScopedNetworkSession {
    bool smOk     = false;
    bool socketOk = false;
    bool csrngOk  = false;
    bool curlOk   = false;
    Result smRc     = 0;
    Result socketRc = 0;
    CURLcode curlRc = CURLE_OK;

    ScopedNetworkSession()
    {
        smRc = smInitialize();
        smOk = R_SUCCEEDED(smRc);
        if (!smOk) {
            return;
        }

        // SocketInitConfig enxuta para o heap limitado do nx-ovlloader (~2MB-6MB),
        // mantendo 16 KB (0x4000) max para registros TLS/HTTPS sem travar handshake.
        SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
        sockCfg.tcp_tx_buf_size     = 0x800;
        sockCfg.tcp_rx_buf_size     = 0x800;
        sockCfg.tcp_tx_buf_max_size = 0x4000;
        sockCfg.tcp_rx_buf_max_size = 0x4000;
        sockCfg.udp_tx_buf_size     = 0x800;
        sockCfg.udp_rx_buf_size     = 0x800;
        sockCfg.sb_efficiency       = 1;
        sockCfg.num_bsd_sessions    = 1;
        sockCfg.bsd_service_type    = BsdServiceType_User;

        socketRc = socketInitialize(&sockCfg);
        socketOk = R_SUCCEEDED(socketRc);
        if (socketOk) {
            csrngOk = R_SUCCEEDED(csrngInitialize());
            // IMPORTANTE: curl_global_init chama sslInitialize() (Curl_ssl_libnx),
            // portanto PRECISA rodar com SM ativo!
            curlRc = curl_global_init(CURL_GLOBAL_DEFAULT);
            curlOk = (curlRc == CURLE_OK);
        }
    }

    ~ScopedNetworkSession()
    {
        if (curlOk) {
            curl_global_cleanup();
        }
        if (csrngOk) {
            csrngExit();
        }
        if (socketOk) {
            socketExit();
        }
        if (smOk) {
            smExit();
        }
    }

    bool ready() const { return smOk && socketOk && curlOk; }

    std::string errorSummary() const
    {
        char msg[96];
        if (!smOk) {
            std::snprintf(msg, sizeof(msg), "Erro SM (0x%X)", static_cast<unsigned int>(smRc));
        } else if (!socketOk) {
            std::snprintf(msg, sizeof(msg), "Erro socket/heap (0x%X)", static_cast<unsigned int>(socketRc));
        } else {
            std::snprintf(msg, sizeof(msg), "Erro curl/SSL (%d)", static_cast<int>(curlRc));
        }
        return std::string(msg);
    }
};

}  // namespace

PresenceWorker::PresenceWorker()
{
    mutexInit(&mutex_);
}

PresenceWorker::~PresenceWorker()
{
    joinIfRunning();
}

void PresenceWorker::joinIfRunning()
{
    cancelRequested_.store(true);
    if (threadCreated_) {
        threadWaitForExit(&workerThread_);
        threadClose(&workerThread_);
        threadCreated_ = false;
    }
}

bool PresenceWorker::startScanCardsNX(const AppConfig& cfg)
{
    if (isBusy()) return false;
    joinIfRunning();
    cancelRequested_.store(false);

    mutexLock(&mutex_);
    jobConfig_ = cfg;
    pendingJob_ = JobKind::ScanCardsNX;
    statusText_ = "Escaneando conta CardsNX...";
    mutexUnlock(&mutex_);

    state_.store(WorkerState::ScanningCardsNX);
    revision_.fetch_add(1);

    if (R_FAILED(threadCreate(&workerThread_, &PresenceWorker::threadEntry, this, nullptr, kWorkerStackSize, kWorkerThreadPrio, -2))) {
        state_.store(WorkerState::Idle);
        mutexLock(&mutex_);
        statusText_ = "Erro ao criar thread de scanner";
        mutexUnlock(&mutex_);
        revision_.fetch_add(1);
        return false;
    }
    threadCreated_ = true;
    threadStart(&workerThread_);
    return true;
}

bool PresenceWorker::startSendPresence(const AppConfig& cfg, const ActiveGameInfo& game, bool offline)
{
    if (isBusy()) return false;
    joinIfRunning();
    cancelRequested_.store(false);

    mutexLock(&mutex_);
    jobConfig_ = cfg;
    jobGame_ = game;
    pendingJob_ = offline ? JobKind::SendOffline : JobKind::SendOnline;
    statusText_ = offline ? "Enviando status Offline..." : "Enviando status...";
    mutexUnlock(&mutex_);

    state_.store(offline ? WorkerState::SendingOffline : WorkerState::SendingOnline);
    revision_.fetch_add(1);

    if (R_FAILED(threadCreate(&workerThread_, &PresenceWorker::threadEntry, this, nullptr, kWorkerStackSize, kWorkerThreadPrio, -2))) {
        state_.store(WorkerState::Idle);
        mutexLock(&mutex_);
        statusText_ = "Erro ao criar thread de rede";
        mutexUnlock(&mutex_);
        revision_.fetch_add(1);
        return false;
    }
    threadCreated_ = true;
    threadStart(&workerThread_);
    return true;
}

void PresenceWorker::threadEntry(void* arg)
{
    auto* self = static_cast<PresenceWorker*>(arg);
    if (self) self->runJob();
}

void PresenceWorker::runJob()
{
    mutexLock(&mutex_);
    JobKind job = pendingJob_;
    AppConfig cfg = jobConfig_;
    ActiveGameInfo game = jobGame_;
    CardsNxAccount acc = cardsNx_;
    mutexUnlock(&mutex_);

    if (job == JobKind::ScanCardsNX) {
        CardsNxAccount scanned = scanCardsNxDiscordAccount(cfg.splitScanPaths());
        mutexLock(&mutex_);
        cardsNx_ = scanned;
        statusText_ = scanned.safeUiSummary();
        mutexUnlock(&mutex_);
    } else if (job == JobKind::SendOnline || job == JobKind::SendOffline) {
        SendResult res = performHttpPost(cfg, game, acc, job == JobKind::SendOffline);
        mutexLock(&mutex_);
        lastResult_ = res;
        statusText_ = res.message;
        mutexUnlock(&mutex_);
    }

    state_.store(WorkerState::Idle);
    revision_.fetch_add(1);
}

std::string PresenceWorker::buildDiscordWebhookPayload(
    const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline) const
{
    std::string effectiveUser = cfg.username.empty() ? "Nintendo Switch" : cfg.username;
    if (cfg.accountSource != AccountSource::ManualConfig && acc.found) {
        std::string cnName = acc.displayName();
        if (!cnName.empty()) {
            effectiveUser = cnName + " (Switch)";
        }
    }

    std::time_t now = std::time(nullptr);
    bool hasValidTime = (now >= 1577836800 && now <= 4102444800);
    std::string isoTime = hasValidTime ? formatIso8601Utc(now) : "";
    int embedColor = offline ? 0x6B7280 : (game.isHomeMenu ? 0xA855F7 : 0x7C3AED);
    std::string title = offline ? "Nintendo Switch - Offline / Encerrado" : ("Jogando: " + game.gameName);
    std::string desc = offline
        ? jsonEscape("Sessao de jogo encerrada no Nintendo Switch.")
        : ("**Publisher:** " + jsonEscape(game.publisher) + "\\n**Title ID:** `" + jsonEscape(game.titleIdHex) + "`");

    std::string batteryStr = game.batteryAvailable ? (std::to_string(game.batteryPercent) + "%") : "N/A";
    std::string cardsNxField = (cfg.accountSource == AccountSource::ManualConfig)
        ? "Modo Manual (INI)"
        : acc.safeUiSummary();

    if (effectiveUser.size() > 80) {
        effectiveUser.resize(80);
    }

    std::string out;
    out.reserve(768);
    out += "{\"username\":\"";
    out += jsonEscape(effectiveUser);
    out += "\",\"embeds\":[{\"title\":\"";
    out += jsonEscape(title);
    out += "\",\"description\":\"";
    out += desc;
    out += "\",\"color\":";
    out += std::to_string(embedColor);
    out += ",\"fields\":[{\"name\":\"Status\",\"value\":\"";
    out += offline ? "Offline" : (game.isHomeMenu ? "Menu Principal" : "Em Jogo");
    out += "\",\"inline\":true},{\"name\":\"Bateria\",\"value\":\"";
    out += jsonEscape(batteryStr);
    out += "\",\"inline\":true},{\"name\":\"Conta CardsNX\",\"value\":\"";
    out += jsonEscape(cardsNxField);
    out += "\",\"inline\":false}],\"footer\":{\"text\":\"SwitchPresence-OVL\"}";
    if (hasValidTime) {
        out += ",\"timestamp\":\"";
        out += isoTime;
        out += "\"";
    }
    out += "}]}";
    return out;
}

std::string PresenceWorker::buildCustomJsonPayload(
    const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline, const std::string& effectiveToken) const
{
    std::time_t now = std::time(nullptr);
    std::string effectiveUser = cfg.username.empty() ? "Nintendo Switch" : cfg.username;
    if (cfg.accountSource != AccountSource::ManualConfig && acc.found && !acc.displayName().empty()) {
        effectiveUser = acc.displayName();
    }

    std::string out;
    out.reserve(768);
    out += "{\"status\":\"";
    out += offline ? "offline" : "online";
    out += "\",\"title_id\":\"";
    out += jsonEscape(game.titleIdHex);
    out += "\",\"game_name\":\"";
    out += jsonEscape(offline ? "Offline" : game.gameName);
    out += "\",\"publisher\":\"";
    out += jsonEscape(offline ? "" : game.publisher);
    out += "\",\"is_home_menu\":";
    out += game.isHomeMenu ? "true" : "false";
    out += ",\"timestamp\":";
    out += std::to_string(static_cast<long long>(now));
    out += ",\"battery_percent\":";
    out += std::to_string(static_cast<unsigned int>(game.batteryPercent));
    out += ",\"username\":\"";
    out += jsonEscape(effectiveUser);
    out += "\",\"account_source\":\"";
    out += AppConfig::accountSourceToString(cfg.accountSource);
    out += "\",\"cardsnx_account\":{\"found\":";
    out += acc.found ? "true" : "false";
    out += ",\"user_id\":\"";
    out += jsonEscape(acc.userId);
    out += "\",\"username\":\"";
    out += jsonEscape(acc.username);
    out += "\",\"global_name\":\"";
    out += jsonEscape(acc.globalName);
    out += "\"},\"discord_token_present\":";
    out += effectiveToken.empty() ? "false" : "true";
    if (cfg.sendTokenInCustomJson && !effectiveToken.empty()) {
        out += ",\"token\":\"";
        out += jsonEscape(effectiveToken);
        out += "\"";
    }
    out += "}";
    return out;
}

SendResult PresenceWorker::performHttpPost(
    const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline)
{
    SendResult res;

    // 1. Resolve prioridade e fallback da credencial / destino ANTES de alocar sockets
    std::string targetUrl;
    std::string effectiveToken;

    if (cfg.accountSource == AccountSource::CardsNXOnly) {
        if (!acc.found || (acc.token.empty() && acc.webhookUrl.empty())) {
            res.message = "Aviso: Modo 'Apenas CardsNX' sem sessao ativa!";
            return res;
        }
        effectiveToken = acc.token;
        targetUrl = !acc.webhookUrl.empty() ? acc.webhookUrl : cfg.webhookUrl;
    } else if (cfg.accountSource == AccountSource::AutoCardsNX) {
        if (acc.found) {
            effectiveToken = !acc.token.empty() ? acc.token : cfg.fallbackToken;
            targetUrl = !acc.webhookUrl.empty() ? acc.webhookUrl : cfg.webhookUrl;
        } else {
            effectiveToken = cfg.fallbackToken;
            targetUrl = cfg.webhookUrl;
        }
    } else {  // ManualConfig
        effectiveToken = cfg.fallbackToken;
        targetUrl = cfg.webhookUrl;
    }

    if (targetUrl.empty() ||
        targetUrl.find("SEU_ID_AQUI") != std::string::npos ||
        targetUrl.find("SEU_TOKEN_AQUI") != std::string::npos) {
        res.message = "Edite webhook_url no config.ini!";
        return res;
    }

    // 2. Inicializa sockets enxutos + csrng + curl/SSL apenas durante este envio
    ScopedNetworkSession net;
    if (!net.ready()) {
        res.message = net.errorSummary();
        return res;
    }

    // 3. Monta corpo JSON conforme o modo selecionado
    std::string body = (cfg.mode == PayloadMode::DiscordWebhook)
        ? buildDiscordWebhookPayload(cfg, game, acc, offline)
        : buildCustomJsonPayload(cfg, game, acc, offline, effectiveToken);

    // 4. Executa HTTP POST via libcurl com timeouts curtos e buffers enxutos
    CURL* curl = curl_easy_init();
    if (!curl) {
        res.message = "Erro: curl_easy_init() falhou (memoria)";
        return res;
    }

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Content-Type: application/json");
    headers = curl_slist_append(headers, "User-Agent: SwitchPresence-OVL/1.0");

    // Envia cabecalho Authorization quando usando endpoint/bridge proprio (nunca envia user token para Discord Webhook!)
    if (!effectiveToken.empty() && cfg.mode == PayloadMode::CustomJson && !isDiscordWebhookUrl(targetUrl)) {
        std::string authHeader = "Authorization: " + effectiveToken;
        headers = curl_slist_append(headers, authHeader.c_str());
    }

    std::string respBody;
    respBody.reserve(256);

    curl_easy_setopt(curl, CURLOPT_URL, targetUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, captureErrorWriteCallback);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &respBody);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, cancelProgressCallback);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &cancelRequested_);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 4L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 8L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 5L);
    curl_easy_setopt(curl, CURLOPT_BUFFERSIZE, 4096L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, cfg.verifySsl ? 1L : 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, cfg.verifySsl ? 2L : 0L);

    CURLcode curlRc = curl_easy_perform(curl);
    long httpCode = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    res.curlCode = static_cast<int>(curlRc);
    res.httpCode = httpCode;

    if (curlRc != CURLE_OK) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "Erro de rede (CURL %d)", static_cast<int>(curlRc));
        res.ok = false;
        res.message = msg;
    } else if (httpCode >= 200 && httpCode < 300) {
        char msg[128];
        std::snprintf(msg, sizeof(msg), "%s (HTTP %ld)", offline ? "Offline enviado" : "Enviado", httpCode);
        res.ok = true;
        res.message = msg;
    } else {
        std::string apiMsg = extractJsonErrorMessage(respBody);
        char msg[128];
        if (!apiMsg.empty()) {
            std::snprintf(msg, sizeof(msg), "HTTP %ld: %s", httpCode, apiMsg.c_str());
        } else {
            std::snprintf(msg, sizeof(msg), "Servidor retornou HTTP %ld", httpCode);
        }
        res.ok = false;
        res.message = msg;
    }

    return res;
}

CardsNxAccount PresenceWorker::getCardsNxAccount()
{
    mutexLock(&mutex_);
    CardsNxAccount copy = cardsNx_;
    mutexUnlock(&mutex_);
    return copy;
}

SendResult PresenceWorker::getLastResult()
{
    mutexLock(&mutex_);
    SendResult copy = lastResult_;
    mutexUnlock(&mutex_);
    return copy;
}

std::string PresenceWorker::getStatusText()
{
    mutexLock(&mutex_);
    std::string copy = statusText_;
    mutexUnlock(&mutex_);
    return copy;
}

}  // namespace sp
