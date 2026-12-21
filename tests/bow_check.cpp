// Standalone MSVC test. Link with src/hook.cpp. No game code is executed.
#include "../src/game_hooks.cpp"
#include <cassert>
ModConfig g_cfg;
void LogPrintf(const char*, ...) {}
static bool dead(void*) { return false; }
static Vec3* head(void*, Vec3* v) { *v = {1,2,3}; return v; }
static uintptr_t ai[512]{}, hm[64]{}, vt[128]{};
static void hit(void*, const void*) { *reinterpret_cast<float*>((char*)hm+0x78) -= 10; }
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    auto dll = LoadLibraryExW(argv[1], nullptr, DONT_RESOLVE_DLL_REFERENCES);
    assert(dll);
    g_gameDllBase = reinterpret_cast<uint8_t*>(dll);
    assert(ResolveGameLayout(g_gameDllBase, g_layout));
    auto len = ComputeSafeHookStolenLen(g_layout.fnUpdateEnemyBars);
    printf("roster=%llx bars=%llx len=%zu health=%x\n",
           g_layout.aimRoster-(uintptr_t)dll, g_layout.fnUpdateEnemyBars-g_gameDllBase,
           len, g_layout.offEnemyHealthMod);
    fflush(stdout);
    if (!g_layout.aimRoster || !g_layout.resolvedHealthMod || len < 14) return 3;
    const auto enemy = (uintptr_t)ai;
    uintptr_t list[] = {enemy}, roster[] = {(uintptr_t)list, 1};
    g_layout.aimRoster = (uintptr_t)roster;
    ai[g_layout.offEnemyHealthMod/8] = (uintptr_t)hm;
    hm[8] = enemy;
    float* hp = (float*)((char*)hm + 0x78);
    hp[0] = hp[1] = 100;
    ai[g_layout.offEnemyIsDeadSub/8] = ai[g_layout.offEnemyHeadSub/8] = (uintptr_t)vt;
    vt[8] = (uintptr_t)dead;
    vt[g_layout.offHeadVtblSlot/8] = (uintptr_t)head;
    // Test a secondary interface with a non-default offset and a bad locator.
    alignas(8) uint32_t image[32]{};
    auto savedBase = g_gameDllBase;
    auto savedSize = g_layout.gameDllSizeOfImage;
    g_gameDllBase = (uint8_t*)image;
    g_layout.gameDllSizeOfImage = sizeof(image);
    image[2] = 1;
    image[3] = 0x60;
    image[7] = 8;
    *(uintptr_t*)(image+16) = (uintptr_t)(image+2);
    ai[12] = (uintptr_t)(image+18);
    assert(CompleteGameObject(enemy+0x60) == enemy);
    image[7] = 0;
    assert(!CompleteGameObject(enemy+0x60));
    g_gameDllBase = savedBase;
    g_layout.gameDllSizeOfImage = savedSize;
    roster[1] = 0;
    SampleAimRoster(enemy);
    assert(g_enemies.at(enemy).curHP == 100);
    g_enemies.clear();
    roster[1] = 1;
    SampleAimRoster(0);
    assert(g_enemies.empty());
    SampleAimRoster(enemy);
    assert(g_enemies.at(enemy).curHP == 100 && g_popups.empty());
    g_hookTakeDamage.trampoline = (void*)hit;
    HkTakeDamage((void*)(enemy+0x18), nullptr);
    SampleAimRoster(enemy);
    assert(g_popups.size() == 1 && g_popups[0].amount == 10);
    g_enemies.clear();
    hp[0] = 70;
    SampleAimRoster(0);
    assert(g_popups.size() == 2 && g_popups.back().amount == 20);
    g_enemies.at(enemy).lastPopupTime = 0;
    hp[0] = 0;
    SampleAimRoster(enemy);
    SampleAimRoster(enemy);
    assert(g_popups.size() == 3 && g_popups.back().isKill && g_popups.back().amount == 70);
    g_enemies.clear();
    roster[1] = 2049;
    SampleAimRoster(0);
    assert(s_previous.empty());
    roster[1] = 1;
    hp[0] = 100;
    SampleAimRoster(0);
    g_cfg.enabled = false;
    SampleAimRoster(enemy);
    hp[0] = 50;
    g_cfg.enabled = true;
    SampleAimRoster(0);
    assert(g_popups.size() == 3 && g_enemies.empty());
    puts("PASS aim, secondary interface, duplicate suppression, delayed HP, kill, reset");
}
