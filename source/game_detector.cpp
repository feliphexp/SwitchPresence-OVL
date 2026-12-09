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

std::string safeBoundedString(const char* src, size_t maxLen)
{
    if (!src || maxLen == 0) return "";
    size_t len = ::strnlen(src, maxLen);
    return std::string(src, len);
}

}  // namespace

ActiveGameInfo detectActiveGameAndBattery()
{
    ActiveGameInfo info;

    // Abre sessao SM apenas durante a consulta e encerra psm/pminfo/ns imediatamente,
    // evitando segurar sessoes limitadas do Horizon OS enquanto o overlay fica aberto.
    bool smOk = R_SUCCEEDED(smInitialize());

    // 1. Porcentagem da bateria via psm
    if (smOk && R_SUCCEEDED(psmInitialize())) {
        u32 charge = 0;
        if (R_SUCCEEDED(psmGetBatteryChargePercentage(&charge))) {
            info.batteryPercent = charge;
            info.batteryAvailable = true;
        }
        psmExit();
    }

    // 2. Processo (pmdmnt ja iniciado) e Title ID via pmdmntGetProgramId (sem gastar sessao extra pminfo!)
    u64 pid = 0;
    u64 programId = 0;
    bool gotApp = false;
    if (R_SUCCEEDED(pmdmntGetApplicationProcessId(&pid)) && pid != 0) {
        if (R_SUCCEEDED(pmdmntGetProgramId(&programId, pid)) && programId != 0) {
            gotApp = true;
        } else if (smOk && R_SUCCEEDED(pminfoInitialize())) {
            if (R_SUCCEEDED(pminfoGetProgramId(&programId, pid)) && programId != 0) {
                gotApp = true;
            }
            pminfoExit();
        }
    }

    if (gotApp) {
        info.programId = programId;
        info.titleIdHex = formatTitleIdHex(programId);
        info.isHomeMenu = (programId == kHomeMenuTitleId);
    } else {
        info.programId = kHomeMenuTitleId;
        info.titleIdHex = formatTitleIdHex(kHomeMenuTitleId);
        info.gameName = "Home Menu";
        info.publisher = "Nintendo";
        info.isHomeMenu = true;
        if (smOk) smExit();
        return info;
    }

    if (info.isHomeMenu) {
        info.gameName = "Home Menu";
        info.publisher = "Nintendo";
        if (smOk) smExit();
        return info;
    }

    // 3. Nome legivel e publisher via NsApplicationControlData (sessao ns aberta e fechada na hora)
    if (smOk && R_SUCCEEDED(nsInitialize())) {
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
                    info.gameName = safeBoundedString(langEntry->name, sizeof(langEntry->name));
                    info.publisher = safeBoundedString(langEntry->author, sizeof(langEntry->author));
                }
            }
            std::free(controlData);
        }
        nsExit();
    }

    if (smOk) smExit();

    if (info.gameName.empty()) {
        info.gameName = "Title " + info.titleIdHex;
    }
    if (info.publisher.empty()) {
        info.publisher = "Desconhecido";
    }

    return info;
}

}  // namespace sp
