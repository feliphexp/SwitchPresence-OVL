#include "game_detector.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace sp {

namespace {

constexpr u64 kHomeMenuTitleId = 0x0100000000001000ULL;

std::string formatTitleIdHex(u64 tid)
{
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016lX", static_cast<unsigned long>(tid));
    return std::string(buf);
}

}  // namespace

ActiveGameInfo detectActiveGameAndBattery()
{
    ActiveGameInfo info;

    // 1. Porcentagem da bateria via psm
    u32 charge = 0;
    if (R_SUCCEEDED(psmGetBatteryChargePercentage(&charge))) {
        info.batteryPercent = charge;
        info.batteryAvailable = true;
    }

    // 2. Processo e Title ID da aplicacao ativa via pmdmnt + pminfo
    u64 pid = 0;
    u64 programId = 0;
    if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && pid != 0 &&
        R_SUCCEEDED(pminfoGetProgramId(&programId, pid)) && programId != 0) {
        info.programId = programId;
        info.titleIdHex = formatTitleIdHex(programId);
        info.isHomeMenu = (programId == kHomeMenuTitleId);
    } else {
        info.programId = kHomeMenuTitleId;
        info.titleIdHex = formatTitleIdHex(kHomeMenuTitleId);
        info.gameName = "Home Menu";
        info.publisher = "Nintendo";
        info.isHomeMenu = true;
        return info;
    }

    if (info.isHomeMenu) {
        info.gameName = "Home Menu";
        info.publisher = "Nintendo";
        return info;
    }

    // 3. Nome legivel e publisher via NsApplicationControlData (alocacao temporaria liberada imediatamente)
    auto* controlData = static_cast<NsApplicationControlData*>(std::calloc(1, sizeof(NsApplicationControlData)));
    if (controlData != nullptr) {
        u64 actualSize = 0;
        Result rc = nsGetApplicationControlData(
            NsApplicationControlSource_Storage,
            info.programId,
            controlData,
            sizeof(NsApplicationControlData),
            &actualSize);

        if (R_SUCCEEDED(rc) && actualSize >= sizeof(controlData->nacp)) {
            NacpLanguageEntry* langEntry = nullptr;
            if (R_SUCCEEDED(nacpGetLanguageEntry(&controlData->nacp, &langEntry)) && langEntry != nullptr) {
                if (langEntry->name[0] != '\0') {
                    info.gameName = langEntry->name;
                }
                if (langEntry->author[0] != '\0') {
                    info.publisher = langEntry->author;
                }
            }
        }
        std::free(controlData);
    }

    if (info.gameName.empty()) {
        info.gameName = "Title " + info.titleIdHex;
    }
    if (info.publisher.empty()) {
        info.publisher = "Desconhecido";
    }

    return info;
}

}  // namespace sp
