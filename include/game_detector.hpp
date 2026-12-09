#pragma once

#include <switch.h>
#include <string>

namespace sp {

struct ActiveGameInfo {
    u64 programId = 0x0100000000001000ULL;
    std::string titleIdHex = "0100000000001000";
    std::string gameName = "Home Menu";
    std::string publisher = "Nintendo";
    bool isHomeMenu = true;
    u32 batteryPercent = 0;
    bool batteryAvailable = false;
};

// Detecta o jogo em execucao via pmdmnt + pminfo + ns (com fallback para Home Menu) e bateria via psm.
ActiveGameInfo detectActiveGameAndBattery();

}  // namespace sp
