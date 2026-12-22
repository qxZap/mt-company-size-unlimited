// Company Size Unlimited -- more company vehicles, as plugins\mt_plugin_CompanySizeUnlimited.dll.
//
// Two separate caps:
//
// Owned: a company buys vehicle slots (ServerAddCompanyVehicleSlot), counted in
// MTCompany.AddedVehicleSlots. The add refuses at 15 -- `cmp ecx, 0xf; jge` right after
// reading +0x78 -- and the company screen has its own copy of the test that shows the
// "max" message instead of the price. Both constants are rewritten to MaxBoughtSlots.
// Price: the game charges mh.companyVehicleSlotCostBase * (bought + 1)^mh.companyVehicleSlotCostPow
// (screen and server alike), which passes 2 million a slot past 40. [CompanySlots] SlotCostBase
// (50000) and SlotCostPow (0 = flat) are written into those two cvars in memory, every 2 s: the
// price function (found by signature) reads each through a global pointer, which is where they are.
// UserEngine.ini does not work on a client (tried 27 Nov: still charged 1.6 million).
// shortcut: on someone else's server their price is charged; the screen here still shows ours.
//
// Usable: slots = 5 + min(bought, 15), inlined at five more sites: the two server checks
// that add a vehicle, the screen's check, the "n / max" counter, and the save load, which
// stops reading vehicles at that number. Their 15 is rewritten too, so the counter shows
// 5 + what was really bought.
//
// Ids: each vehicle takes the first free id from 1 to 20, and the save load skips any id
// outside that. Both are raised to the same total, or vehicle 21 is refused and lost on
// reload. The list itself is a ListView, so the screen needs no change.
//
// Spawned: MotorTownGameState.Net_ServerConfig (MTServerRuntimeConfig) holds the spawn
// caps the game enforces. In single player / as host there is no dedicated-server json,
// so they are raised here to at least the ini values. A dedicated server sets its own
// in DedicatedServerConfig.json (this plugin on the server raises them the same way).
//
// Settings: Binaries\Win64\company_size_unlimited.ini, [CompanySlots].
//
// shortcut: the owned cap is checked by whoever runs the company -- single player, the
// host, or the dedicated server. A client of a vanilla server keeps vanilla's 15.

#include <mutex>
#include <vector>
#include "../include/mt_plugin.hpp"

using namespace mt;

struct Patch { const char* what; const char* sig; int at; bool required; int plus; };  // writes MaxBoughtSlots + plus
static const Patch PATCHES[] = {
    // mov ecx,[rax+78h]; mov qword [rax+?],0; cmp ecx,0Fh; jge  -- the add itself
    {"buy slot (server)", "8B 48 78 48 C7 80 ?? ?? 00 00 00 00 00 00 83 F9 0F 7D", 16, true},
    // test rax,rax; jz; cmp dword [rax+78h],0Fh; jl; lea rdx,[msg]  -- the company screen
    {"buy slot (screen)", "48 85 C0 0F 84 ?? ?? ?? ?? 83 78 78 0F 7C ?? 48 8D 15", 12, false},
    // mov r,0Fh; cmp [r+78h],r; cmovl r,[r+78h]  -- the 5 + min(bought, 15) sites
    {"add vehicle (server)", "B9 0F 00 00 00 39 48 78 0F 4C 48 78", 1, true},
    {"add vehicle (server 2)", "BA 0F 00 00 00 39 50 78 0F 4C 50 78", 1, true},
    {"add vehicle (screen)", "41 B8 0F 00 00 00 41 8B ?? 44 39 40 78", 2, false},
    {"counter", "B9 0F 00 00 00 48 89 5C 24 30 39 4F 78", 1, false},
    {"save load", "B9 0F 00 00 00 48 89 9C 24 ?? ?? 00 00 48 89 B4 24 ?? ?? 00 00 33 F6 41 39 4D 78", 1, true},
    // inc rdi; cmp rdi,14h; jg  -- the first free id, 1 to 20
    {"vehicle id", "48 FF C7 48 83 FF 14 7F ?? 48 8B C2", 6, true, 5},
    // lea rax,[r8-1]; cmp rax,13h; ja  -- the save load drops an id outside 1 to 20
    {"vehicle id (save load)", "49 8D 40 FF 48 83 F8 13 0F 87", 7, true, 4},
};

// 12-15: a company stopped at 52 vehicles out (the 53rd got no driver). VehicleSpawnLimitMode "Legacy" (the game's own text:
// "Legacy uses the existing per-player limit") counts company vehicles against MaxVehiclePerPlayer, not the three fields
// after it, so that one is raised too.
static const char* SPAWN_FIELDS[] = {"MaxSpawnedCompanyVehiclesPerCompany",
                                     "MaxSpawnedCorporationVehiclesPerCorporation",
                                     "MaxSpawnedManagedFleetVehiclesTotal",
                                     "MaxVehiclePerPlayer"};
static const int NF = 4;
static int want[NF], oField[NF], oCfg = -1, oMode = -1;
static uintptr_t cGameState;
static std::mutex lock;
static std::vector<uintptr_t> states;

