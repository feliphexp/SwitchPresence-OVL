// SwitchPresence-Sys v2.1.0 - Atmosphere Sysmodule Ultra-Leve (TID 0100F54013370000)
// Usa APENAS libnx nativo (socket + ssl:s) com 256 KB de heap (~380 KB total em RAM)
// para rodar com folga no HOS 20/21/22+ (Atmosphere 1.10/1.11+) sem afetar jogos!

#include <switch.h>
#include <sys/stat.h>

#include <cstdio>
#include <ctime>
#include <string>

#include "cardsnx_scanner.hpp"
#include "config.hpp"
#include "discord_gateway.hpp"
#include "game_detector.hpp"

#define INNER_HEAP_SIZE 0x80000  // 512 KB fixo (comporta NsApplicationControlData 128 KB + TLS + external-assets!)

extern "C" {

u32 __nx_applet_type = AppletType_None;
u32 __nx_fs_num_sessions = 1;

void __libnx_init_time(void);

void __libnx_initheap(void)
{
    static u8 inner_heap[INNER_HEAP_SIZE];
    extern void* fake_heap_start;
    extern void* fake_heap_end;

    fake_heap_start = inner_heap;
    fake_heap_end   = inner_heap + sizeof(inner_heap);
}

void __appInit(void)
{
    Result rc = smInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_SM));

    if (R_SUCCEEDED(setsysInitialize())) {
        SetSysFirmwareVersion fw{};
        if (R_SUCCEEDED(setsysGetFirmwareVersion(&fw))) {
            hosversionSet(MAKEHOSVERSION(fw.major, fw.minor, fw.micro));
        }
        setsysExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));

    fsdevMountSdmc();
    smExit();
}

void __appExit(void)
{
    fsdevUnmountAll();
    fsExit();
}

}  // extern "C"

namespace {

uint64_t monoMs()
{
    return armTicksToNs(armGetSystemTick()) / 1000000ULL;
}

void sleepMs(uint64_t ms)
{
    svcSleepThread(ms * 1000000ULL);
}

bool hasInternetConnection(bool nifmReady)
{
    if (!nifmReady) return true;
    NifmInternetConnectionType type{};
    u32 wifiStrength = 0;
    NifmInternetConnectionStatus status{};
    if (R_FAILED(nifmGetInternetConnectionStatus(&type, &wifiStrength, &status))) {
        return false;
    }
    return status == NifmInternetConnectionStatus_Connected;
}

bool consumeReloadFlag()
{
    struct stat st{};
    if (stat(sp::kReloadFlagPath, &st) == 0) {
        std::remove(sp::kReloadFlagPath);
        return true;
    }
    return false;
}

std::string resolveActiveToken(const sp::AppConfig& cfg, const sp::CardsNxAccount& acc, std::string& accountLabelOut)
{
    if (cfg.accountSource == sp::AccountSource::ManualConfig) {
        accountLabelOut = cfg.fallbackToken.empty() ? "Manual (sem token)" : "Manual (config.ini)";
        return cfg.fallbackToken;
    }
    if (acc.found && !acc.token.empty()) {
        std::string name = acc.displayName();
        accountLabelOut = name.empty() ? "CardsNX" : ("@" + (acc.username.empty() ? name : acc.username));
        return acc.token;
    }
    if (cfg.accountSource == sp::AccountSource::AutoCardsNX && !cfg.fallbackToken.empty()) {
        accountLabelOut = "Fallback INI";
        return cfg.fallbackToken;
    }
    accountLabelOut = "Sem conta CardsNX";
    return "";
}

void writeStatus(bool connected, const std::string& state, const std::string& account,
                 const sp::ActiveGameInfo& game, const std::string& detail = "")
{
    sp::SysmoduleStatus st;
    st.connected = connected;
    st.state = state;
    st.account = account;
    st.game = game.gameName;
    st.tid = game.titleIdHex;
    st.detail = detail;
    sp::saveSysmoduleStatus(st);
}

struct SysServices {
    bool pmdmntOk = false;
    bool nifmOk   = false;
    bool csrngOk  = false;
    bool timeOk   = false;
    bool socketOk = false;
    bool sslOk    = false;

