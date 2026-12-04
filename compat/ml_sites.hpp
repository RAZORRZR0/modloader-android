// Translation of the PC (gta_sa.exe 1.0 US) addresses that upstream plugins use into GTA SA Android 2.11 terms.
// No Android addresses: a site maps either to an exported libGame.so symbol (functions, hooks, globals)
// or, for file-open detours, to the game paths that PC call site opened (every Android read goes through NvFOpen).
// PC names come from gtasa-pc-matching tools/report/functions.csv; Android names are libGame.so's dynamic exports.
#pragma once
#include <cstdint>
#include <cstring>

struct ml_site
{
    uintptr_t   pc;
    const char* sym;        // exported symbol the site calls/hooks/reads, or nullptr
    const char* paths;      // file detour: '|'-separated fnmatch patterns of game paths (as NvFOpen sees them)
    bool        basename;   // file detour: PC passed only the file name here (the game did CFileMgr::SetDir first)
};

inline const ml_site* ml_find_site(uintptr_t pc)
{
    static const ml_site sites[] = {
        // ---- functions called or hooked ----
        { 0x5B6890, "_ZN17CVehicleModelInfo18LoadVehicleColoursEv" },
        { 0x5599B0, "_ZN6CStats23LoadActionReactionStatsEv" },
        { 0x5B65A0, "_ZN17CVehicleModelInfo19LoadVehicleUpgradesEv" },
        { 0x5A7B30, "_ZN8CClothes15LoadClothesFileEv" },
        { 0x7187C0, "_ZN5CFont14LoadFontValuesEv" },
        { 0x5BF400, "_ZN29CDecisionMakerTypesFileLoader24LoadDefaultDecisionMakerEv" },
        { 0x5BEDC0, "_ZN16CTaskSimpleFight13LoadMeleeDataEv" },
        { 0x5BD830, "_ZN16cHandlingDataMgr16LoadHandlingDataEv" },
        { 0x5BB890, "_ZN9CPedStats12LoadPedStatsEv" },
        { 0x461100, "_ZN11CRoadBlocks4InitEv" },
        { 0x5DD780, "_ZN9CPlantMgr12ReloadConfigEv" },
        { 0x5BC090, "_ZN9CPopCycle10InitialiseEv" },
        { 0x55F420, "_ZN14SurfaceInfos_c4InitEv" },
        { 0x6EAE80, "_ZN11CWaterLevel20WaterLevelInitialiseEv" },
        { 0x49AE30, "_ZN9CShopping16RemoveLoadedShopEv" },
        { 0x49BBE0, "_ZN9CShopping8LoadShopEPKc" },
        { 0x5BCFE0, "_ZN11CPopulation13LoadPedGroupsEv" },
        { 0x5BD1A0, "_ZN11CPopulation13LoadCarGroupsEv" },
        { 0x5BF750, "_ZN11CWeaponInfo10InitialiseEv" },
        { 0x4C5940, "_ZN10CModelInfo12GetModelInfoEPKcPi" },
        { 0x464D50, "_ZN11CTheScripts18IsPlayerOnAMissionEv" },
        { 0x731850, "_ZN9CTxdStore11FindTxdSlotEPKc" },
        { 0x748CFB, "_Z14InitialiseGamev" },                      // WinMain -> InitialiseGame()
        { 0x5B9030, "_ZN11CFileLoader9LoadLevelEPKc" },          // hooked whole on Android (std.data lazy_gta.cpp)
        { 0x5BBAC0, "_ZN10CTimeCycle10InitialiseEb" },            // takes a bool on both; upstream called it with none
        { 0x5B5360, "_ZN11CObjectData10InitialiseEPcb" },         // PC (char*), Android (char*, bool)
        { 0x5B925F, "_ZN11CObjectData10InitialiseEPcb" },         // LoadLevel -> CObjectData::Initialise

        // ---- globals (mem_ptr) ----
        { 0xB79538, "g_surfaceInfos" },
        { 0xA9A7D8, "_ZN9CShopping13ms_shopLoadedE" },

        // ---- file-open detours ----
        { 0x6A0228, nullptr, "text/*.gxt", true },                // CText::Load
        { 0x69FD5A, nullptr, "text/*.gxt", true },                // CText::LoadMissionText
        { 0x468EC9, nullptr, "data/script/*", true },             // CTheScripts::Init (main.scm; Android: mainv1.scm)
        { 0x489A4A, nullptr, "data/script/*", true },             // LOAD_AND_LAUNCH_MISSION_INTERNAL
        { 0x5C24B1, nullptr, "models/effects.fxp" },
        { 0x55D100, nullptr, "data/surface.dat" },
        { 0x5B5444, nullptr, "data/object.dat" },
        { 0x5BB89F, nullptr, "data/pedstats.dat" },
        { 0x5BD850, nullptr, "data/handling.cfg" },
        { 0x5BE68A, nullptr, "data/weapon.dat" },
        { 0x608B45, nullptr, "data/ped.dat" },
        { 0x461125, nullptr, "data/paths/roadblox.dat" },
        { 0x55988F, nullptr, "data/statdisp.dat" },
        { 0x5599D8, nullptr, "data/ar_stats.dat" },
        { 0x55EBA4, nullptr, "data/surfinfo.dat" },
        { 0x55F2C1, nullptr, "data/surfaud.dat" },
        { 0x5A3154, nullptr, "data/procobj.dat" },
        { 0x5A7B54, nullptr, "data/clothes.dat" },
        { 0x5B65BE, nullptr, "data/carmods.dat" },
        { 0x5B68AB, nullptr, "data/carcols.dat" },
        { 0x5B8428, nullptr, "*.ide" },                           // CFileLoader::LoadObjectTypes
        { 0x5B871A, nullptr, "*.ipl" },                           // CFileLoader::LoadScene
        { 0x5B905E, nullptr, "data/gta.dat|data/default.dat" },   // CFileLoader::LoadLevel
        { 0x5BBADE, nullptr, "data/timecyc.dat" },
        { 0x5BC0AE, nullptr, "data/popcycle.dat" },
        { 0x5BC92B, nullptr, "data/animgrp.dat" },
        { 0x5BCCDE, nullptr, "stream.ini" },
        { 0x5BCFFB, nullptr, "data/pedgrp.dat" },                 // CPopulation::LoadPedGroups
        { 0x5BD1BB, nullptr, "data/cargrp.dat" },                 // CPopulation::LoadCarGroups
        { 0x5BEF47, nullptr, "data/melee.dat" },
        { 0x5C0297, nullptr, "data/furnitur.dat" },
        { 0x5DD3D1, nullptr, "data/plants.dat" },
        { 0x6076CE, nullptr, "data/decision/*" },
        { 0x6EAF4D, nullptr, "data/water.dat|data/water1.dat" },
        { 0x7187DB, nullptr, "data/fonts.dat" },
        { 0x49B6AF, nullptr, "data/shopping.dat" },               // CShopping::LoadStats
        { 0x49B93F, nullptr, "data/shopping.dat" },               // CShopping::LoadPrices
        { 0x49BC98, nullptr, "data/shopping.dat" },               // CShopping::LoadShop
        { 0x6F7470, nullptr, "data/paths/tracks.dat" },
        { 0x6F74BC, nullptr, "data/paths/tracks2.dat" },
        { 0x6F7496, nullptr, "data/paths/tracks3.dat" },
        { 0x6F74E2, nullptr, "data/paths/tracks4.dat" },
    };
    for (auto& s : sites) if (s.pc == pc) return &s;
    return nullptr;
}