// The loader owns the ini files: it merges every plugin's values into one
// file, so two plugins that set the same key do not overwrite each other.
static int setting(const wchar_t* key, int def) {
    int n = iniInt(L"company_size_unlimited.ini", L"CompanySlots", key, def);
    MT_LOG("setting %ls = %d", key, n);
    return n;
}

static void raise(void*) {
    std::lock_guard<std::mutex> g(lock);
    for (uintptr_t gs : states) {
        uintptr_t cfg = gs + oCfg;
        static bool shown;
        if (!shown && oMode >= 0) { shown = true; MT_LOG("VehicleSpawnLimitMode %d, MaxVehiclePerPlayer %d", (int)get<uint8_t>(cfg + oMode), get<int>(cfg + oField[3])); }
        for (int i = 0; i < NF; i++) {
            int cur = get<int>(cfg + oField[i]);
            if (cur >= want[i]) continue;
            wr(cfg + oField[i], &want[i], 4);
            MT_LOG("%s %d -> %d", SPAWN_FIELDS[i], cur, want[i]);
        }
    }
}

// 12-15: the company list's "number" sort reads as random. A new vehicle takes the first free number from 1, so after a
// sale it lands in the gap. The search now starts above the highest number in use, and only falls back to the first free
// one once that would pass the top. The game's own loop then checks the number (free, by construction) as before.
// mov ebx,1; movsxd rax,[r15+0B8h] (count); mov edi,ebx (start); imul r8,rax,1D0h (464-byte entries in 0.7.21, id first)
static void nextNumber(int top) {
    auto hits = find_sig("BB 01 00 00 00 49 63 87 B8 00 00 00 8B FB 4C 69 C0 D0 01 00 00");
    if (hits.size() != 1) { MT_LOG("vehicle number: not here (%d matches) -- new vehicles fill gaps as in vanilla", (int)hits.size()); return; }
    uintptr_t at = hits[0] + 12, back = at + 9;
    uint8_t* stub = nullptr;
    for (uintptr_t q = (at & ~(uintptr_t)0xFFFF) - 0x10000; at - q < 0x70000000 && !stub; q -= 0x10000)
        stub = (uint8_t*)VirtualAlloc((void*)q, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!stub) { MT_LOG("vehicle number: no memory by the exe -- vanilla"); return; }
    uint8_t code[] = {
        0x4C, 0x69, 0xC0, 0xD0, 0x01, 0x00, 0x00,   // imul r8,rax,1D0h      (the original)
        0x48, 0x89, 0xD0,                           // mov rax,rdx           (rax, rcx: set again right after)
        0x4A, 0x8D, 0x0C, 0x02,                     // lea rcx,[rdx+r8]
        0x31, 0xFF,                                 // xor edi,edi
        0x48, 0x39, 0xC8,                           // L: cmp rax,rcx
        0x73, 0x10,                                 //    jae done
        0x48, 0x39, 0x38,                           //    cmp [rax],rdi
        0x7E, 0x03,                                 //    jle skip
        0x48, 0x8B, 0x38,                           //    mov rdi,[rax]       (the highest id so far)
        0x48, 0x05, 0xD0, 0x01, 0x00, 0x00,         // skip: add rax,1D0h
        0xEB, 0xEB,                                 //    jmp L
        0x48, 0xFF, 0xC7,                           // done: inc rdi
        0x48, 0x83, 0xFF, (uint8_t)top,             //    cmp rdi,top
        0x7E, 0x05,                                 //    jle ok
        0xBF, 0x01, 0x00, 0x00, 0x00,               //    mov edi,1           (full at the top: first free, as vanilla)
        0xFF, 0x25, 0, 0, 0, 0,                     // ok: jmp [back]
    };
    memcpy(stub, code, sizeof code); memcpy(stub + sizeof code, &back, 8);
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof code + 8);
    uint8_t j[9] = {0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
    int32_t rel = (int32_t)((intptr_t)stub - (intptr_t)(at + 5)); memcpy(j + 1, &rel, 4);
    bool ok = api->patch_bytes(at, j, 9) != 0;
    MT_LOG("vehicle number: %s -- a new vehicle takes the number after the highest (up to %d)", ok ? "patched" : "FAILED to write", top);
}