    void ensureInitialized()
    {
        if (pmdmntOk && nifmOk && csrngOk && timeOk && socketOk && sslOk) return;
        if (R_FAILED(smInitialize())) return;

        if (!timeOk && R_SUCCEEDED(timeInitialize())) {
            __libnx_init_time();
            timeExit();
            timeOk = true;
        }
        if (!pmdmntOk && R_SUCCEEDED(pmdmntInitialize())) {
            pmdmntOk = true;
        }
        if (!nifmOk && R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
            nifmOk = true;
        }
        if (!csrngOk && R_SUCCEEDED(csrngInitialize())) {
            csrngOk = true;
        }
        if (!socketOk) {
            SocketInitConfig sockCfg = *socketGetDefaultInitConfig();
            sockCfg.tcp_tx_buf_size     = 0x800;
            sockCfg.tcp_rx_buf_size     = 0x800;
            sockCfg.tcp_tx_buf_max_size = 0x4000;
            sockCfg.tcp_rx_buf_max_size = 0x4000;
            sockCfg.udp_tx_buf_size     = 0x800;
            sockCfg.udp_rx_buf_size     = 0x800;
            sockCfg.sb_efficiency       = 2;
            sockCfg.num_bsd_sessions    = 2;
            sockCfg.bsd_service_type    = BsdServiceType_User;

            if (R_SUCCEEDED(socketInitialize(&sockCfg))) {
                socketOk = true;
            }
        }
        if (socketOk && !sslOk) {
            if (R_SUCCEEDED(sslInitialize(3))) {
                sslOk = true;
            }
        }

        smExit();
    }

