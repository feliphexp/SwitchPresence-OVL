#include "presence_client.hpp"
#include "json_utils.hpp"

#include <curl/curl.h>
#include <cstdio>
#include <cstring>
#include <ctime>

namespace sp {

namespace {

// Stack dedicada para a thread libnx (64 KB eh suficiente para libcurl + mbedTLS + scanner)
constexpr size_t kWorkerStackSize = 0x10000;

size_t discardWriteCallback(void* ptr, size_t size, size_t nmemb, void* userdata)
{
    (void)ptr;
    (void)userdata;
    return size * nmemb;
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

}  // namespace

PresenceWorker::PresenceWorker()
{
    mutexInit(&mutex_);
}

PresenceWorker::~PresenceWorker()
{
    joinIfRunning();
    exitNetwork();
}

bool PresenceWorker::initNetwork()
{
    if (netInitialized_) return true;

    // SocketInitConfig super enxuta para o heap limitado do nx-ovlloader (~4MB-6MB)
    SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
    sockCfg.tcp_tx_buf_size     = 0x800;
    sockCfg.tcp_rx_buf_size     = 0x800;
    sockCfg.tcp_tx_buf_max_size = 0x4000;
    sockCfg.tcp_rx_buf_max_size = 0x4000;
    sockCfg.udp_tx_buf_size     = 0x800;
    sockCfg.udp_rx_buf_size     = 0x800;
    sockCfg.sb_efficiency       = 1;
    sockCfg.num_bsd_sessions    = 2;
    sockCfg.bsd_service_type    = BsdServiceType_User;

    if (R_FAILED(socketInitialize(&sockCfg))) {
        mutexLock(&mutex_);
        statusText_ = "Erro ao inicializar sockets (heap)";
        mutexUnlock(&mutex_);
        return false;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    netInitialized_ = true;
    return true;
}

void PresenceWorker::exitNetwork()
{
    joinIfRunning();
    if (netInitialized_) {
        curl_global_cleanup();
        socketExit();
        netInitialized_ = false;
    }
}

void PresenceWorker::joinIfRunning()
{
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

    mutexLock(&mutex_);
    jobConfig_ = cfg;
    pendingJob_ = JobKind::ScanCardsNX;
    statusText_ = "Escaneando conta CardsNX...";
    mutexUnlock(&mutex_);

    state_.store(WorkerState::ScanningCardsNX);

    if (R_FAILED(threadCreate(&workerThread_, &PresenceWorker::threadEntry, this, nullptr, kWorkerStackSize, 0x2C, -2))) {
        state_.store(WorkerState::Idle);
        mutexLock(&mutex_);
        statusText_ = "Erro ao criar thread de scanner";
        mutexUnlock(&mutex_);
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

    mutexLock(&mutex_);
    jobConfig_ = cfg;
    jobGame_ = game;
    pendingJob_ = offline ? JobKind::SendOffline : JobKind::SendOnline;
    statusText_ = offline ? "Enviando status Offline..." : "Enviando status...";
    mutexUnlock(&mutex_);

    state_.store(offline ? WorkerState::SendingOffline : WorkerState::SendingOnline);

    if (R_FAILED(threadCreate(&workerThread_, &PresenceWorker::threadEntry, this, nullptr, kWorkerStackSize, 0x2C, -2))) {
        state_.store(WorkerState::Idle);
        mutexLock(&mutex_);
        statusText_ = "Erro ao criar thread de rede";
        mutexUnlock(&mutex_);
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

    std::string isoTime = formatIso8601Utc(std::time(nullptr));
    int embedColor = offline ? 0x6B7280 : (game.isHomeMenu ? 0xA855F7 : 0x7C3AED);
    std::string title = offline ? "Nintendo Switch — Offline / Encerrado" : ("Jogando: " + game.gameName);
    std::string desc = offline
        ? "Sessao de jogo encerrada no Nintendo Switch."
        : ("**Publisher:** " + game.publisher + "\\n**Title ID:** `" + game.titleIdHex + "`");

    std::string batteryStr = game.batteryAvailable ? (std::to_string(game.batteryPercent) + "%") : "N/A";
    std::string cardsNxField = (cfg.accountSource == AccountSource::ManualConfig)
        ? "Modo Manual (INI)"
        : acc.safeUiSummary();

    char buf[2048];
    std::snprintf(
        buf, sizeof(buf),
        "{\"username\":\"%s\",\"embeds\":[{"
        "\"title\":\"%s\","
        "\"description\":\"%s\","
        "\"color\":%d,"
        "\"fields\":["
        "{\"name\":\"Status\",\"value\":\"%s\",\"inline\":true},"
        "{\"name\":\"Bateria\",\"value\":\"%s\",\"inline\":true},"
        "{\"name\":\"Conta CardsNX\",\"value\":\"%s\",\"inline\":false}"
        "],"
        "\"footer\":{\"text\":\"SwitchPresence-OVL\"},"
        "\"timestamp\":\"%s\""
        "}]}",
        jsonEscape(effectiveUser).c_str(),
        jsonEscape(title).c_str(),
        offline ? jsonEscape(desc).c_str() : ("**Publisher:** " + jsonEscape(game.publisher) + "\\n**Title ID:** `" + jsonEscape(game.titleIdHex) + "`").c_str(),
        embedColor,
        offline ? "Offline" : (game.isHomeMenu ? "Menu Principal" : "Em Jogo"),
        jsonEscape(batteryStr).c_str(),
        jsonEscape(cardsNxField).c_str(),
        isoTime.c_str());

    return std::string(buf);
}

std::string PresenceWorker::buildCustomJsonPayload(
    const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline, const std::string& effectiveToken) const
{
    std::time_t now = std::time(nullptr);
    std::string effectiveUser = cfg.username.empty() ? "Nintendo Switch" : cfg.username;
    if (cfg.accountSource != AccountSource::ManualConfig && acc.found && !acc.displayName().empty()) {
        effectiveUser = acc.displayName();
    }

    char buf[2048];
    if (cfg.sendTokenInCustomJson && !effectiveToken.empty()) {
        std::snprintf(
            buf, sizeof(buf),
            "{\"status\":\"%s\",\"title_id\":\"%s\",\"game_name\":\"%s\",\"publisher\":\"%s\","
            "\"is_home_menu\":%s,\"timestamp\":%lld,\"battery_percent\":%u,"
            "\"username\":\"%s\",\"account_source\":\"%s\","
            "\"cardsnx_account\":{\"found\":%s,\"user_id\":\"%s\",\"username\":\"%s\",\"global_name\":\"%s\"},"
            "\"discord_token_present\":true,\"token\":\"%s\"}",
            offline ? "offline" : "online",
            jsonEscape(game.titleIdHex).c_str(),
            jsonEscape(offline ? "Offline" : game.gameName).c_str(),
            jsonEscape(offline ? "" : game.publisher).c_str(),
            game.isHomeMenu ? "true" : "false",
            static_cast<long long>(now),
            static_cast<unsigned int>(game.batteryPercent),
            jsonEscape(effectiveUser).c_str(),
            AppConfig::accountSourceToString(cfg.accountSource),
            acc.found ? "true" : "false",
            jsonEscape(acc.userId).c_str(),
            jsonEscape(acc.username).c_str(),
            jsonEscape(acc.globalName).c_str(),
            jsonEscape(effectiveToken).c_str());
    } else {
        std::snprintf(
            buf, sizeof(buf),
            "{\"status\":\"%s\",\"title_id\":\"%s\",\"game_name\":\"%s\",\"publisher\":\"%s\","
            "\"is_home_menu\":%s,\"timestamp\":%lld,\"battery_percent\":%u,"
            "\"username\":\"%s\",\"account_source\":\"%s\","
            "\"cardsnx_account\":{\"found\":%s,\"user_id\":\"%s\",\"username\":\"%s\",\"global_name\":\"%s\"},"
            "\"discord_token_present\":%s}",
            offline ? "offline" : "online",
            jsonEscape(game.titleIdHex).c_str(),
            jsonEscape(offline ? "Offline" : game.gameName).c_str(),
            jsonEscape(offline ? "" : game.publisher).c_str(),
            game.isHomeMenu ? "true" : "false",
            static_cast<long long>(now),
            static_cast<unsigned int>(game.batteryPercent),
            jsonEscape(effectiveUser).c_str(),
            AppConfig::accountSourceToString(cfg.accountSource),
            acc.found ? "true" : "false",
            jsonEscape(acc.userId).c_str(),
            jsonEscape(acc.username).c_str(),
            jsonEscape(acc.globalName).c_str(),
            effectiveToken.empty() ? "false" : "true");
    }

    return std::string(buf);
}

SendResult PresenceWorker::performHttpPost(
    const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline)
{
    SendResult res;

    if (!netInitialized_) {
        res.message = "Rede nao inicializada (erro de socket)";
        return res;
    }

    // 1. Resolve prioridade e fallback da credencial / destino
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

    if (targetUrl.empty()) {
        res.message = "Configure webhook_url em config.ini!";
        return res;
    }

    // 2. Monta corpo JSON conforme o modo selecionado
    std::string body = (cfg.mode == PayloadMode::DiscordWebhook)
        ? buildDiscordWebhookPayload(cfg, game, acc, offline)
        : buildCustomJsonPayload(cfg, game, acc, offline, effectiveToken);

    // 3. Executa HTTP POST via libcurl com timeouts curtos e buffers enxutos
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

    curl_easy_setopt(curl, CURLOPT_URL, targetUrl.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
    curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, static_cast<long>(body.size()));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, discardWriteCallback);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 10L);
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
        char msg[128];
        std::snprintf(msg, sizeof(msg), "Servidor retornou HTTP %ld", httpCode);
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
