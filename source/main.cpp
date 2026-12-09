// SwitchPresence-OVL - Tesla / Ultrahand Overlay (.ovl)
// Detecta o jogo ativo, reutiliza sessao Discord do CardsNX (com fallback INI)
// e envia status via HTTP POST (JSON) sem travar a UI do Tesla Menu.

#define TESLA_INIT_IMPL
#include <tesla.hpp>

#include "cardsnx_scanner.hpp"
#include "config.hpp"
#include "game_detector.hpp"
#include "json_utils.hpp"
#include "presence_client.hpp"

#include <cstdio>
#include <string>

namespace {

sp::AppConfig g_config;
sp::ActiveGameInfo g_game;
sp::PresenceWorker g_worker;

class MainPresenceGui : public tsl::Gui {
public:
    MainPresenceGui()
    {
        sp::loadConfig(g_config);
        g_game = sp::detectActiveGameAndBattery();
        pendingAutoSend_ = g_config.autoSendOnOpen;

        // Dispara varredura da conta CardsNX em background logo ao abrir
        if (!g_worker.startScanCardsNX(g_config)) {
            if (pendingAutoSend_) {
                pendingAutoSend_ = false;
                g_worker.startSendPresence(g_config, g_game, false);
            }
        }
    }

    ~MainPresenceGui() override
    {
        g_worker.joinIfRunning();
    }

    tsl::elm::Element* createUI() override
    {
        auto* frame = new tsl::elm::OverlayFrame("SwitchPresence-OVL", "v1.0.0  •  CardsNX + Webhook");
        auto* list = new tsl::elm::List();

        // 1. Painel de cabecalho: Jogo ativo, Title ID, Bateria, Conta CardsNX e Feedback em tempo real
        list->addItem(new tsl::elm::CustomDrawer([this](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            (void)h;
            const auto colAccent  = r->a({0xC, 0x8, 0xF, 0xF});  // Violeta claro
            const auto colTitle   = r->a(tsl::style::color::ColorText);
            const auto colMuted   = r->a({0xA, 0xA, 0xB, 0xF});
            const auto colOk      = r->a({0x5, 0xF, 0x8, 0xF});
            const auto colWarn    = r->a({0xF, 0xB, 0x4, 0xF});

            // Jogo detectado
            std::string gameLine = sp::truncateUi(g_game.gameName, 30);
            r->drawString(gameLine.c_str(), false, x + 6, y + 22, 19, colTitle);

            // Title ID + Bateria
            char metaBuf[96];
            if (g_game.batteryAvailable) {
                std::snprintf(metaBuf, sizeof(metaBuf), "TID: %s  |  Bat: %u%%",
                              g_game.titleIdHex.c_str(), static_cast<unsigned int>(g_game.batteryPercent));
            } else {
                std::snprintf(metaBuf, sizeof(metaBuf), "TID: %s  |  Bat: N/A", g_game.titleIdHex.c_str());
            }
            r->drawString(metaBuf, false, x + 6, y + 44, 15, colMuted);

            // Publisher
            std::string pubLine = "Pub: " + sp::truncateUi(g_game.publisher, 32);
            r->drawString(pubLine.c_str(), false, x + 6, y + 64, 14, colMuted);

            // Status da conta CardsNX (token sempre mascarado!)
            sp::CardsNxAccount acc = g_worker.getCardsNxAccount();
            std::string accLine = sp::truncateUi(acc.safeUiSummary(), 38);
            r->drawString(accLine.c_str(), false, x + 6, y + 88, 15, acc.found ? colOk : colWarn);

            // URL configurada (truncada)
            std::string urlDisplay = g_config.webhookUrl.empty()
                ? "URL: (nao configurada no config.ini)"
                : ("URL: " + sp::truncateUi(g_config.webhookUrl, 34));
            r->drawString(urlDisplay.c_str(), false, x + 6, y + 108, 14, colMuted);

            // Feedback em tempo real do worker HTTP/Scanner
            std::string stLine = "Status: " + sp::truncateUi(g_worker.getStatusText(), 34);
            r->drawString(stLine.c_str(), false, x + 6, y + 132, 15, colAccent);

            // Linha separadora sutil
            r->drawRect(x + 4, y + 144, w - 8, 1, r->a({0x5, 0x3, 0x8, 0xF}));
        }), 150);

        // 2. Acoes principais
        list->addItem(new tsl::elm::CategoryHeader("Acoes de Presence"));

        btnSendNow_ = new tsl::elm::ListItem("Enviar Status Agora", "Online");
        btnSendNow_->setClickListener([](u64 keys) {
            if (keys & HidNpadButton_A) {
                g_game = sp::detectActiveGameAndBattery();
                g_worker.startSendPresence(g_config, g_game, false);
                return true;
            }
            return false;
        });
        list->addItem(btnSendNow_);

        btnSendOffline_ = new tsl::elm::ListItem("Enviar Status: Offline / Encerrado");
        btnSendOffline_->setClickListener([](u64 keys) {
            if (keys & HidNpadButton_A) {
                g_game = sp::detectActiveGameAndBattery();
                g_worker.startSendPresence(g_config, g_game, true);
                return true;
            }
            return false;
        });
        list->addItem(btnSendOffline_);

        btnReloadCardsNx_ = new tsl::elm::ListItem("Recarregar Conta CardsNX", "SD Scan");
        btnReloadCardsNx_->setClickListener([](u64 keys) {
            if (keys & HidNpadButton_A) {
                sp::loadConfig(g_config);
                g_game = sp::detectActiveGameAndBattery();
                g_worker.startScanCardsNX(g_config);
                return true;
            }
            return false;
        });
        list->addItem(btnReloadCardsNx_);

        // 3. Configuracoes persistentes (salvas automaticamente em config.ini)
        list->addItem(new tsl::elm::CategoryHeader("Configuracoes (config.ini)"));

        itemAccountSource_ = new tsl::elm::ListItem("Fonte da Conta", sp::AppConfig::accountSourceLabel(g_config.accountSource));
        itemAccountSource_->setClickListener([this](u64 keys) {
            if (keys & HidNpadButton_A) {
                int next = (static_cast<int>(g_config.accountSource) + 1) % 3;
                g_config.accountSource = static_cast<sp::AccountSource>(next);
                itemAccountSource_->setValue(sp::AppConfig::accountSourceLabel(g_config.accountSource));
                sp::saveConfig(g_config);
                return true;
            }
            return false;
        });
        list->addItem(itemAccountSource_);

        auto* toggleAutoSend = new tsl::elm::ToggleListItem("Envio Automatico ao Abrir", g_config.autoSendOnOpen);
        toggleAutoSend->setStateChangedListener([](bool enabled) {
            g_config.autoSendOnOpen = enabled;
            sp::saveConfig(g_config);
        });
        list->addItem(toggleAutoSend);

        itemPayloadMode_ = new tsl::elm::ListItem("Modo de Payload", sp::AppConfig::payloadModeLabel(g_config.mode));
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

        // 4. Rodape com caminho do arquivo de configuracao no cartao SD
        list->addItem(new tsl::elm::CustomDrawer([](tsl::gfx::Renderer* r, s32 x, s32 y, s32 w, s32 h) {
            (void)w;
            (void)h;
            const auto colHint = r->a({0x9, 0x9, 0xA, 0xF});
            r->drawString("Edite no SD:", false, x + 6, y + 18, 13, colHint);
            r->drawString("sdmc:/config/SwitchPresence-OVL/config.ini", false, x + 6, y + 36, 13, colHint);
        }), 48);

        frame->setContent(list);
        return frame;
    }