static DWORD WINAPI run(LPVOID) {
    MT_LOG("Company Size Unlimited loaded");
    int bought = setting(L"MaxBoughtSlots", 95);  // vanilla 15
    want[0] = setting(L"MaxSpawnedPerCompany", 100);
    want[1] = setting(L"MaxSpawnedPerCorporation", 100);
    want[2] = setting(L"MaxSpawnedManagedFleetTotal", 500);
    want[3] = setting(L"MaxVehiclePerPlayer", 150);   // personal + company vehicles out, in the Legacy limit mode
    if (bought > 122) { MT_LOG("MaxBoughtSlots %d is over the 122 the patches can hold -- using 122", bought); bought = 122; }

    for (auto& p : PATCHES) {
        auto hits = find_sig(p.sig);
        if (hits.size() != 1) {
            MT_LOG("%s: %s (%d matches) -- left vanilla", p.what, p.required ? "FAILED" : "not here", (int)hits.size());
            continue;
        }
        uint8_t b = (uint8_t)(bought + p.plus);
        bool ok = api->patch_bytes(hits[0] + p.at, &b, 1);
        MT_LOG("%s: %s at %p, now %d", p.what, ok ? "patched" : "FAILED to write", (void*)(hits[0] + p.at), bought + p.plus);
    }

    nextNumber(bought + 5);

    int costBase = setting(L"SlotCostBase", 50000);
    float costPow = (float)iniNum(L"company_size_unlimited.ini", L"CompanySlots", L"SlotCostPow", 0);
    MT_LOG("setting SlotCostPow = %g", costPow);
    // sub rsp,28h; mov eax,[rcx+78h]; inc eax; movd xmm0,eax; mov rax,[pow ptr]; ... call pow; mov rax,[base ptr]
    uintptr_t gPow = 0, gBase = 0;
    {
        auto hits = find_sig("48 83 EC 28 8B 41 78 FF C0 66 0F 6E C0 48 8B 05 ?? ?? ?? ?? F3 0F E6 C0 F3 0F 10 08 0F 5A C9 E8 ?? ?? ?? ?? 48 8B 05");
        if (hits.size() == 1) {
            uintptr_t f = hits[0];
            gPow = f + 20 + get<int32_t>(f + 16);
            gBase = f + 43 + get<int32_t>(f + 39);
            MT_LOG("slot price function at %p", (void*)f);
        } else MT_LOG("slot price: FAILED (%d matches) -- the game's rising price stays", (int)hits.size());
    }

    if (!api->wait_engine(INFINITE)) { MT_LOG("FAILED: no engine -- spawn caps stay as they are"); return 0; }
    cGameState = api->find_object("Class", "MotorTownGameState", "/Script/MotorTown");
    uintptr_t sCfg = api->find_object("ScriptStruct", "MTServerRuntimeConfig", "/Script/MotorTown");
    oCfg = off(cGameState, "Net_ServerConfig");
    bool ok = cGameState && sCfg && oCfg >= 0;
    for (int i = 0; i < NF; i++) ok = ok && (oField[i] = off(sCfg, SPAWN_FIELDS[i])) >= 0;
    oMode = off(sCfg, "VehicleSpawnLimitMode");
    if (!ok) { MT_LOG("FAILED: MotorTownGameState.Net_ServerConfig not found -- spawn caps stay as they are"); return 0; }
    MT_LOG("Net_ServerConfig at +%x (company +%x, corporation +%x, fleet +%x)", oCfg, oField[0], oField[1], oField[2]);

    int at = -1;
    for (;;) {  // the game state is rebuilt with every world load
        if (api->stopping()) return 0;   // the game is closing: this thread ends with it
        if (gPow && gBase) {   // the cvars' data, set once they are registered; put back if something resets them
            uintptr_t pPow = get<uintptr_t>(gPow), pBase = get<uintptr_t>(gBase);
            if (pPow && pBase && (get<float>(pPow) != costPow || get<int>(pBase) != costBase)) {
                MT_LOG("slot price cvars were base %d, pow %g -> %d, %g", get<int>(pBase), get<float>(pPow), costBase, costPow);
                wr(pPow, &costPow, 4); wr(pBase, &costBase, 4);
            }
        }
        std::vector<uintptr_t> found;
        uintptr_t known = at >= 0 ? api->object(at) : 0;
        if (known && api->is_a(classOf(known), cGameState)) found.push_back(known);
        for (int i = 0, n = found.empty() ? api->num_objects() : 0; i < n; i++) {
            uintptr_t o = api->object(i);
            if (o && !isCDO(o) && api->is_a(classOf(o), cGameState)) { found.push_back(o); at = i; }
        }
        if (!found.empty() && api->game_thread_ready()) {
            { std::lock_guard<std::mutex> g(lock); states.swap(found); }
            api->run_on_game_thread(raise, nullptr);
        }
        Sleep(2000);
    }
}

extern "C" __declspec(dllexport) int PluginInit(const MtApi* a) {
    if (!attach(a)) return 1;
    MoveFileW((gameDir() + L"company_slots.ini").c_str(), (gameDir() + L"company_size_unlimited.ini").c_str());  // settings from before the rename
    // 27 Nov: an earlier build put the price cvars in UserEngine.ini, which a client does not take; take them out
    std::wstring user = gameDir() + L"..\\..\\Config\\UserEngine.ini";
    for (auto k : {L"mh.companyVehicleSlotCostBase", L"mh.companyVehicleSlotCostPow"})
        WritePrivateProfileStringW(L"ConsoleVariables", k, nullptr, user.c_str());
    if (iniDisabled(L"company_size_unlimited.ini")) return 0;
    CloseHandle(CreateThread(nullptr, 0, run, nullptr, 0, nullptr));
    return 0;
}
