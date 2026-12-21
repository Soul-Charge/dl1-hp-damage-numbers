// Standalone MSVC test. Link with src/hook.cpp. No game code is executed.
#include "../src/game_hooks.cpp"
#include <cassert>
ModConfig g_cfg;
void LogPrintf(const char*, ...) {}
static bool dead(void*) { return false; }
static Vec3* head(void*, Vec3* v) { *v = {1,2,3}; return v; }
static uintptr_t ai[512]{}, hm[64]{}, vt[128]{};
static bool obstructed = false;
static unsigned rays = 0;
static float scaled(uintptr_t, int which) { assert(which == -1); return 400024.25f; }
static unsigned char ray(uintptr_t player, unsigned char mask, void*, const Vec3&, Vec3& end,
                         unsigned short, uintptr_t ignore, unsigned, unsigned, int) {
    assert(mask == 0x37 && player == ignore + 0x10 && end.z < 3.f);
    ++rays;
    return obstructed;
}
static Mtx44 camera{};
static const Mtx44* matrix(void*) { return &camera; }
static Vec3* position(void*, Vec3* out) { *out = {}; return out; }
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
    printf("playerRoot=%llx offset=%x scaledMax=%d\n", g_layout.playerRoot-(uintptr_t)dll,
           g_layout.playerOffset, g_layout.hasScaledMax);
    if (!g_layout.playerRoot || !g_layout.playerOffset || !g_layout.hasScaledMax) return 4;
    g_layout.hasScaledMax = false;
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
    camera.m[0] = camera.m[5] = camera.m[14] = 1;
    AimChoice aim;
    ConsiderAim(aim, 1, {0,0,-1}, camera, {});
    ConsiderAim(aim, 2, {0,0,80}, camera, {});
    ConsiderAim(aim, 3, {1,0,5}, camera, {});
    assert(!aim.ai);
    ConsiderAim(aim, 4, {0,0,10}, camera, {});
    assert(aim.ai == 4);
    ConsiderAim(aim, 5, {0,1,3}, camera, {});
    assert(aim.ai == 5 && fabsf(aim.point.y) < 0.001f);
    uintptr_t dummy[2]{}, ptr = (uintptr_t)dummy;
    dummy[1] = ptr;
    g_layout.playerRoot = g_layout.addrGGamePtr = (uintptr_t)&ptr;
    g_layout.playerOffset = g_layout.offGameSession = g_layout.offSessionCamMgr =
        g_layout.offCamMgrCamera = sizeof(uintptr_t);
    g_fnGetCombinedMatrix = matrix;
    g_fnGetCameraPos = position;
    camera.m[3] = -1; camera.m[7] = -1;
    s_ray = ray;
    hp[0] = 399232.25f;
    hp[1] = 4000.25f;
    g_gameDllBase = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
    g_layout.gameDllSizeOfImage = 0x1000000;
    g_layout.hasScaledMax = true;
    ai[0] = (uintptr_t)vt;
    vt[0x148/8] = (uintptr_t)scaled;
    obstructed = true;
    SampleAimRoster(0);
    assert(rays == 1 && g_enemies.empty());
    obstructed = false;
    SampleAimRoster(0);
    assert(rays == 2 && g_enemies.at(enemy).curHP == hp[0] && g_enemies.at(enemy).maxHP == 400024.25f);
    SampleAimRoster(enemy);
    assert(rays == 2 && g_popups.size() == 3);
    HkTakeDamage((void*)(enemy+0x18), nullptr);
    assert(g_enemies.at(enemy).maxHP == 400024.25f && g_popups.size() == 4);
    puts("PASS crosshair, torso, obstacle, native priority, scaled health");
    puts("PASS aim, secondary interface, duplicate suppression, delayed HP, kill, reset");
}