    void update() override
    {
        // Quando o scan inicial do CardsNX terminar e auto_send_on_open=1, envia automaticamente!
        if (pendingAutoSend_ && !g_worker.isBusy()) {
            pendingAutoSend_ = false;
            g_worker.startSendPresence(g_config, g_game, false);
        }

        // Atualiza texto de estado no botao de envio sem bloquear o loop de renderizacao
        if (btnSendNow_) {
            switch (g_worker.state()) {
                case sp::WorkerState::SendingOnline:
                    btnSendNow_->setValue("Enviando...");
                    break;
                case sp::WorkerState::ScanningCardsNX:
                    btnSendNow_->setValue("Lendo SD...");
                    break;
                default:
                    btnSendNow_->setValue("Online");
                    break;
            }
        }
    }

private:
    bool pendingAutoSend_ = false;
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
        pmdmntInitialize();
        pminfoInitialize();
        nsInitialize();
        psmInitialize();
        g_worker.initNetwork();
    }

    void exitServices() override
    {
        g_worker.exitNetwork();
        psmExit();
        nsExit();
        pminfoExit();
        pmdmntExit();
    }

    std::unique_ptr<tsl::Gui> loadInitialGui() override
    {
        return initially<MainPresenceGui>();
    }
};

}  // namespace

int main(int argc, char** argv)
{
    return tsl::loop<SwitchPresenceOverlay>(argc, argv);
}
