// SwitchPresence-OVL v2.0.0 - Painel de Controle Tesla / Ultrahand (.ovl)
// Controla o sysmodule SwitchPresence-Sys (Presence automatica no perfil do Discord usando CardsNX)
// e mantem suporte opcional a Discord Webhook / JSON API.

#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include "cardsnx_scanner.hpp"
#include "config.hpp"
#include "game_detector.hpp"
#include "json_utils.hpp"
#include "presence_client.hpp"

#include <sys/stat.h>
#include <cstdio>
#include <cstdint>
#include <string>

extern "C" void __libnx_init_time(void);

namespace {

sp::AppConfig g_config;
sp::ActiveGameInfo g_game;
sp::PresenceWorker g_worker;

bool fileExists(const char* path)
{
    struct stat st{};
    return stat(path, &st) == 0;
}

bool isSysmoduleRunning()
{
    u64 pid = 0;
    return R_SUCCEEDED(pmdmntGetProcessId(&pid, sp::kSysmoduleTitleId)) && pid != 0;
}

bool isBootFlagEnabled()
{
    return fileExists(sp::kSysmoduleBootFlag);
}

Result launchSysmoduleNow(u64& outPid)
{
    outPid = 0;
    Result rc = pmshellInitialize();
    if (R_FAILED(rc)) return rc;

    NcmProgramLocation loc{};
    loc.program_id = sp::kSysmoduleTitleId;
    loc.storageID = NcmStorageId_None;
    rc = pmshellLaunchProgram(0, &loc, &outPid);
    pmshellExit();
    return rc;
}

Result stopSysmoduleNow()
{
    Result rc = pmshellInitialize();
    if (R_FAILED(rc)) return rc;
    rc = pmshellTerminateProgram(sp::kSysmoduleTitleId);
    pmshellExit();
    return rc;
}

void setBootFlag(bool enable)
{
    if (enable) {
        mkdir("sdmc:/atmosphere", 0777);
        mkdir("sdmc:/atmosphere/contents", 0777);
        mkdir(sp::kSysmoduleDir, 0777);
        mkdir(sp::kSysmoduleFlagsDir, 0777);
        FILE* fp = std::fopen(sp::kSysmoduleBootFlag, "wb");
        if (fp) std::fclose(fp);
    } else {
        std::remove(sp::kSysmoduleBootFlag);
    }
}

class MainPresenceGui : public tsl::Gui {
public:
    MainPresenceGui()
    {
        sp::loadConfig(g_config);
        g_game = sp::detectActiveGameAndBattery();
        pendingInitialScan_ = true;
        refreshUiCache(true);
    }

    ~MainPresenceGui() override
    {
        g_worker.joinIfRunning();
    }

