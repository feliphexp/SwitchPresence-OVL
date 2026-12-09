// SwitchPresence-Sys - Atmosphere Sysmodule (TID 0100F54013370000)
// Roda em segundo plano no Nintendo Switch (1 MB heap), le automaticamente a conta do Discord
// configurada no CardsNX (sdmc:/config/CardsNX/discord.json), detecta o jogo ativo via
// pmdmnt + pminfo + ns e exibe "Jogando <Nome do Jogo>" direto no perfil do Discord!

#include <switch.h>
#include <curl/curl.h>
#include <sys/stat.h>

#include <cstdio>
#include <ctime>
#include <string>

#include "cardsnx_scanner.hpp"
#include "config.hpp"
#include "discord_gateway.hpp"
#include "game_detector.hpp"

#define INNER_HEAP_SIZE 0x100000  // 1 MB fixo - super leve para sysmodule no Atmosphere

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

    if (R_SUCCEEDED(timeInitialize())) {
        __libnx_init_time();
        timeExit();
    }

    rc = fsInitialize();
    if (R_FAILED(rc))
        diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_InitFail_FS));

    fsdevMountSdmc();
    pmdmntInitialize();
    nifmInitialize(NifmServiceType_User);
    csrngInitialize();

    // Mantem sm aberto ou encerra? Encerramos apos init e reabrimos sob demanda no socket/curl/ns.
    smExit();
}

void __appExit(void)
{
    csrngExit();
    nifmExit();
    pmdmntExit();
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

bool hasInternetConnection()
{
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

bool initLeanNetwork(bool& socketInitDone, bool& curlInitDone)
{
    if (socketInitDone && curlInitDone) return true;
    if (R_FAILED(smInitialize())) return false;

    if (!socketInitDone) {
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

        if (R_SUCCEEDED(socketInitialize(&sockCfg))) {
            socketInitDone = true;
        }
    }

    if (socketInitDone && !curlInitDone) {
        if (curl_global_init(CURL_GLOBAL_DEFAULT) == CURLE_OK) {
            curlInitDone = true;
        }
    }

    smExit();
    return socketInitDone && curlInitDone;
}

}  // namespace

int main(int argc, char* argv[])
{
    (void)argc;
    (void)argv;

    // Aguarda 4 segundos no boot do Atmosphere para servicos de rede/qlaunch estabilizarem
    sleepMs(4000);

    bool socketInitDone = false;
    bool curlInitDone = false;

    sp::AppConfig cfg;
    sp::CardsNxAccount acc;
    sp::ActiveGameInfo currentGame;
    std::time_t gameStartTime = std::time(nullptr);
    std::string activeToken;
    std::string accountLabel = "Carregando...";

    sp::DiscordGateway gateway;

    auto reloadAll = [&]() {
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

        // 1. Verifica comando de reload vindo do SwitchPresence-OVL a cada 1s
        if (now - lastReloadCheckMs >= 1000) {
            lastReloadCheckMs = now;
            if (consumeReloadFlag()) {
                std::string prevToken = activeToken;
                bool prevEnabled = cfg.sysmoduleEnabled;
                bool prevShowHome = cfg.showHomeMenu;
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
                } else if (gateway.isConnected() && (prevShowHome != cfg.showHomeMenu || !prevEnabled)) {
                    lastShowHome = cfg.showHomeMenu;
                    gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
                    writeStatus(true, gateway.isReady() ? "Conectado (Perfil)" : "Conectando...", accountLabel, currentGame);
                }
            }
        }

        // 2. Se pausado pelo usuario, aguarda leve (1s) sem usar rede
        if (!cfg.sysmoduleEnabled) {
            if (gateway.isConnected()) {
                gateway.clearPresence();
                gateway.disconnect();
                writeStatus(false, "Pausado", accountLabel, currentGame, "Ative no overlay");
            }
            sleepMs(1000);
            continue;
        }

        // 3. Se nao achou token ainda, re-escaneia o SD a cada 30s (caso o usuario faca login no CardsNX depois)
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

        // 4. Verifica Wi-Fi / internet
        if (!hasInternetConnection()) {
            if (gateway.isConnected()) {
                gateway.disconnect();
                lastReadyReported = false;
            }
            writeStatus(false, "Aguardando Wi-Fi", accountLabel, currentGame);
            sleepMs(2000);
            continue;
        }

        // 5. Garante rede enxuta inicializada (socket + curl/ssl)
        if (!initLeanNetwork(socketInitDone, curlInitDone)) {
            writeStatus(false, "Aguardando rede...", accountLabel, currentGame);
            sleepMs(3000);
            continue;
        }

        // 6. Se token deu 4004, aguarda 60s (ou reload do overlay) para nao spammar o Discord
        if (authFailedLock && now < nextConnectAttemptMs) {
            sleepMs(1000);
            continue;
        }

        // 7. Conecta ao Discord Gateway se ainda nao estiver conectado
        if (!gateway.isConnected()) {
            if (now < nextConnectAttemptMs) {
                sleepMs(500);
                continue;
            }

            currentGame = sp::detectActiveGameAndBattery();
            gameStartTime = std::time(nullptr);
            lastShowHome = cfg.showHomeMenu;
            lastReadyReported = false;
            writeStatus(false, "Conectando Discord...", accountLabel, currentGame);

            std::string err;
            bool authFailed = false;
            if (gateway.connectAndIdentify(activeToken, currentGame, cfg.showHomeMenu, gameStartTime, err, authFailed)) {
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

        // 8. Mantem WebSocket / heartbeats vivos (poll 200ms)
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
            // Re-envia presence apos READY para garantir que o card "Jogando" apareca imediatamente
            gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime);
            writeStatus(true, "Ativo no Perfil!", accountLabel, currentGame);
        }

        // 9. Detecta mudanca de jogo a cada 3 segundos
        now = monoMs();
        if (now - lastGamePollMs >= 3000) {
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

                if (gateway.updatePresence(currentGame, cfg.showHomeMenu, gameStartTime)) {
                    writeStatus(true,
                                (currentGame.isHomeMenu && !cfg.showHomeMenu) ? "Oculto (Home Menu)" : "Ativo no Perfil!",
                                accountLabel, currentGame);
                }
            }
        }
    }

    return 0;
}