    bool networkReady() const { return socketOk && sslOk; }
};

}  // namespace

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    // Aguarda 3 segundos caso tenha sido iniciado no boot do Atmosphere
    sleepMs(3000);

    SysServices svc;
    svc.ensureInitialized();

    sp::AppConfig cfg;
    sp::CardsNxAccount acc;
    sp::ActiveGameInfo currentGame;
    std::time_t gameStartTime = std::time(nullptr);
    std::string activeToken;
    std::string accountLabel = "Carregando...";

    sp::DiscordGateway gateway;

    auto reloadAll = [&]() {
        svc.ensureInitialized();
        sp::loadConfig(cfg);
        acc = sp::scanCardsNxDiscordAccount(cfg.splitScanPaths());
        activeToken = resolveActiveToken(cfg, acc, accountLabel);
        currentGame = sp::detectActiveGameAndBattery();
    };

    reloadAll();
    writeStatus(false, "Iniciando...", accountLabel, currentGame);

    uint64_t nextConnectAttemptMs = 0;
    uint64_t backoffMs = 5000;
    uint64_t lastGamePollMs = 0;
    uint64_t lastReloadCheckMs = 0;
    uint64_t lastTokenRescanMs = monoMs();
    bool lastReadyReported = false;
    bool lastShowHome = cfg.showHomeMenu;
    bool authFailedLock = false;

    while (true) {
        uint64_t now = monoMs();

        if (now - lastReloadCheckMs >= 1000) {
            lastReloadCheckMs = now;
            if (consumeReloadFlag()) {
                std::string prevToken = activeToken;
                reloadAll();
                authFailedLock = false;
                backoffMs = 5000;
                nextConnectAttemptMs = 0;

                if (!cfg.sysmoduleEnabled) {
                    if (gateway.isConnected()) {
                        gateway.clearPresence();
                        gateway.disconnect();
                    }
                    writeStatus(false, "Pausado", accountLabel, currentGame, "Desativado no overlay");
                } else if (activeToken != prevToken) {
                    gateway.disconnect();
                    lastReadyReported = false;
                } else if (gateway.isConnected()) {
                    lastShowHome = cfg.showHomeMenu;
                    gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
                    writeStatus(true,
                                (currentGame.isHomeMenu && !cfg.showHomeMenu) ? "Oculto (Home Menu)" : "Ativo no Perfil!",
                                accountLabel, currentGame);
                }
            }
        }

        if (!cfg.sysmoduleEnabled) {
            if (gateway.isConnected()) {
                gateway.clearPresence();
                gateway.disconnect();
                writeStatus(false, "Pausado", accountLabel, currentGame, "Ative no overlay");
            }
            sleepMs(1000);
            continue;
        }

        if (activeToken.empty()) {
            if (gateway.isConnected()) gateway.disconnect();
            if (now - lastTokenRescanMs >= 30000) {
                lastTokenRescanMs = now;
                reloadAll();
            }
            writeStatus(false, "Sem conta CardsNX", accountLabel, currentGame, "Faca login no CardsNX");
            sleepMs(1000);
            continue;
        }

        svc.ensureInitialized();
        if (!hasInternetConnection(svc.nifmOk)) {
            if (gateway.isConnected()) {
                gateway.disconnect();
                lastReadyReported = false;
            }
            writeStatus(false, "Aguardando Wi-Fi", accountLabel, currentGame);
            sleepMs(2000);
            continue;
        }

        if (!svc.networkReady()) {
            writeStatus(false, "Aguardando rede...", accountLabel, currentGame);
            sleepMs(3000);
            continue;
        }

        if (authFailedLock && now < nextConnectAttemptMs) {
            sleepMs(1000);
            continue;
        }

        if (!gateway.isConnected()) {
            if (now < nextConnectAttemptMs) {
                sleepMs(500);
                continue;
            }

            currentGame = sp::detectActiveGameAndBattery();
            gameStartTime = std::time(nullptr);
            lastShowHome = cfg.showHomeMenu;
            lastReadyReported = false;

            // Pre-busca capa do jogo ANTES de abrir o WebSocket (zero concorrencia de sockets!)
            if (!currentGame.isHomeMenu) {
                writeStatus(false, "Conectando Discord...", accountLabel, currentGame, "Buscando capa do jogo...");
                gateway.prefetchGameIcon(activeToken, currentGame);
            }

            writeStatus(false, "Conectando Discord...", accountLabel, currentGame);

            struct StepCtx {
                const std::string* account;
                const sp::ActiveGameInfo* game;
            } sctx{ &accountLabel, &currentGame };
            auto stepCb = [](const char* step, void* raw) {
                auto* ctx = static_cast<StepCtx*>(raw);
                writeStatus(false, "Conectando Discord...", *ctx->account, *ctx->game, step);
            };

            std::string err;
            bool authFailed = false;
            if (gateway.connectAndIdentify(activeToken, currentGame, cfg.showHomeMenu, gameStartTime, err, authFailed, stepCb, &sctx)) {
                backoffMs = 5000;
                authFailedLock = false;
                writeStatus(true, "Conectado (Perfil)", accountLabel, currentGame);
            } else {
                if (authFailed) {
                    authFailedLock = true;
                    nextConnectAttemptMs = monoMs() + 60000;
                    writeStatus(false, "Token invalido (4004)", accountLabel, currentGame, "Relogue no CardsNX");
                } else {
                    nextConnectAttemptMs = monoMs() + backoffMs;
                    if (backoffMs < 30000) backoffMs += 5000;
                    writeStatus(false, "Reconectando...", accountLabel, currentGame, err);
                }
                sleepMs(500);
                continue;
            }
        }

        std::string tickErr;
        sp::GatewayTickResult tickRes = gateway.pollAndMaintain(200, tickErr);
        if (tickRes == sp::GatewayTickResult::AuthFailed) {
            authFailedLock = true;
            nextConnectAttemptMs = monoMs() + 60000;
            writeStatus(false, "Token invalido (4004)", accountLabel, currentGame, "Relogue no CardsNX");
            continue;
        }
        if (tickRes == sp::GatewayTickResult::Disconnected) {
            lastReadyReported = false;
            nextConnectAttemptMs = monoMs() + backoffMs;
            if (backoffMs < 30000) backoffMs += 5000;
            writeStatus(false, "Reconectando...", accountLabel, currentGame, tickErr);
            continue;
        }

        if (gateway.isReady() && !lastReadyReported) {
            lastReadyReported = true;
            sp::ActiveGameInfo freshGame = sp::detectActiveGameAndBattery();
            if (freshGame.programId != currentGame.programId) {
                gameStartTime = std::time(nullptr);
            }
            currentGame = freshGame;
            gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
            writeStatus(true,
                        (currentGame.isHomeMenu && !cfg.showHomeMenu) ? "Oculto (Home Menu)" : "Ativo no Perfil!",
                        accountLabel, currentGame);
            // Se ainda nao tem capa em cache, busca agora e faz upgrade do icone sem bloquear antes!
            if (!currentGame.isHomeMenu && gateway.prefetchGameIcon(activeToken, currentGame)) {
                gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
            }
        }

        now = monoMs();
        if (now - lastGamePollMs >= 2000) {
            lastGamePollMs = now;
            sp::ActiveGameInfo nextGame = sp::detectActiveGameAndBattery();
            if (nextGame.programId != currentGame.programId ||
                nextGame.gameName != currentGame.gameName ||
                lastShowHome != cfg.showHomeMenu) {
                if (nextGame.programId != currentGame.programId) {
                    gameStartTime = std::time(nullptr);
                }
                currentGame = nextGame;
                lastShowHome = cfg.showHomeMenu;

                // 1) Atualiza IMEDIATAMENTE o jogo no perfil (capa nativa CDN ou logo Switch)
                if (gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime)) {
                    writeStatus(true,
                                (currentGame.isHomeMenu && !cfg.showHomeMenu) ? "Oculto (Home Menu)" : "Ativo no Perfil!",
                                accountLabel, currentGame);
                    // 2) Se for jogo fora da lista nativa, busca a capa real e atualiza o card!
                    if (!currentGame.isHomeMenu && gateway.prefetchGameIcon(activeToken, currentGame)) {
                        gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
                    }
                }
            }
        }
    }

    return 0;
}