    tsl::elm::Element* createUI() override
    {
        auto* frame = new tsl::elm::OverlayFrame("SwitchPresence-OVL", "v2.1.3  •  Perfil Discord + CardsNX");
        auto* list = new tsl::elm::List();

        // 1. Painel de status ao vivo (zero alocacoes no draw a 60 FPS)
        list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            (void)h;
            const auto colAccent  = r->a({0xC, 0x8, 0xF, 0xF});
            const auto colTitle   = r->a(tsl::style::color::ColorText);
            const auto colMuted   = r->a({0xA, 0xA, 0xB, 0xF});
            const auto colOk      = r->a({0x5, 0xF, 0x8, 0xF});
            const auto colWarn    = r->a({0xF, 0xB, 0x4, 0xF});

            r->drawString(uiGameLine_.c_str(), false, x + 6, y + 22, 19, colTitle);
            r->drawString(uiMetaLine_.c_str(), false, x + 6, y + 44, 15, colMuted);
            r->drawString(uiAccLine_.c_str(), false, x + 6, y + 68, 15, uiAccFound_ ? colOk : colWarn);
            r->drawString(uiSysLine_.c_str(), false, x + 6, y + 92, 15, uiSysConnected_ ? colOk : colWarn);
            r->drawString(uiDetailLine_.c_str(), false, x + 6, y + 116, 14, colAccent);
            r->drawRect(x + 4, y + 130, w - 8, 1, r->a({0x5, 0x3, 0x8, 0xF}));
        }), 136);

        // 2. Controle do Perfil Discord (Sysmodule automatico em 2o plano)
        list->addItem(new tsl::elm::CategoryHeader("Perfil Discord (Automatico)"));

        btnToggleSysRun_ = new tsl::elm::ListItem("Sysmodule Agora", isSysmoduleRunning() ? "Parar" : "Iniciar");
        btnToggleSysRun_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                if (isSysmoduleRunning()) {
                    Result rc = stopSysmoduleNow();
                    if (R_SUCCEEDED(rc)) {
                        uiDetailLine_ = "Sysmodule parado";
                    } else {
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "Erro parar: 0x%X", static_cast<unsigned int>(rc));
                        uiDetailLine_ = buf;
                    }
                } else {
                    u64 pid = 0;
                    Result rc = launchSysmoduleNow(pid);
                    if (R_SUCCEEDED(rc)) {
                        uiDetailLine_ = "Sysmodule iniciado! Conectando...";
                    } else {
                        char buf[64];
                        std::snprintf(buf, sizeof(buf), "Erro iniciar: 0x%X", static_cast<unsigned int>(rc));
                        uiDetailLine_ = buf;
                    }
                }
                refreshSysmoduleStatusOnly();
                return true;
            }
            return false;
        });
        list->addItem(btnToggleSysRun_);

        auto* toggleSysEnabled = new tsl::elm::ToggleListItem("Presence no Perfil", g_config.sysmoduleEnabled);
        toggleSysEnabled->setStateChangedListener([this](bool enabled) {
            g_config.sysmoduleEnabled = enabled;
            sp::saveConfig(g_config);
            sp::triggerSysmoduleReload();
            uiDetailLine_ = enabled ? "Ativando no perfil do Discord..." : "Pausando presence no perfil...";
        });
        list->addItem(toggleSysEnabled);

        auto* toggleShowHome = new tsl::elm::ToggleListItem("Mostrar Home Menu", g_config.showHomeMenu);
        toggleShowHome->setStateChangedListener([this](bool enabled) {
            g_config.showHomeMenu = enabled;
            sp::saveConfig(g_config);
            sp::triggerSysmoduleReload();
            uiDetailLine_ = enabled ? "Home Menu visivel no perfil" : "Home Menu oculto (so jogos)";
        });
        list->addItem(toggleShowHome);

        auto* toggleBoot = new tsl::elm::ToggleListItem("Iniciar no Boot", isBootFlagEnabled());
        toggleBoot->setStateChangedListener([this](bool enabled) {
            setBootFlag(enabled);
            uiDetailLine_ = enabled ? "boot2.flag ativado (reinicie)" : "boot2.flag removido";
        });
        list->addItem(toggleBoot);

        btnReloadCardsNx_ = new tsl::elm::ListItem("Recarregar CardsNX", "Scan");
        btnReloadCardsNx_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                sp::loadConfig(g_config);
                g_game = sp::detectActiveGameAndBattery();
                sp::triggerSysmoduleReload();
                g_worker.startScanCardsNX(g_config);
                refreshUiCache(true);
                return true;
            }
            return false;
        });
        list->addItem(btnReloadCardsNx_);

        // 3. Configuracoes e Webhook opcional
        list->addItem(new tsl::elm::CategoryHeader("Conta e Webhook (Opcional)"));

        itemAccountSource_ = new tsl::elm::ListItem("Fonte da Conta", sp::AppConfig::accountSourceLabel(g_config.accountSource));
        itemAccountSource_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                int next = (static_cast<int>(g_config.accountSource) + 1) % 3;
                g_config.accountSource = static_cast<sp::AccountSource>(next);
                itemAccountSource_->setValue(sp::AppConfig::accountSourceLabel(g_config.accountSource));
                sp::saveConfig(g_config);
                sp::triggerSysmoduleReload();
                refreshUiCache(true);
                return true;
            }
            return false;
        });
        list->addItem(itemAccountSource_);

        btnSendNow_ = new tsl::elm::ListItem("Enviar Webhook", "Online");
        btnSendNow_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                g_game = sp::detectActiveGameAndBattery();
                g_worker.startSendPresence(g_config, g_game, false);
                refreshUiCache(true);
                return true;
            }
            return false;
        });
        list->addItem(btnSendNow_);

        btnSendOffline_ = new tsl::elm::ListItem("Webhook Offline", "Offline");
        btnSendOffline_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                g_game = sp::detectActiveGameAndBattery();
                g_worker.startSendPresence(g_config, g_game, true);
                refreshUiCache(true);
                return true;
            }
            return false;
        });
        list->addItem(btnSendOffline_);

        itemPayloadMode_ = new tsl::elm::ListItem("Modo Webhook", sp::AppConfig::payloadModeLabel(g_config.mode));
        itemPayloadMode_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                g_config.mode = (g_config.mode == sp::PayloadMode::DiscordWebhook)
                    ? sp::PayloadMode::CustomJson
                    : sp::PayloadMode::DiscordWebhook;
                itemPayloadMode_->setValue(sp::AppConfig::payloadModeLabel(g_config.mode));
                sp::saveConfig(g_config);
                return true;
            }
            return false;
        });
        list->addItem(itemPayloadMode_);

        // 4. Rodape
        list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            (void)w;
            (void)h;
            const auto colHint = r->a({0x9, 0x9, 0xA, 0xF});
            r->drawString("B ou +: Fechar  |  100% automatico via CardsNX", false, x + 6, y + 18, 13, colHint);
            r->drawString("sdmc:/config/SwitchPresence-OVL/config.ini", false, x + 6, y + 36, 13, colHint);
        }), 48);

        frame->setContent(list);
        return frame;
    }

    bool handleInput(u64 keysDown, u64 keysHeld, const HidTouchState& touchPos, HidAnalogStickState joyStickPosLeft, HidAnalogStickState joyStickPosRight) override
    {
        (void)keysHeld;
        (void)touchPos;
        (void)joyStickPosLeft;
        (void)joyStickPosRight;
        if (keysDown & (HidNpadButton_B | HidNpadButton_Plus)) {
            g_worker.requestCancel();
            tsl::goBack();
            return true;
        }
        return false;
    }

    void update() override
    {
        if (pendingInitialScan_) {
            pendingInitialScan_ = false;
            g_worker.startScanCardsNX(g_config);
        }

        // Atualiza status ao vivo do sysmodule a cada ~1 segundo (60 frames)
        if (++statusTickCounter_ >= 60) {
            statusTickCounter_ = 0;
            refreshSysmoduleStatusOnly();
        }

        uint32_t rev = g_worker.revision();
        if (rev != lastWorkerRev_) {
            lastWorkerRev_ = rev;
            refreshUiCache(false);
        }
    }

