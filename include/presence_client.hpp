#pragma once

#include <switch.h>
#include <atomic>
#include <cstdint>
#include <string>

#include "cardsnx_scanner.hpp"
#include "config.hpp"
#include "game_detector.hpp"

namespace sp {

enum class WorkerState : int {
    Idle = 0,
    ScanningCardsNX = 1,
    SendingOnline = 2,
    SendingOffline = 3
};

struct SendResult {
    bool ok = false;
    long httpCode = 0;
    int curlCode = 0;
    std::string message;
};

// Cliente assincrono que executa varredura do CardsNX e HTTP POST (libcurl) em Thread da libnx.
// Inicializa sockets/csrng/curl apenas sob demanda durante o envio HTTP para preservar o heap do ovlloader.
class PresenceWorker {
public:
    PresenceWorker();
    ~PresenceWorker();

    // Dispara tarefas em background (nao-bloqueante para a UI do Tesla)
    bool startScanCardsNX(const AppConfig& cfg);
    bool startSendPresence(const AppConfig& cfg, const ActiveGameInfo& game, bool offline);

    // Leitura thread-safe do estado para a UI
    WorkerState state() const { return state_.load(); }
    bool isBusy() const { return state_.load() != WorkerState::Idle; }
    uint32_t revision() const { return revision_.load(); }

    CardsNxAccount getCardsNxAccount();
    SendResult getLastResult();
    std::string getStatusText();

    // Solicita cancelamento imediato de qualquer operacao HTTP/scan em andamento
    void requestCancel() { cancelRequested_.store(true); }

    // Aguarda thread em andamento terminar com seguranca antes de fechar o overlay
    void joinIfRunning();

private:
    enum class JobKind {
        None,
        ScanCardsNX,
        SendOnline,
        SendOffline
    };

    static void threadEntry(void* arg);
    void runJob();
    SendResult performHttpPost(const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline);
    std::string buildDiscordWebhookPayload(const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline) const;
    std::string buildCustomJsonPayload(const AppConfig& cfg, const ActiveGameInfo& game, const CardsNxAccount& acc, bool offline, const std::string& effectiveToken) const;

    bool threadCreated_ = false;
    Thread workerThread_{};
    Mutex mutex_{};

    std::atomic<WorkerState> state_{WorkerState::Idle};
    std::atomic<uint32_t> revision_{1};
    std::atomic<bool> cancelRequested_{false};
    JobKind pendingJob_ = JobKind::None;
    AppConfig jobConfig_{};
    ActiveGameInfo jobGame_{};

    CardsNxAccount cardsNx_{};
    SendResult lastResult_{};
    std::string statusText_ = "Pronto";
};

}  // namespace sp