private:
    void refreshSysmoduleStatusOnly()
    {
        bool running = isSysmoduleRunning();
        bool installed = fileExists(sp::kSysmoduleNspPath);

        if (btnToggleSysRun_) {
            btnToggleSysRun_->setValue(running ? "Parar" : "Iniciar");
        }

        if (!installed) {
            uiSysConnected_ = false;
            uiSysLine_ = "Sysmodule: Nao instalado";
            return;
        }

        if (!running) {
            uiSysConnected_ = false;
            uiSysLine_ = "Sysmodule: Parado (clique Iniciar)";
            return;
        }

        sp::SysmoduleStatus st;
        if (sp::loadSysmoduleStatus(st) && st.valid) {
            uiSysConnected_ = st.connected;
            uiSysLine_ = "Perfil: " + sp::truncateUi(st.state, 30);
            if (!g_worker.isBusy()) {
                if (!st.detail.empty()) {
                    uiDetailLine_ = sp::truncateUi(st.detail, 38);
                } else if (st.connected) {
                    uiDetailLine_ = "Exibindo: " + sp::truncateUi(st.game, 28);
                } else {
                    uiDetailLine_ = "";
                }
            }
        } else {
            uiSysConnected_ = false;
            uiSysLine_ = "Perfil: Iniciando sysmodule...";
        }
    }

    void refreshUiCache(bool refreshGame)
    {
        if (refreshGame) {
            uiGameLine_ = sp::truncateUi(g_game.gameName, 30);

            char metaBuf[96];
            if (g_game.batteryAvailable) {
                std::snprintf(metaBuf, sizeof(metaBuf), "TID: %s  |  Bat: %u%%",
                              g_game.titleIdHex.c_str(), static_cast<unsigned int>(g_game.batteryPercent));
            } else {
                std::snprintf(metaBuf, sizeof(metaBuf), "TID: %s  |  Bat: N/A", g_game.titleIdHex.c_str());
            }
            uiMetaLine_ = metaBuf;
        }

        sp::CardsNxAccount acc = g_worker.getCardsNxAccount();
        uiAccFound_ = acc.found;
        uiAccLine_ = sp::truncateUi(acc.safeUiSummary(), 38);

        if (g_worker.state() == sp::WorkerState::SendingOnline ||
            g_worker.state() == sp::WorkerState::SendingOffline ||
            g_worker.getLastResult().httpCode != 0 ||
            g_worker.getLastResult().curlCode != 0) {
            std::string workerStatus = g_worker.getStatusText();
            if (!workerStatus.empty() && workerStatus != "Pronto") {
                uiDetailLine_ = sp::truncateUi(workerStatus, 38);
            }
        }

        refreshSysmoduleStatusOnly();

        if (btnSendNow_) {
            switch (g_worker.state()) {
                case sp::WorkerState::SendingOnline:
                    btnSendNow_->setValue("Enviando...");
                    break;
                default:
                    btnSendNow_->setValue("Online");
                    break;
            }
        }
    }

    bool pendingInitialScan_ = false;
    uint32_t lastWorkerRev_ = 0;
    int statusTickCounter_ = 0;

    bool uiAccFound_ = false;
    bool uiSysConnected_ = false;
    std::string uiGameLine_;
    std::string uiMetaLine_;
    std::string uiAccLine_;
    std::string uiSysLine_;
    std::string uiDetailLine_ = "Pronto";

    tsl::elm::ListItem* btnToggleSysRun_ = nullptr;
    tsl::elm::ListItem* btnSendNow_ = nullptr;
    tsl::elm::ListItem* btnSendOffline_ = nullptr;
    tsl::elm::ListItem* btnReloadCardsNx_ = nullptr;
    tsl::elm::ListItem* itemAccountSource_ = nullptr;
    tsl::elm::ListItem* itemPayloadMode_ = nullptr;
};

class SwitchPresenceOverlay : public tsl::Overlay {
public:
    void initServices() override
    {
        if (R_SUCCEEDED(timeInitialize())) {
            __libnx_init_time();
            timeExit();
        }
        sdmcMounted_ = (fsdevMountSdmc() == 0);
    }

    void exitServices() override
    {
        g_worker.joinIfRunning();
        if (sdmcMounted_) {
            fsdevUnmountAll();
            sdmcMounted_ = false;
        }
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override
    {
        return initially<MainPresenceGui>();
    }

private:
    bool sdmcMounted_ = false;
};

}  // namespace

int main(int argc, char** argv)
{
    return tsl::loop<SwitchPresenceOverlay>(argc, argv);
}
