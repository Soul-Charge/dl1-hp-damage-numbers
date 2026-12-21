#include "game_hooks.h"
#include "config.h"
#include "hook.h"
#include <unordered_map>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <atomic>

// Hook callbacks can arrive between Present calls, including during device loss.
static std::atomic<unsigned> s_hud{0}, s_damage{0}, s_resolved{0}, s_hits{0}, s_spawned{0};
static std::atomic<unsigned> s_scans{0}, s_targets{0}, s_fallback{0}, s_deltas{0};
static std::atomic<unsigned> s_candidates{0}, s_blocked{0}, s_picked{0};
BowEvents TakeBowEvents() {
    return {s_hud.exchange(0), s_damage.exchange(0), s_resolved.exchange(0),
            s_hits.exchange(0), s_spawned.exchange(0), s_scans.exchange(0),
            s_targets.exchange(0), s_fallback.exchange(0), s_deltas.exchange(0),
            s_candidates.exchange(0), s_blocked.exchange(0), s_picked.exchange(0)};
}

// ---- Engine & GameDLL types ----
using FnGetCombinedMatrix = const Mtx44* (__fastcall*)(void* cam);
using FnGetCameraPos      = Vec3* (__fastcall*)(void* cam, Vec3* out);
using FnSetVisible        = void (__fastcall*)(void* uiObj, bool visible);
using FnTakeDamage        = void (__fastcall*)(void* controlObj, const void* dmgInfo);
using FnHudEnemyHpUpdate  = void (__fastcall*)(void* item, void* enemy, float curHP, float maxHP,
                                               float curArmor, float maxArmor, int level);

static uint8_t* g_gameDllBase   = nullptr;
static uint8_t* g_engineDllBase = nullptr;
static ResolvedGameLayout g_layout;

static FnGetCombinedMatrix g_fnGetCombinedMatrix = nullptr;
static FnGetCameraPos      g_fnGetCameraPos      = nullptr;
static FnSetVisible        g_fnSetVisible        = nullptr;

static InlineHook g_hookHudHp;
static InlineHook g_hookTakeDamage;
static InlineHook g_hookBars;

static SRWLOCK g_stateLock = SRWLOCK_INIT;
static std::unordered_map<uintptr_t, TrackedEnemy> g_enemies;
static std::vector<DamagePopup> g_popups;
static uint32_t g_rngState = 0x12345678u;

static float NextRandFloat(float lo, float hi);

static void SpawnDamagePopupLocked(const Vec3& headPos, float dealt, float maxHP, bool isKill) {
    if (!g_cfg.showDamageNumbers || dealt < g_cfg.minDamage) return;
    DamagePopup pop;
    pop.worldPos = headPos;
    // Slightly below top of head (face/upper chest area) + small 3D jitter
    pop.worldPos.y -= 0.15f;
    pop.worldPos.x += NextRandFloat(-0.18f, 0.18f);
    pop.worldPos.z += NextRandFloat(-0.18f, 0.18f);
    pop.amount = dealt;
    pop.age = 0.0f;
    pop.duration = g_cfg.dmgDuration;
    pop.screenOffsetX = NextRandFloat(-14.0f, 14.0f);
    pop.screenVelX = NextRandFloat(-22.0f, 22.0f);
    pop.screenOffsetY = 0.0f;
    pop.isKill = isKill;
    pop.isCrit = (maxHP > 0.0f && dealt >= maxHP * g_cfg.critHpRatio)
                 || (dealt >= g_cfg.critMinDamage);

    if (g_popups.size() >= 64) {
        g_popups.erase(g_popups.begin());
    }
    g_popups.push_back(pop);
    ++s_spawned;
}

static double GetNowSeconds() {
    static LARGE_INTEGER freq = {};
    if (freq.QuadPart == 0) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return static_cast<double>(now.QuadPart) / static_cast<double>(freq.QuadPart);
}

static float NextRandFloat(float lo, float hi) {
    // Simple xorshift32
    uint32_t x = g_rngState;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rngState = x;
    float t = static_cast<float>(x & 0xFFFFu) / 65535.0f;
    return lo + t * (hi - lo);
}

// ---- SEH-safe memory helpers ----
static bool SafeReadPtr(uintptr_t addr, uintptr_t& out) {
    if (addr < 0x10000 || addr > 0x00007FFFFFFFFFFFULL) return false;
    __try {
        out = *reinterpret_cast<uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeReadFloat(uintptr_t addr, float& out) {
    if (addr < 0x10000 || addr > 0x00007FFFFFFFFFFFULL) return false;
    __try {
        out = *reinterpret_cast<float*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Calls the game's own AI IsDead() check: (enemy + offEnemyIsDeadSub)->vtable[0x40](enemy + offEnemyIsDeadSub)
static bool SafeIsEnemyDead(uintptr_t enemy) {
    if (enemy < 0x10000) return true;
    __try {
        void* sub = reinterpret_cast<void*>(enemy + g_layout.offEnemyIsDeadSub);
        uintptr_t vtbl = *reinterpret_cast<uintptr_t*>(sub);
        if (vtbl < 0x10000) return false;
        using FnIsDead = bool (__fastcall*)(void*);
        auto fn = *reinterpret_cast<FnIsDead*>(vtbl + 0x40);
        if (!fn) return false;
        return fn(sub);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Validates that enemy is a real CAI with an active HealthModule whose owner == enemy.
static bool SafeReadEnemyHealth(uintptr_t enemy, float& outCurHP, float& outMaxHP) {
    if (enemy < 0x10000) return false;
    __try {
        uintptr_t hm = *reinterpret_cast<uintptr_t*>(enemy + g_layout.offEnemyHealthMod);
        if (hm < 0x10000) return false;
        // HealthModule::owner back-pointer at +0x40 must match enemy
        uintptr_t owner = *reinterpret_cast<uintptr_t*>(hm + 0x40);
        if (owner != enemy) return false;
        // Cached module active flag at +0x4c must be 0.0f
        if (*reinterpret_cast<float*>(hm + 0x4c) != 0.0f) return false;
        float cur = *reinterpret_cast<float*>(hm + 0x78);
        float mx  = *reinterpret_cast<float*>(hm + 0x7c);
        if (!std::isfinite(cur) || !std::isfinite(mx) || mx <= 0.0f) return false;
        outCurHP = cur;
        outMaxHP = mx;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Reads the exact 3D head/bar position via (enemy + offEnemyHeadSub)->vtable[offHeadVtblSlot]
static bool SafeGetEnemyHeadPos(uintptr_t enemy, Vec3& outPos) {
    if (enemy < 0x10000) return false;
    __try {
        void* subObj = reinterpret_cast<void*>(enemy + g_layout.offEnemyHeadSub);
        uintptr_t vtbl = *reinterpret_cast<uintptr_t*>(subObj);
        if (vtbl < 0x10000) return false;
        using FnGetHead = Vec3* (__fastcall*)(void*, Vec3*);
        auto fn = *reinterpret_cast<FnGetHead*>(vtbl + g_layout.offHeadVtblSlot);
        if (!fn) return false;
        Vec3 tmp = {0, 0, 0};
        Vec3* res = fn(subObj, &tmp);
        if (!res) return false;
        if (!std::isfinite(res->x) || !std::isfinite(res->y) || !std::isfinite(res->z)) return false;
        outPos = *res;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool SafeGetActiveCamera(Mtx44& outVP, Vec3& outCamPos) {
    if (!g_layout.addrGGamePtr || !g_fnGetCombinedMatrix) return false;
    __try {
        uintptr_t pGame = *reinterpret_cast<uintptr_t*>(g_layout.addrGGamePtr);
        if (pGame < 0x10000) return false;
        uintptr_t pLevel = *reinterpret_cast<uintptr_t*>(pGame + g_layout.offGameSession);
        if (pLevel < 0x10000) return false;
        uintptr_t pView = *reinterpret_cast<uintptr_t*>(pLevel + g_layout.offSessionCamMgr);
        if (pView < 0x10000) return false;
        void* pCam = *reinterpret_cast<void**>(pView + g_layout.offCamMgrCamera);
        if (reinterpret_cast<uintptr_t>(pCam) < 0x10000) return false;

        const Mtx44* vp = g_fnGetCombinedMatrix(pCam);
        if (!vp) return false;
        memcpy(outVP.m, vp->m, sizeof(outVP.m));

        if (g_fnGetCameraPos) {
            Vec3 tmp = {0, 0, 0};
            Vec3* p = g_fnGetCameraPos(pCam, &tmp);
            if (p) outCamPos = *p;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void SafeHideVanillaWidgets(void* item) {
    if (!item || !g_fnSetVisible) return;
    __try {
        uintptr_t base = reinterpret_cast<uintptr_t>(item);
        void* wBar    = *reinterpret_cast<void**>(base + 0x48);
        void* wStam   = *reinterpret_cast<void**>(base + 0x58);
        void* wBg     = *reinterpret_cast<void**>(base + 0x80);
        void* wLevel  = *reinterpret_cast<void**>(base + 0x40);
        if (wBar)   g_fnSetVisible(wBar, false);
        if (wStam)  g_fnSetVisible(wStam, false);
        if (wBg)    g_fnSetVisible(wBg, false);
        if (wLevel) g_fnSetVisible(wLevel, false);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// MSVC x64 secondary interfaces need not be at +0x28. Only accept a
// self-consistent complete object locator in the loaded game module.
static uintptr_t CompleteGameObject(uintptr_t sub) {
    const auto base = reinterpret_cast<uintptr_t>(g_gameDllBase);
    const auto size = g_layout.gameDllSizeOfImage;
    uintptr_t vt = 0, col = 0;
    if (!base || size < 24 || !SafeReadPtr(sub, vt) || vt - base >= size ||
        vt < base + 8 || !SafeReadPtr(vt - 8, col) || col - base > size - 24) return 0;
    __try {
        const auto* p = reinterpret_cast<const uint32_t*>(col);
        if (p[0] != 1 || p[2] != 0 || p[5] != col - base || p[1] > 0x4000) return 0;
        return sub - p[1];
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

// Resolves CAI* from IControlObject* passed to engine TakeDamage.
// Engine IControlObject::TakeDamage accesses gameObj = *(*(controlObj + 0x8) + 0xa0).
// We validate with SafeReadEnemyHealth (which verifies HealthModule::owner == candidate).
static bool ResolveEnemyFromControlObj(void* controlObj, uintptr_t& outEnemy,
                                       float& outCurHP, float& outMaxHP) {
    if (!controlObj) return false;
    uintptr_t ctrl = reinterpret_cast<uintptr_t>(controlObj);
    uintptr_t inner = 0, obj = 0;
    if (SafeReadPtr(ctrl + 8, inner) && inner > 0x10000)
        SafeReadPtr(inner + 0xa0, obj);
    const uintptr_t candidates[] = { CompleteGameObject(obj), CompleteGameObject(ctrl),
        CompleteGameObject(inner),
        obj, ctrl, obj > 0x28 ? obj - 0x28 : 0, ctrl > 0x28 ? ctrl - 0x28 : 0,
        obj > 0x18 ? obj - 0x18 : 0, ctrl > 0x18 ? ctrl - 0x18 : 0 };
    for (auto candidate : candidates) {
        float c = 0.0f, m = 0.0f;
        if (SafeReadEnemyHealth(candidate, c, m)) {
            outEnemy = candidate;
            outCurHP = c;
            outMaxHP = m;
            return true;
        }
    }
    return false;
}

// ---- Detour #1: CHudEnemyHpItem::Update ----
static void __fastcall HkHudEnemyHpUpdate(void* item, void* enemyPtr, float curHP, float maxHP,
                                          float curArmor, float maxArmor, int level) {
    auto orig = reinterpret_cast<FnHudEnemyHpUpdate>(g_hookHudHp.trampoline);
    ++s_hud;

    if (enemyPtr && maxHP > 0.0f && std::isfinite(curHP) && std::isfinite(maxHP)) {
        uintptr_t enemy = reinterpret_cast<uintptr_t>(enemyPtr);
        Vec3 pos = {0, 0, 0};
        if (SafeGetEnemyHeadPos(enemy, pos)) {
            double now = GetNowSeconds();
            float clampedHP = (curHP < 0.0f) ? 0.0f : curHP;
            AcquireSRWLockExclusive(&g_stateLock);
            auto& entry = g_enemies[enemy];
            bool isNew = (entry.enemyPtr == 0);
            float prevHP = entry.curHP;
            if (isNew) {
                entry.enemyPtr = enemy;
                entry.displayHP = clampedHP;
                prevHP = clampedHP;
            }
            entry.curHP = clampedHP;
            entry.maxHP = maxHP;
            if (entry.displayHP < entry.curHP) entry.displayHP = entry.curHP;
            entry.worldPos = pos;
            entry.lastAimedTime = now;
            entry.isAimed = true;
            if (entry.curHP <= 0.01f && !entry.isDead) {
                entry.isDead = true;
                entry.deathTime = now;
            } else if (entry.curHP > 0.01f) {
                entry.isDead = false;
                entry.deathTime = 0.0;
            }

            // Fallback damage popup if HP dropped and TakeDamage didn't already emit one recently
            if (!isNew && (prevHP - clampedHP) >= g_cfg.minDamage && (now - entry.lastPopupTime) > 0.04) {
                float dealt = prevHP - clampedHP;
                bool isKill = (clampedHP <= 0.01f);
                SpawnDamagePopupLocked(pos, dealt, maxHP, isKill);
                entry.lastPopupTime = now;
                entry.lastDamageTime = now;
            }
            ReleaseSRWLockExclusive(&g_stateLock);
        }
    }

    orig(item, enemyPtr, curHP, maxHP, curArmor, maxArmor, level);

    if (g_cfg.enabled && g_cfg.showHealthBar && g_cfg.drawCustomBar && g_cfg.hideVanillaBar) {
        SafeHideVanillaWidgets(item);
    }
}

// ---- Detour #2: IControlObject::TakeDamage ----
static void __fastcall HkTakeDamage(void* controlObj, const void* dmgInfo) {
    auto orig = reinterpret_cast<FnTakeDamage>(g_hookTakeDamage.trampoline);

    uintptr_t enemy = 0;
    float hpBefore = 0.0f;
    float maxHPBefore = 0.0f;
    bool isEnemyAI = ResolveEnemyFromControlObj(controlObj, enemy, hpBefore, maxHPBefore);
    ++s_damage;
    if (isEnemyAI) ++s_resolved;

    orig(controlObj, dmgInfo);

    if (isEnemyAI && hpBefore > 0.01f) {
        float hpAfter = hpBefore;
        float maxHPAfter = maxHPBefore;
        if (!SafeReadEnemyHealth(enemy, hpAfter, maxHPAfter)) return;
        bool deadNow = SafeIsEnemyDead(enemy);
        if (deadNow) hpAfter = 0.0f;
        if (hpAfter < 0.0f) hpAfter = 0.0f;

        float dealt = hpBefore - hpAfter;
        if (dealt >= g_cfg.minDamage || deadNow) {
            ++s_hits;
            Vec3 pos = {0, 0, 0};
            bool hasPos = SafeGetEnemyHeadPos(enemy, pos);
            double now = GetNowSeconds();

            AcquireSRWLockExclusive(&g_stateLock);
            auto& entry = g_enemies[enemy];
            if (entry.enemyPtr == 0) {
                entry.enemyPtr = enemy;
                entry.displayHP = hpBefore;
            }
            entry.curHP = hpAfter;
            // A hit can arrive after aim was lost. Preserve the scaled HUD maximum.
            entry.maxHP = (std::max)({entry.maxHP, hpBefore, maxHPBefore, maxHPAfter});
            if (hasPos) entry.worldPos = pos;
            entry.lastDamageTime = now;
            if (deadNow || hpAfter <= 0.01f) {
                entry.curHP = 0.0f;
                entry.isDead = true;
                if (entry.deathTime == 0.0) entry.deathTime = now;
            }

            if (hasPos && dealt >= g_cfg.minDamage && now - entry.lastPopupTime > 0.04) {
                SpawnDamagePopupLocked(pos, dealt, entry.maxHP, deadNow || hpAfter <= 0.01f);
                entry.lastPopupTime = now;
            }
            ReleaseSRWLockExclusive(&g_stateLock);
        }
    }
}

// Observe the game's aim selection before UpdateEnemyBars filters the target.
// Keep a separate, one-update HP history for delayed damage where neither the
// item callback nor the synchronous TakeDamage delta is available.
struct HpSample { uintptr_t module; float hp; unsigned generation; };
static thread_local std::unordered_map<uintptr_t, HpSample> s_previous;
static thread_local double s_lastScan = 0;
static thread_local unsigned s_generation = 0;

static bool ReadRoster(uintptr_t& data, unsigned& count) {
    __try {
        auto addr = g_layout.aimRoster;
        if (!addr) return false;
        data = *reinterpret_cast<const uintptr_t*>(addr);
        count = *reinterpret_cast<const unsigned*>(addr + 8);
        return data >= 0x10000 && count > 0 && count <= 2048;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

// The stock HUD asks the AI for its scaled maximum (slot 0x148, argument -1).
// Only use this on validated live roster entries on the HUD thread.
static float ScaledMaximum(uintptr_t ai, float hp, float fallback) {
    if (!g_layout.hasScaledMax) return fallback;
    __try {
        using MaxFn = float (__fastcall*)(uintptr_t, int);
        auto vt = *reinterpret_cast<uintptr_t*>(ai);
        auto fn = *reinterpret_cast<MaxFn*>(vt + 0x148);
        if (reinterpret_cast<uintptr_t>(fn) - reinterpret_cast<uintptr_t>(g_gameDllBase)
                >= g_layout.gameDllSizeOfImage) return fallback;
        const float mx = fn(ai, -1);
        return std::isfinite(mx) && mx >= hp && mx > 0 ? mx : fallback;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return fallback; }
}

static void ObserveEnemy(uintptr_t enemy, bool aimed, float hp, float mx,
                         float previous, double now) {
    Vec3 pos{};
    if (!SafeGetEnemyHeadPos(enemy, pos)) return;
    const bool dead = hp <= 0.01f || SafeIsEnemyDead(enemy);
    if (dead) hp = 0;
    if (dead && previous <= 0.01f) return;
    if (aimed && !dead) mx = ScaledMaximum(enemy, hp, mx);
    AcquireSRWLockExclusive(&g_stateLock);
    auto it = g_enemies.find(enemy);
    if (it != g_enemies.end()) {
        // HUD, TakeDamage or Present may already have consumed this change.
        if (it->second.isDead) {
            ReleaseSRWLockExclusive(&g_stateLock);
            return;
        }
        previous = it->second.curHP;
    }
    const float loss = previous - hp;
    if (aimed || loss >= g_cfg.minDamage) {
        auto& e = g_enemies[enemy];
        if (!e.enemyPtr) {
            e.enemyPtr = enemy;
            e.displayHP = (std::max)(previous, hp);
        }
        e.curHP = hp;
        e.maxHP = (std::max)(e.maxHP, (std::max)(mx, e.displayHP));
        e.worldPos = pos;
        if (aimed) { e.lastAimedTime = now; ++s_fallback; }
        if (dead) { e.isDead = true; e.deathTime = now; }
        if (loss >= g_cfg.minDamage && now - e.lastPopupTime > 0.04) {
            SpawnDamagePopupLocked(pos, loss, e.maxHP, dead);
            e.lastPopupTime = e.lastDamageTime = now;
            ++s_deltas;
        }
    }
    ReleaseSRWLockExclusive(&g_stateLock);
}

using RayFn = unsigned char (__fastcall*)(uintptr_t, unsigned char, void*, const Vec3&,
                                         Vec3&, unsigned short, uintptr_t, unsigned, unsigned, int);
static RayFn s_ray = nullptr;

struct AimChoice {
    uintptr_t ai = 0;
    Vec3 point{};
    float score = 1e9f;
};

// Project the vertical head-to-torso segment onto the two camera axes.
// Normalizing the clip rows keeps the hit radius in metres across zoom levels.
static void ConsiderAim(AimChoice& best, uintptr_t ai, const Vec3& head,
                        const Mtx44& vp, const Vec3& cam) {
    const float* m = vp.m;
    const float sx = sqrtf(m[0]*m[0]+m[1]*m[1]+m[2]*m[2]);
    const float sy = sqrtf(m[4]*m[4]+m[5]*m[5]+m[6]*m[6]);
    if (!(sx > 0.001f && sy > 0.001f)) return;
    const float x = (m[0]*head.x+m[1]*head.y+m[2]*head.z+m[3])/sx;
    const float y = (m[4]*head.x+m[5]*head.y+m[6]*head.z+m[7])/sy;
    const float ax = m[1]/sx, ay = m[5]/sy;
    const float drop = std::clamp((x*ax+y*ay)/(ax*ax+ay*ay+1e-6f), 0.0f, 1.25f);
    Vec3 p{head.x, head.y-drop, head.z};
    const float depth = m[12]*p.x+m[13]*p.y+m[14]*p.z+m[15];
    const float dx = p.x-cam.x, dy = p.y-cam.y, dz = p.z-cam.z;
    const float dist = sqrtf(dx*dx+dy*dy+dz*dz);
    if (!(depth > 0.05f && dist > 0.3f && dist <= g_cfg.maxDistance)) return;
    const float u = x-ax*drop, v = y-ay*drop;
    const float miss = sqrtf(u*u+v*v);
    if (!(miss <= 0.31f + 0.005f*dist)) return;
    const float score = miss/dist + 0.0004f*dist;
    if (score < best.score) best = {ai, p, score};
}

static bool ClearSight(uintptr_t player, const Vec3& cam, Vec3 point) {
    if (!s_ray || player < 0x10000) return false;
    __try {
        // Match the native alternate aim query's SCollision defaults and mask.
        struct alignas(16) Collision {
            Vec3 pos, normal;
            uintptr_t object;
            int index;
            unsigned char spare[220];
        } hit{};
        hit.index = -1;
        const float x = point.x-cam.x, y = point.y-cam.y, z = point.z-cam.z;
        const float len = sqrtf(x*x+y*y+z*z);
        if (!(len > 0.3f)) return false;
        const float back = (std::min)(0.5f/len, 0.5f);
        point.x -= x*back; point.y -= y*back; point.z -= z*back;
        return !s_ray(player+0x28, 0x37, &hit, cam, point, 0, player+0x18, 0, 0, 0);
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void SampleAimRoster(uintptr_t target) {
    ++s_scans;
    if (target) ++s_targets;
    uintptr_t data = 0;
    unsigned count = 0;
    const double now = GetNowSeconds();
    if (!g_cfg.enabled || now - s_lastScan > 0.25) s_previous.clear();
    if (!g_cfg.enabled) return;
    s_lastScan = now;
    ++s_generation;
    bool foundTarget = false;
    uintptr_t root = 0, player = 0;
    Mtx44 vp{};
    Vec3 cam{};
    AimChoice best;
    const bool pick = !target && g_cfg.showHealthBar && s_ray && g_fnGetCameraPos &&
        SafeReadPtr(g_layout.playerRoot, root) && root >= 0x10000 &&
        SafeReadPtr(root + g_layout.playerOffset, player) && player >= 0x10000 &&
        SafeGetActiveCamera(vp, cam);
    if (ReadRoster(data, count)) {
        for (unsigned i = 0; i < count; ++i) {
            uintptr_t ai = 0, module = 0;
            float hp = 0, mx = 0;
            if (!SafeReadPtr(data + i * sizeof(uintptr_t), ai) ||
                !SafeReadEnemyHealth(ai, hp, mx) ||
                !SafeReadPtr(ai + g_layout.offEnemyHealthMod, module)) continue;
            auto& sample = s_previous[ai];
            const float before = sample.module == module && sample.generation + 1 == s_generation
                ? sample.hp : hp;
            sample = {module, hp, s_generation};
            const bool aimed = ai == target;
            foundTarget |= aimed;
            if (pick && ai != player && hp > 0.01f) {
                Vec3 head{};
                if (SafeGetEnemyHeadPos(ai, head)) ConsiderAim(best, ai, head, vp, cam);
            }
            if (!aimed && before - hp < g_cfg.minDamage) continue;
            ObserveEnemy(ai, aimed, hp, mx, before, now);
        }
    }
    for (auto it = s_previous.begin(); it != s_previous.end();) {
        if (it->second.generation != s_generation) it = s_previous.erase(it);
        else ++it;
    }
    // Primary aim selection can include an enemy absent from the alternate list.
    float hp = 0, mx = 0;
    if (best.ai && !SafeIsEnemyDead(best.ai)) {
        ++s_candidates;
        if (ClearSight(player, cam, best.point)) {
            target = best.ai;
            ++s_picked;
        } else ++s_blocked;
    }
    if (target && !foundTarget && SafeReadEnemyHealth(target, hp, mx))
        ObserveEnemy(target, true, hp, mx, hp, now);
}

using FnBars = void (__fastcall*)(void*, uintptr_t, bool, bool, bool);
static void __fastcall HkBars(void* hud, uintptr_t target, bool indirect, bool show, bool extra) {
    auto orig = reinterpret_cast<FnBars>(g_hookBars.trampoline);
    orig(hud, target, indirect, show, extra);
    SampleAimRoster(target);
}

// ---- Dynamic RTTI & Structural Code Resolver (Steam / Epic / GOG / DevTools) ----
namespace {

struct PeSectionInfo {
    uint32_t va;
    uint32_t size;
    uint32_t chars;
};

struct PeImageView {
    uint8_t*      base = nullptr;
    uint32_t      sizeOfImage = 0;
    uint32_t      timeDateStamp = 0;
    PeSectionInfo sections[32] = {};
    int           sectionCount = 0;

    bool IsInCode(uintptr_t addr) const {
        if (!base) return false;
        uintptr_t b = reinterpret_cast<uintptr_t>(base);
        if (addr < b || addr >= b + sizeOfImage) return false;
        uint32_t rva = static_cast<uint32_t>(addr - b);
        for (int i = 0; i < sectionCount; ++i) {
            if ((sections[i].chars & IMAGE_SCN_MEM_EXECUTE) != 0 &&
                rva >= sections[i].va && rva < sections[i].va + sections[i].size) {
                return true;
            }
        }
        return false;
    }

    bool IsInWritableData(uintptr_t addr) const {
        if (!base) return false;
        uintptr_t b = reinterpret_cast<uintptr_t>(base);
        if (addr < b || addr >= b + sizeOfImage) return false;
        uint32_t rva = static_cast<uint32_t>(addr - b);
        for (int i = 0; i < sectionCount; ++i) {
            uint32_t c = sections[i].chars;
            if ((c & IMAGE_SCN_MEM_READ) != 0 && (c & IMAGE_SCN_MEM_WRITE) != 0 &&
                (c & IMAGE_SCN_MEM_EXECUTE) == 0 &&
                rva >= sections[i].va && rva < sections[i].va + sections[i].size) {
                return true;
            }
        }
        return false;
    }

    size_t CodeAvail(const uint8_t* ptr, size_t maxBytes) const {
        if (!base || !ptr) return 0;
        uintptr_t b = reinterpret_cast<uintptr_t>(base);
        uintptr_t a = reinterpret_cast<uintptr_t>(ptr);
        if (a < b || a >= b + sizeOfImage) return 0;
        uint32_t rva = static_cast<uint32_t>(a - b);
        for (int i = 0; i < sectionCount; ++i) {
            if ((sections[i].chars & IMAGE_SCN_MEM_EXECUTE) != 0 &&
                rva >= sections[i].va && rva < sections[i].va + sections[i].size) {
                size_t rem = (sections[i].va + sections[i].size) - rva;
                return (rem < maxBytes) ? rem : maxBytes;
            }
        }
        return 0;
    }
};

static bool ParsePeImage(uint8_t* base, PeImageView& pe) {
    if (!base) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    if (dos->e_lfanew <= 0 || dos->e_lfanew > 0x10000) return false;

    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) return false;

    pe.base = base;
    pe.sizeOfImage = nt->OptionalHeader.SizeOfImage;
    pe.timeDateStamp = nt->FileHeader.TimeDateStamp;
    pe.sectionCount = 0;

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    int n = nt->FileHeader.NumberOfSections;
    if (n > 32) n = 32;
    for (int i = 0; i < n; ++i) {
        uint32_t va = sec[i].VirtualAddress;
        uint32_t sz = sec[i].Misc.VirtualSize ? sec[i].Misc.VirtualSize : sec[i].SizeOfRawData;
        if (va >= pe.sizeOfImage || sz == 0) continue;
        if (sz > pe.sizeOfImage - va) sz = pe.sizeOfImage - va;
        pe.sections[pe.sectionCount++] = {va, sz, sec[i].Characteristics};
    }
    return pe.sectionCount > 0;
}

static size_t FindBytes(const uint8_t* buf, size_t len, const uint8_t* needle, size_t nlen, size_t start = 0) {
    if (!buf || !needle || nlen == 0 || start + nlen > len) return static_cast<size_t>(-1);
    const size_t limit = len - nlen;
    for (size_t i = start; i <= limit; ++i) {
        if (buf[i] == needle[0] && memcmp(buf + i, needle, nlen) == 0) {
            return i;
        }
    }
    return static_cast<size_t>(-1);
}

static int32_t ReadI32(const uint8_t* p) {
    int32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint32_t ReadU32(const uint8_t* p) {
    uint32_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uintptr_t ReadPtr(const uint8_t* p) {
    uintptr_t v = 0;
    memcpy(&v, p, sizeof(v));
    return v;
}

static bool IsReadableNonExec(uint32_t chars) {
    return (chars & IMAGE_SCN_MEM_READ) != 0 &&
           (chars & IMAGE_SCN_MEM_EXECUTE) == 0 &&
           (chars & IMAGE_SCN_MEM_DISCARDABLE) == 0;
}

// Finds MSVC x64 primary vtable (offset == 0) for a given decorated RTTI type name (e.g. ".?AVHudEnemyHp@@").
static uintptr_t FindRttiPrimaryVtable(const PeImageView& pe, const char* typeName) {
    const size_t nameLen = strlen(typeName) + 1; // include NUL terminator
    uint32_t tdRva = 0;

    // 1. Locate TypeDescriptor name in readable non-exec sections
    for (int i = 0; i < pe.sectionCount && tdRva == 0; ++i) {
        if (!IsReadableNonExec(pe.sections[i].chars)) continue;
        const uint8_t* secPtr = pe.base + pe.sections[i].va;
        size_t pos = FindBytes(secPtr, pe.sections[i].size,
                               reinterpret_cast<const uint8_t*>(typeName), nameLen);
        if (pos != static_cast<size_t>(-1) && pos >= 16) {
            tdRva = pe.sections[i].va + static_cast<uint32_t>(pos - 16);
        }
    }
    if (tdRva == 0) return 0;

    // 2. Locate CompleteObjectLocator (signature==1, offset==0, pTypeDescriptor==tdRva, pSelf==colRva)
    uint32_t colRva = 0;
    for (int i = 0; i < pe.sectionCount && colRva == 0; ++i) {
        if (!IsReadableNonExec(pe.sections[i].chars)) continue;
        const uint32_t va = pe.sections[i].va;
        const uint32_t sz = pe.sections[i].size;
        if (sz < 24) continue;
        const uint8_t* secPtr = pe.base + va;
        for (uint32_t off = 0; off + 24 <= sz; off += 4) {
            if (ReadU32(secPtr + off + 12) == tdRva) {
                uint32_t sig    = ReadU32(secPtr + off + 0);
                uint32_t clsOff = ReadU32(secPtr + off + 4);
                uint32_t pSelf  = ReadU32(secPtr + off + 20);
                if (sig == 1 && clsOff == 0 && pSelf == va + off) {
                    colRva = va + off;
                    break;
                }
            }
        }
    }
    if (colRva == 0) return 0;

    // 3. Locate vtable[-1] == (base + colRva) in readable non-exec sections (8-byte aligned)
    const uintptr_t colVa = reinterpret_cast<uintptr_t>(pe.base) + colRva;
    for (int i = 0; i < pe.sectionCount; ++i) {
        if (!IsReadableNonExec(pe.sections[i].chars)) continue;
        const uint32_t va = pe.sections[i].va;
        const uint32_t sz = pe.sections[i].size;
        if (sz < 24) continue;
        const uint8_t* secPtr = pe.base + va;
        for (uint32_t off = 0; off + 24 <= sz; off += 8) {
            if (ReadPtr(secPtr + off) == colVa) {
                uintptr_t vtblAddr = reinterpret_cast<uintptr_t>(secPtr + off + 8);
                uintptr_t slot0 = ReadPtr(secPtr + off + 8);
                uintptr_t slot1 = ReadPtr(secPtr + off + 16);
                if (pe.IsInCode(slot0) && pe.IsInCode(slot1)) {
                    return vtblAddr;
                }
            }
        }
    }
    return 0;
}

// Matches `mov dstReg, qword ptr [baseReg + disp8/disp32]` (REX.W=1, opcode 8B) for any of the 16 x64 GPRs.
static bool MatchMovRegMemDisp(const uint8_t* buf, size_t pos, size_t len, int wantBaseReg,
                               int& outDstReg, int32_t& outDisp, size_t& outInsnLen) {
    if (pos + 4 > len) return false;
    uint8_t rex = buf[pos];
    if ((rex & 0xFA) != 0x48) return false; // 48, 49, 4C, 4D only
    if (buf[pos + 1] != 0x8B) return false;
    uint8_t modrm = buf[pos + 2];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t reg = (modrm >> 3) & 7;
    uint8_t rm  = modrm & 7;
    if (mod != 1 && mod != 2) return false;

    int baseReg = ((rex & 1) << 3) | rm;
    size_t dispOff = 3;
    if (rm == 4) {
        if (pos + 5 > len) return false;
        if (buf[pos + 3] != 0x24) return false; // [rsp/r12 + disp]
        dispOff = 4;
    }
    if (baseReg != wantBaseReg) return false;

    if (mod == 1) {
        if (pos + dispOff + 1 > len) return false;
        outDisp = static_cast<int8_t>(buf[pos + dispOff]);
        outInsnLen = dispOff + 1;
    } else {
        if (pos + dispOff + 4 > len) return false;
        outDisp = ReadI32(buf + pos + dispOff);
        outInsnLen = dispOff + 4;
    }
    outDstReg = ((rex & 4) << 1) | reg;
    return true;
}

// Matches indirect virtual call `call qword ptr [reg + disp32]` for any x64 GPR (FF 90..97 disp32 or FF 94 24 disp32).
static size_t FindVCallDisp32(const uint8_t* buf, size_t len, uint32_t disp32, size_t start = 0) {
    if (!buf || start + 6 > len) return static_cast<size_t>(-1);
    for (size_t i = start; i + 6 <= len; ++i) {
        if (buf[i] != 0xFF) continue;
        uint8_t modrm = buf[i + 1];
        if ((modrm & 0xF8) != 0x90) continue; // mod=10, reg=010 (CALL r/m64)
        if ((modrm & 7) == 4) {
            if (i + 7 <= len && buf[i + 2] == 0x24 && ReadU32(buf + i + 3) == disp32) {
                return i;
            }
        } else {
            if (ReadU32(buf + i + 2) == disp32) {
                return i;
            }
        }
    }
    return static_cast<size_t>(-1);
}

// Verifies whether `fn` is HudEnemyHp::OnUpdate (works even when already patched by crinloader).
static bool InspectHudOnUpdate(const PeImageView& pe, uint8_t* fn, ResolvedGameLayout& out) {
    const size_t avail = pe.CodeAvail(fn, 0x380);
    if (avail < 0x180) return false;

    size_t posIsAI = FindVCallDisp32(fn, avail, 0x698);
    if (posIsAI == static_cast<size_t>(-1)) return false;
    size_t posV930 = FindVCallDisp32(fn, avail, 0x930, posIsAI + 6);
    if (posV930 == static_cast<size_t>(-1)) return false;

    // Locate `cmp dword ptr [reg + 0x33C], 0x10` (83 B8..BF 3C 03 00 00 10 or SIB 83 BC 24 ...)
    size_t posCmp10 = static_cast<size_t>(-1);
    size_t posCmp10End = 0;
    for (size_t i = posV930 + 6; i + 7 <= avail; ++i) {
        if (fn[i] != 0x83) continue;
        if ((fn[i + 1] & 0xF8) == 0xB8 && (fn[i + 1] & 7) != 4 &&
            ReadU32(fn + i + 2) == 0x33Cu && fn[i + 6] == 0x10) {
            posCmp10 = i;
            posCmp10End = i + 7;
            break;
        }
        if (i + 8 <= avail && fn[i + 1] == 0xBC && fn[i + 2] == 0x24 &&
            ReadU32(fn + i + 3) == 0x33Cu && fn[i + 7] == 0x10) {
            posCmp10 = i;
            posCmp10End = i + 8;
            break;
        }
    }
    if (posCmp10 == static_cast<size_t>(-1)) return false;

    // Locate `call HudEnemyHp::UpdateEnemyBars; jmp epilogue` (preceded by `mov r9b, 1` or `mov r9d, 1`)
    size_t callBarsOff = static_cast<size_t>(-1);
    uint8_t* updateBarsFn = nullptr;
    static const uint8_t kMovR9b1[3] = {0x41, 0xB1, 0x01};
    static const uint8_t kMovR9d1[6] = {0x41, 0xB9, 0x01, 0x00, 0x00, 0x00};
    for (size_t i = posCmp10End; i + 7 <= avail; ++i) {
        if (fn[i] == 0xE8 && fn[i + 5] == 0xEB && static_cast<int8_t>(fn[i + 6]) < 0) {
            size_t winStart = (i > 28) ? (i - 28) : 0;
            bool hasR9True = (FindBytes(fn + winStart, i - winStart, kMovR9b1, sizeof(kMovR9b1)) != static_cast<size_t>(-1)) ||
                             (FindBytes(fn + winStart, i - winStart, kMovR9d1, sizeof(kMovR9d1)) != static_cast<size_t>(-1));
            if (!hasR9True) continue;
            uint8_t* cand = fn + i + 5 + ReadI32(fn + i + 1);
            size_t candAvail = pe.CodeAvail(cand, 0x280);
            if (candAvail >= 0x120 && FindVCallDisp32(cand, candAvail, 0x698) != static_cast<size_t>(-1)) {
                callBarsOff = i;
                updateBarsFn = cand;
                break;
            }
        }
    }
    if (!updateBarsFn) return false;

    out.fnHudOnUpdate = fn;
    out.fnUpdateEnemyBars = updateBarsFn;

    // Locate the hide-path `ret` (0xC3) right before the show-bar block preceding `callBarsOff`
    size_t showBlockOff = static_cast<size_t>(-1);
    for (size_t i = callBarsOff; i > posCmp10End && (callBarsOff - i) <= 0x68; --i) {
        if (fn[i - 1] == 0xC3) {
            showBlockOff = i;
            break;
        }
    }

    const size_t scanEnd = (showBlockOff != static_cast<size_t>(-1)) ? showBlockOff : callBarsOff;

    // 1. Check for unpatched `test byte ptr [reg + 0x0C], 0x20` + `jne rel8/rel32`
    for (size_t i = posCmp10End; i + 7 <= scanEnd; ++i) {
        for (int withRex = 1; withRex >= 0; --withRex) {
            size_t off = i;
            if (withRex) {
                if ((fn[off] & 0xF0) != 0x40) continue;
                ++off;
            }
            if (off + 4 >= scanEnd || fn[off] != 0xF6) continue;
            uint8_t modrm = fn[off + 1];
            if ((modrm & 0xF8) != 0x40) continue; // mod=01, reg=000
            uint8_t rm = modrm & 7;
            size_t testLen = 0;
            if (rm == 4) {
                if (off + 5 >= scanEnd || fn[off + 3] != 0x0C || fn[off + 4] != 0x20) continue;
                testLen = (off - i) + 5;
            } else {
                if (fn[off + 2] != 0x0C || fn[off + 3] != 0x20) continue;
                testLen = (off - i) + 4;
            }

            size_t j = i + testLen;
            if (j + 2 <= scanEnd && fn[j] == 0x75) {
                int8_t disp = static_cast<int8_t>(fn[j + 1]);
                size_t targetOff = j + 2 + disp;
                bool okTarget = (showBlockOff != static_cast<size_t>(-1))
                                ? (targetOff == showBlockOff)
                                : (disp >= 0x10 && targetOff < callBarsOff);
                if (okTarget) {
                    out.enablePatchStatus = EnablePatchStatus::UnpatchedRel8;
                    out.enablePatchAddr = fn + i;
                    out.enablePatchTestLen = testLen;
                    return true;
                }
            }
            if (j + 6 <= scanEnd && fn[j] == 0x0F && fn[j + 1] == 0x85) {
                int32_t disp = ReadI32(fn + j + 2);
                size_t targetOff = j + 6 + disp;
                bool okTarget = (showBlockOff != static_cast<size_t>(-1))
                                ? (targetOff == showBlockOff)
                                : (disp >= 0x10 && disp <= 0x200 && targetOff < callBarsOff);
                if (okTarget) {
                    out.enablePatchStatus = EnablePatchStatus::UnpatchedRel32;
                    out.enablePatchAddr = fn + i;
                    out.enablePatchTestLen = testLen;
                    return true;
                }
            }
        }
    }

    // 2. Check if already patched (e.g. crinloader replaced test/jne or je with an unconditional jmp to showBlockOff)
    if (showBlockOff != static_cast<size_t>(-1)) {
        for (size_t i = posCmp10End; i + 2 <= showBlockOff; ++i) {
            if (fn[i] == 0xEB) {
                int8_t disp = static_cast<int8_t>(fn[i + 1]);
                if (disp > 0 && (i + 2 + static_cast<size_t>(disp)) == showBlockOff) {
                    out.enablePatchStatus = EnablePatchStatus::AlreadyPatched;
                    out.enablePatchAddr = fn + i;
                    return true;
                }
            } else if (fn[i] == 0xE9 && i + 5 <= showBlockOff) {
                int32_t disp = ReadI32(fn + i + 1);
                if (disp > 0 && (i + 5 + static_cast<size_t>(disp)) == showBlockOff) {
                    out.enablePatchStatus = EnablePatchStatus::AlreadyPatched;
                    out.enablePatchAddr = fn + i;
                    return true;
                }
            }
        }
    }

    out.enablePatchStatus = EnablePatchStatus::NotFound;
    return true;
}

static bool ParseUpdateEnemyBars(const PeImageView& pe, uint8_t* fn, ResolvedGameLayout& out) {
    const size_t avail = pe.CodeAvail(fn, 0x420);
    if (avail < 0x160) return false;

    // 1. Extract camera chain: g_pGame -> +offGameSession -> +offSessionCamMgr -> +offCamMgrCamera
    const size_t camLimit = (avail < 0x1C0) ? avail : 0x1C0;
    for (size_t i = 0; i + 20 < camLimit && out.addrGGamePtr == 0; ++i) {
        if ((fn[i] == 0x48 || fn[i] == 0x4C) && fn[i + 1] == 0x8B && (fn[i + 2] & 0xC7) == 0x05) {
            int regA = ((fn[i] & 4) << 1) | ((fn[i + 2] >> 3) & 7);
            uintptr_t candGlobal = reinterpret_cast<uintptr_t>(fn + i + 7) + ReadI32(fn + i + 3);
            if (!pe.IsInWritableData(candGlobal)) continue;

            size_t jEnd = (i + 40 < camLimit) ? (i + 40) : camLimit;
            for (size_t j = i + 7; j < jEnd && out.addrGGamePtr == 0; ++j) {
                int regB = -1; int32_t offSess = 0; size_t lenB = 0;
                if (!MatchMovRegMemDisp(fn, j, camLimit, regA, regB, offSess, lenB)) continue;
                if (offSess < 0x100 || offSess > 0x1200) continue;

                size_t kEnd = (j + lenB + 20 < camLimit) ? (j + lenB + 20) : camLimit;
                for (size_t k = j + lenB; k < kEnd && out.addrGGamePtr == 0; ++k) {
                    int regC = -1; int32_t offMgr = 0; size_t lenC = 0;
                    if (!MatchMovRegMemDisp(fn, k, camLimit, regB, regC, offMgr, lenC)) continue;
                    if (offMgr < 0x20 || offMgr > 0x400) continue;

                    size_t mEnd = (k + lenC + 20 < camLimit) ? (k + lenC + 20) : camLimit;
                    for (size_t m = k + lenC; m < mEnd; ++m) {
                        int regD = -1; int32_t offCam = 0; size_t lenD = 0;
                        if (!MatchMovRegMemDisp(fn, m, camLimit, regC, regD, offCam, lenD)) continue;
                        if (offCam < 0x10 || offCam > 0x200) continue;

                        out.addrGGamePtr     = candGlobal;
                        out.offGameSession   = static_cast<uint32_t>(offSess);
                        out.offSessionCamMgr = static_cast<uint32_t>(offMgr);
                        out.offCamMgrCamera  = static_cast<uint32_t>(offCam);
                        break;
                    }
                }
            }
        }
    }

    // 2. Find `HudEnemyHpBar::Update(bar, pCam)` right before `call [reg + 0x698]` (IsAI)
    size_t posIsAI = FindVCallDisp32(fn, avail, 0x698);
    if (posIsAI == static_cast<size_t>(-1)) return false;

    size_t backMin = (posIsAI > 56) ? (posIsAI - 56) : 0;
    for (size_t j = posIsAI - 5; j >= backMin; --j) {
        if (fn[j] == 0xE8) {
            uint8_t* cand = fn + j + 5 + ReadI32(fn + j + 1);
            size_t cAvail = pe.CodeAvail(cand, 0x380);
            if (cAvail >= 0x200 &&
                FindVCallDisp32(cand, cAvail, 0x148) != static_cast<size_t>(-1) &&
                FindVCallDisp32(cand, cAvail, 0x1C8) != static_cast<size_t>(-1)) {
                out.fnBarUpdate = cand;
                break;
            }
        }
        if (j == 0) break;
    }

    // 3. Extract `offEnemyIsDeadSub` (`lea rcx, [reg + disp32]` right before `mov vreg, [rcx]; call [vreg + 0x40]`)
    size_t isDeadEnd = (posIsAI + 72 < avail) ? (posIsAI + 72) : avail;
    size_t posIsDead = static_cast<size_t>(-1);
    for (size_t j = posIsAI + 6; j + 6 <= isDeadEnd; ++j) {
        // Match `[48|4C] 8B <mod=00, rm=001>` (`mov vreg, [rcx]`) followed by `[41]? FF <50..57> 40` (`call [vreg + 0x40]`)
        if ((fn[j] == 0x48 || fn[j] == 0x4C) && fn[j + 1] == 0x8B && (fn[j + 2] & 0xC7) == 0x01) {
            int vreg = ((fn[j] & 4) << 1) | ((fn[j + 2] >> 3) & 7);
            size_t cPos = j + 3;
            bool needRexB = (vreg >= 8);
            if (needRexB) {
                if (cPos + 4 <= isDeadEnd && fn[cPos] == 0x41 && fn[cPos + 1] == 0xFF &&
                    fn[cPos + 2] == static_cast<uint8_t>(0x50 | (vreg & 7)) && fn[cPos + 3] == 0x40) {
                    posIsDead = j;
                    break;
                }
            } else {
                if (cPos + 3 <= isDeadEnd && fn[cPos] == 0xFF &&
                    fn[cPos + 1] == static_cast<uint8_t>(0x50 | (vreg & 7)) && fn[cPos + 2] == 0x40) {
                    posIsDead = j;
                    break;
                }
            }
        }
    }
    if (posIsDead != static_cast<size_t>(-1)) {
        if (posIsDead >= 8 && (fn[posIsDead - 8] == 0x48 || fn[posIsDead - 8] == 0x49) &&
            fn[posIsDead - 7] == 0x8D && fn[posIsDead - 6] == 0x8C && fn[posIsDead - 5] == 0x24) {
            int32_t d = ReadI32(fn + posIsDead - 4);
            if (d >= 0x100 && d <= 0x1000) {
                out.offEnemyIsDeadSub = static_cast<uint32_t>(d);
                out.resolvedIsDeadSub = true;
            }
        } else if (posIsDead >= 7 && (fn[posIsDead - 7] == 0x48 || fn[posIsDead - 7] == 0x49) &&
                   fn[posIsDead - 6] == 0x8D && (fn[posIsDead - 5] & 0xF8) == 0x88 && (fn[posIsDead - 5] & 7) != 4) {
            int32_t d = ReadI32(fn + posIsDead - 4);
            if (d >= 0x100 && d <= 0x1000) {
                out.offEnemyIsDeadSub = static_cast<uint32_t>(d);
                out.resolvedIsDeadSub = true;
            }
        }
    }

    // 4. Verify `offEnemyHeadSub` before `call [reg + 0x1C8]`
    size_t posHead = FindVCallDisp32(fn, avail, 0x1C8, posIsAI);
    if (posHead != static_cast<size_t>(-1) && posHead >= 16) {
        for (size_t j = posHead - 4; j + 20 >= posHead; --j) {
            if ((fn[j] == 0x48 || fn[j] == 0x49) && fn[j + 1] == 0x8D &&
                (fn[j + 2] & 0xF8) == 0x48 && (fn[j + 2] & 7) != 4) {
                uint8_t d = fn[j + 3];
                if (d >= 0x08 && d <= 0x60) {
                    out.offEnemyHeadSub = d;
                    break;
                }
            }
            if (j == 0) break;
        }
    }

    return out.fnBarUpdate != nullptr;
}

static bool ParseBarUpdate(const PeImageView& pe, uint8_t* fn, ResolvedGameLayout& out) {
    const size_t avail = pe.CodeAvail(fn, 0x700);
    if (avail < 0x300) return false;

    static const uint8_t kOffBE[4] = {0xBE, 0x00, 0x00, 0x00};
    static const uint8_t kDivss[2] = {0x0F, 0x5E};

    // 1. Extract `offEnemyHealthMod` near `call [reg + 0x148]` (inlined OR non-inlined GetHealthModule)
    size_t posMaxHp = FindVCallDisp32(fn, avail, 0x148);
    if (posMaxHp != static_cast<size_t>(-1)) {
        out.hasScaledMax = posMaxHp >= 16 &&
            !memcmp(fn + posMaxHp - 16, "\xba\xff\xff\xff\xff\x48\x8b\x07\x48\x8b\xcf", 11);
        size_t winStart = (posMaxHp > 0x58) ? (posMaxHp - 0x58) : 0;
        // Case A: inlined `mov rax, [reg+offHM]; ... ucomiss xmm*, [rax+0x4C]`
        for (size_t k = posMaxHp - 4; k > winStart && !out.resolvedHealthMod; --k) {
            if (fn[k] == 0x0F && fn[k + 1] == 0x2E && (fn[k + 2] & 0xC7) == 0x40 && fn[k + 3] == 0x4C) {
                size_t mStart = (k > 32) ? (k - 32) : 0;
                for (size_t m = k - 7; m >= mStart; --m) {
                    if ((fn[m] == 0x48 || fn[m] == 0x49) && fn[m + 1] == 0x8B &&
                        (fn[m + 2] & 0xF8) == 0x80 && (fn[m + 2] & 7) != 4) {
                        int32_t d = ReadI32(fn + m + 3);
                        if (d >= 0x200 && d <= 0x2000) {
                            out.offEnemyHealthMod = static_cast<uint32_t>(d);
                            out.resolvedHealthMod = true;
                            break;
                        }
                    }
                    if (m == 0) break;
                }
            }
        }
        // Case B: non-inlined helper `call GetHealthModule` whose body reads `[reg+offHM]` & `[rax+0x4C]`
        if (!out.resolvedHealthMod) {
            size_t cStart = (posMaxHp > 0x38) ? (posMaxHp - 0x38) : 0;
            for (size_t k = posMaxHp - 5; k >= cStart && !out.resolvedHealthMod; --k) {
                if (fn[k] == 0xE8) {
                    uint8_t* hmFn = fn + k + 5 + ReadI32(fn + k + 1);
                    size_t hmAvail = pe.CodeAvail(hmFn, 0x50);
                    if (hmAvail < 0x20) continue;
                    bool hasActiveChk = false;
                    for (size_t u = 0; u + 4 <= hmAvail; ++u) {
                        if (hmFn[u] == 0x0F && hmFn[u + 1] == 0x2E &&
                            (hmFn[u + 2] & 0xC7) == 0x40 && hmFn[u + 3] == 0x4C) {
                            hasActiveChk = true;
                            break;
                        }
                    }
                    if (!hasActiveChk) continue;
                    for (size_t m = 0; m + 7 <= hmAvail; ++m) {
                        if ((hmFn[m] == 0x48 || hmFn[m] == 0x49) && hmFn[m + 1] == 0x8B &&
                            (hmFn[m + 2] & 0xF8) == 0x80 && (hmFn[m + 2] & 7) != 4) {
                            int32_t d = ReadI32(hmFn + m + 3);
                            if (d >= 0x200 && d <= 0x2000) {
                                out.offEnemyHealthMod = static_cast<uint32_t>(d);
                                out.resolvedHealthMod = true;
                                break;
                            }
                        }
                    }
                }
                if (k == 0) break;
            }
        }
    }

    // 2. Find `CHudEnemyHpItem::Update` call site: passes [rsp+20h] & [rsp+28h] before `E8 rel32` + verified callee body
    static const uint8_t kRsp20[2] = {0x24, 0x20};
    static const uint8_t kRsp28[2] = {0x24, 0x28};
    for (size_t k = 64; k + 5 <= avail; ++k) {
        if (fn[k] != 0xE8) continue;
        const uint8_t* win = fn + (k - 64);
        if (FindBytes(win, 64, kRsp20, 2) == static_cast<size_t>(-1) ||
            FindBytes(win, 64, kRsp28, 2) == static_cast<size_t>(-1)) {
            continue;
        }
        uint8_t* cand = fn + k + 5 + ReadI32(fn + k + 1);
        size_t cAvail = pe.CodeAvail(cand, 0x260);
        if (cAvail >= 0x140 &&
            FindVCallDisp32(cand, cAvail, 0x698) != static_cast<size_t>(-1) &&
            FindBytes(cand, cAvail, kOffBE, sizeof(kOffBE)) != static_cast<size_t>(-1) &&
            FindBytes(cand, cAvail, kDivss, sizeof(kDivss)) != static_cast<size_t>(-1)) {
            out.fnItemUpdate = cand;
            break;
        }
    }

    return out.fnItemUpdate != nullptr;
}

// Follow the alternate aim query feeding the five-argument bars call. Validate
// both RIP references and the pointer-array stride before using the roster.
static uintptr_t FindAimRoster(const PeImageView& pe, ResolvedGameLayout& layout) {
    auto fn = layout.fnHudOnUpdate;
    const size_t n = pe.CodeAvail(fn, 0x400);
    for (size_t i = 0; i + 34 <= n; ++i) {
        auto p = fn + i;
        if (p[0] != 0xe8 || p[29] != 0xe8 ||
            p + 34 + ReadI32(p + 30) != layout.fnUpdateEnemyBars ||
            memcmp(p + 18, "\x48\x8b\xd7\x40\x88\x74\x24\x20", 8)) continue;
        auto query = p + 5 + ReadI32(p + 1);
        const size_t m = pe.CodeAvail(query, 0x100);
        for (size_t j = 0; j + 32 <= m; ++j) {
            auto q = query + j;
            if (memcmp(q, "\x48\x8b\x1d", 3) || memcmp(q + 10, "\x8b\x05", 2) ||
                memcmp(q + 28, "\x48\x8d\x0c\xc3", 4)) continue;
            auto data = reinterpret_cast<uintptr_t>(q + 7) + ReadI32(q + 3);
            auto count = reinterpret_cast<uintptr_t>(q + 16) + ReadI32(q + 12);
            if (count != data + 8 || !pe.IsInWritableData(data) ||
                !pe.IsInWritableData(count + 3)) continue;
            // Recover the same local player passed to the alternate query.
            if (i >= 22 && !memcmp(p-22, "\x48\x8b\x05", 3) &&
                !memcmp(p-10, "\x48\x8b\xa8", 3) && !memcmp(p-3, "\x48\x8b\xcd", 3)) {
                auto root = reinterpret_cast<uintptr_t>(p-15) + ReadI32(p-19);
                auto offset = ReadI32(p-7);
                if (pe.IsInWritableData(root) && offset > 0 && offset < 0x4000) {
                    layout.playerRoot = root;
                    layout.playerOffset = offset;
                }
            }
            return data;
        }
    }
    return 0;
}

static bool ResolveGameLayoutSEH(uint8_t* gameBase, ResolvedGameLayout& out) {
    __try {
        PeImageView pe;
        if (!ParsePeImage(gameBase, pe)) return false;

        out.gameDllSizeOfImage = pe.sizeOfImage;
        out.gameDllTimeDateStamp = pe.timeDateStamp;

        uintptr_t vtbl = FindRttiPrimaryVtable(pe, ".?AVHudEnemyHp@@");
        if (!vtbl) return false;
        out.hudVtable = vtbl;

        // Check slot 178 first (Steam 1.55 & DevTools), then scan vtable slots 0..255 in case of inheritance shift.
        constexpr int kDefaultSlot = 178;
        bool foundOnUpdate = false;
        for (int pass = 0; pass < 2 && !foundOnUpdate; ++pass) {
            int startSlot = (pass == 0) ? kDefaultSlot : 0;
            int endSlot   = (pass == 0) ? (kDefaultSlot + 1) : 256;
            for (int s = startSlot; s < endSlot; ++s) {
                if (pass == 1 && s == kDefaultSlot) continue;
                uintptr_t fnAddr = ReadPtr(reinterpret_cast<const uint8_t*>(vtbl + static_cast<size_t>(s) * 8));
                if (!pe.IsInCode(fnAddr)) {
                    if (pass == 1 && s > 4) break;
                    continue;
                }
                if (InspectHudOnUpdate(pe, reinterpret_cast<uint8_t*>(fnAddr), out)) {
                    out.hudOnUpdateSlot = s;
                    foundOnUpdate = true;
                    break;
                }
            }
        }
        if (!foundOnUpdate || !out.fnUpdateEnemyBars) return false;

        if (!ParseUpdateEnemyBars(pe, out.fnUpdateEnemyBars, out)) return false;
        ParseBarUpdate(pe, out.fnBarUpdate, out);
        out.aimRoster = FindAimRoster(pe, out);
        return out.fnItemUpdate != nullptr || out.addrGGamePtr != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void FormatHexBytes(const uint8_t* p, size_t n, char* outBuf, size_t outCap) {
    size_t pos = 0;
    for (size_t i = 0; i < n && pos + 4 < outCap; ++i) {
        pos += static_cast<size_t>(snprintf(outBuf + pos, outCap - pos, i ? " %02X" : "%02X", p[i]));
    }
}

} // namespace

bool ResolveGameLayout(uint8_t* gameBase, ResolvedGameLayout& out) {
    out = ResolvedGameLayout{};
    if (!gameBase) return false;
    return ResolveGameLayoutSEH(gameBase, out);
}

// Enables vanilla HudEnemyHp layer outside Be the Zombie if not already patched by crinloader.
static void EnableHudEnemyHpIfVanilla() {
    uint8_t* addr = g_layout.enablePatchAddr;
    unsigned rva = (addr && g_gameDllBase) ? static_cast<unsigned>(addr - g_gameDllBase) : 0u;

    if (g_layout.enablePatchStatus == EnablePatchStatus::UnpatchedRel8 && addr) {
        const size_t patchLen = g_layout.enablePatchTestLen + 1; // testLen NOPs + change 0x75 -> 0xEB
        DWORD oldProt = 0;
        if (VirtualProtect(addr, patchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            for (size_t i = 0; i < g_layout.enablePatchTestLen; ++i) addr[i] = 0x90;
            addr[g_layout.enablePatchTestLen] = 0xEB; // jmp rel8 (always show HudEnemyHp)
            DWORD dummy = 0;
            VirtualProtect(addr, patchLen, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), addr, patchLen);
            LogPrintf("Enabled HudEnemyHp layer at gamedll+0x%x (standalone mode, rel8).", rva);
        } else {
            LogPrintf("ERROR: VirtualProtect failed for HudEnemyHp enable patch at gamedll+0x%x.", rva);
        }
    } else if (g_layout.enablePatchStatus == EnablePatchStatus::UnpatchedRel32 && addr) {
        const size_t patchLen = g_layout.enablePatchTestLen + 2; // testLen+1 NOPs + change 0F 85 -> 90 E9
        DWORD oldProt = 0;
        if (VirtualProtect(addr, patchLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
            for (size_t i = 0; i <= g_layout.enablePatchTestLen; ++i) addr[i] = 0x90;
            addr[g_layout.enablePatchTestLen + 1] = 0xE9; // jmp rel32 (same next-IP as 0F 85 rel32)
            DWORD dummy = 0;
            VirtualProtect(addr, patchLen, oldProt, &dummy);
            FlushInstructionCache(GetCurrentProcess(), addr, patchLen);
            LogPrintf("Enabled HudEnemyHp layer at gamedll+0x%x (standalone mode, rel32).", rva);
        } else {
            LogPrintf("ERROR: VirtualProtect failed for HudEnemyHp enable patch at gamedll+0x%x.", rva);
        }
    } else if (g_layout.enablePatchStatus == EnablePatchStatus::AlreadyPatched) {
        LogPrintf("HudEnemyHp layer at gamedll+0x%x already patched (e.g. crinloader) - leaving intact.", rva);
    } else {
        LogPrintf("WARN: HudEnemyHp enable check not found in HudEnemyHp::OnUpdate - leaving intact.");
    }
}

bool GameHooksInit() {
    HMODULE hGame = GetModuleHandleA("gamedll_x64_rwdi.dll");
    HMODULE hEngine = GetModuleHandleA("engine_x64_rwdi.dll");
    if (!hGame || !hEngine) {
        LogPrintf("GameHooksInit failed: hGame=%p hEngine=%p", hGame, hEngine);
        return false;
    }

    g_gameDllBase = reinterpret_cast<uint8_t*>(hGame);
    g_engineDllBase = reinterpret_cast<uint8_t*>(hEngine);

    // 1. Resolve engine exports (version-independent across Steam / Epic / GOG)
    g_fnGetCombinedMatrix = reinterpret_cast<FnGetCombinedMatrix>(
        GetProcAddress(hEngine, "?GetCombinedMatrix@IBaseCamera@@QEAAAEBVmtx44@@XZ"));
    g_fnGetCameraPos = reinterpret_cast<FnGetCameraPos>(
        GetProcAddress(hEngine, "?GetPosition@IBaseCamera@@QEBA?BVvec3@@XZ"));
    g_fnSetVisible = reinterpret_cast<FnSetVisible>(
        GetProcAddress(hEngine, "?SetVisible@IUIElement@@QEAAX_N@Z"));

    void* pTakeDamage = reinterpret_cast<void*>(
        GetProcAddress(hEngine, "?TakeDamage@IControlObject@@UEAAXAEBUSDamageInfo@@@Z"));

    LogPrintf("Engine exports: GetCombinedMatrix=%p GetPosition=%p SetVisible=%p TakeDamage=%p",
              g_fnGetCombinedMatrix, g_fnGetCameraPos, g_fnSetVisible, pTakeDamage);

    // 2. Dynamically resolve gamedll_x64_rwdi.dll layout via RTTI + structural code analysis
    bool resolved = ResolveGameLayout(g_gameDllBase, g_layout);
    auto rvaOf = [](const void* p) -> unsigned {
        if (!p || !g_gameDllBase) return 0u;
        uintptr_t a = reinterpret_cast<uintptr_t>(p);
        uintptr_t b = reinterpret_cast<uintptr_t>(g_gameDllBase);
        return (a >= b) ? static_cast<unsigned>(a - b) : 0u;
    };
    LogPrintf("GameDLL layout (size=0x%x ts=0x%08x resolved=%d): vtbl=+0x%x OnUpdate[%d]=+0x%x Bars=+0x%x BarUpd=+0x%x ItemUpd=+0x%x",
              g_layout.gameDllSizeOfImage, g_layout.gameDllTimeDateStamp, resolved ? 1 : 0,
              rvaOf(reinterpret_cast<const void*>(g_layout.hudVtable)),
              g_layout.hudOnUpdateSlot, rvaOf(g_layout.fnHudOnUpdate),
              rvaOf(g_layout.fnUpdateEnemyBars), rvaOf(g_layout.fnBarUpdate),
              rvaOf(g_layout.fnItemUpdate));
    LogPrintf("Resolved offsets: g_pGame=+0x%x (+0x%x -> +0x%x -> +0x%x) IsDead=+0x%x(%d) HealthMod=+0x%x(%d) Head=+0x%x/vtbl+0x%x",
              rvaOf(reinterpret_cast<const void*>(g_layout.addrGGamePtr)),
              g_layout.offGameSession, g_layout.offSessionCamMgr, g_layout.offCamMgrCamera,
              g_layout.offEnemyIsDeadSub, g_layout.resolvedIsDeadSub ? 1 : 0,
              g_layout.offEnemyHealthMod, g_layout.resolvedHealthMod ? 1 : 0,
              g_layout.offEnemyHeadSub, g_layout.offHeadVtblSlot);

    // 3. Enable HudEnemyHp if vanilla (no crinloader)
    EnableHudEnemyHpIfVanilla();

    // 4. Hook CHudEnemyHpItem::Update using dynamic x64 prologue boundary decoding
    if (g_layout.fnItemUpdate) {
        size_t stolen = ComputeSafeHookStolenLen(g_layout.fnItemUpdate, 14, 40);
        if (stolen >= 14) {
            if (InstallInlineHook(g_hookHudHp, g_layout.fnItemUpdate, &HkHudEnemyHpUpdate, stolen)) {
                LogPrintf("Hooked CHudEnemyHpItem::Update at %p (gamedll+0x%x, stolen=%zu)",
                          g_layout.fnItemUpdate, rvaOf(g_layout.fnItemUpdate), stolen);
            } else {
                LogPrintf("ERROR: Failed to hook CHudEnemyHpItem::Update at %p", g_layout.fnItemUpdate);
            }
        } else {
            char hexBuf[96] = {};
            FormatHexBytes(g_layout.fnItemUpdate, 24, hexBuf, sizeof(hexBuf));
            LogPrintf("WARN: CHudEnemyHpItem::Update unsafe prologue at gamedll+0x%x: [%s]",
                      rvaOf(g_layout.fnItemUpdate), hexBuf);
        }
    } else {
        LogPrintf("WARN: CHudEnemyHpItem::Update not resolved (unsupported game version?)");
    }

    // 5. Hook IControlObject::TakeDamage using dynamic x64 prologue boundary decoding
    if (pTakeDamage) {
        size_t stolen = ComputeSafeHookStolenLen(pTakeDamage, 14, 40);
        if (stolen >= 14) {
            if (InstallInlineHook(g_hookTakeDamage, pTakeDamage, &HkTakeDamage, stolen)) {
                LogPrintf("Hooked IControlObject::TakeDamage at %p (stolen=%zu)", pTakeDamage, stolen);
            } else {
                LogPrintf("ERROR: Failed to hook IControlObject::TakeDamage");
            }
        } else {
            char hexBuf[96] = {};
            FormatHexBytes(reinterpret_cast<const uint8_t*>(pTakeDamage), 24, hexBuf, sizeof(hexBuf));
            LogPrintf("WARN: IControlObject::TakeDamage unsafe prologue: [%s]", hexBuf);
        }
    }

    s_ray = reinterpret_cast<RayFn>(GetProcAddress(hEngine,
        "?Raytrace@IGSObject@@QEAAEEPEAUSCollision@@AEBVvec3@@AEAV3@GPEAVIControlObject@@IIH@Z"));
    LogPrintf("BOW playerRoot=+0x%x playerOffset=0x%x ray=%d scaledMax=%d",
              rvaOf(reinterpret_cast<void*>(g_layout.playerRoot)), g_layout.playerOffset,
              s_ray != nullptr, g_layout.hasScaledMax);
    if (g_layout.aimRoster && g_layout.resolvedHealthMod) {
        auto fn = g_layout.fnUpdateEnemyBars;
        size_t len = ComputeSafeHookStolenLen(fn, 14, 40);
        if (len >= 14) InstallInlineHook(g_hookBars, fn, &HkBars, len);
    }
    LogPrintf("BOW aim roster=+0x%x observer=%d",
              rvaOf(reinterpret_cast<void*>(g_layout.aimRoster)), g_hookBars.installed);
    if (!g_layout.addrGGamePtr) {
        LogPrintf("WARN: Active camera global (g_pGame) not resolved - 3D overlay projection unavailable.");
    }

    return g_hookHudHp.installed || g_hookTakeDamage.installed;
}

void GameHooksShutdown() {
    RemoveInlineHook(g_hookBars);
    RemoveInlineHook(g_hookTakeDamage);
    RemoveInlineHook(g_hookHudHp);
    AcquireSRWLockExclusive(&g_stateLock);
    g_enemies.clear();
    g_popups.clear();
    ReleaseSRWLockExclusive(&g_stateLock);
}

void GameHooksUpdateAndSnapshot(float dt, FrameSnapshot& out) {
    out.hasCamera = SafeGetActiveCamera(out.viewProj, out.camPos);
    out.enemies.clear();
    out.popups.clear();

    double now = GetNowSeconds();
    if (dt < 0.0f) dt = 0.0f;
    if (dt > 0.1f) dt = 0.1f;

    AcquireSRWLockExclusive(&g_stateLock);

    // Update & prune tracked enemies
    for (auto it = g_enemies.begin(); it != g_enemies.end(); ) {
        auto& e = it->second;
        bool recentlyAimed = (now - e.lastAimedTime) < 0.28;
        bool recentlyHit   = (now - e.lastDamageTime) < static_cast<double>(g_cfg.lingerSeconds);
        e.isAimed = recentlyAimed;

        // Prune dead enemies quickly (0.30s) so corpses never linger with stale bars,
        // or untracked enemies after timeout.
        if ((e.isDead && (now - e.deathTime) > 0.30) || (!recentlyAimed && !recentlyHit)) {
            it = g_enemies.erase(it);
            continue;
        }

        // Refresh live HP, IsDead(), and head position EVERY frame for ALL living tracked enemies
        // (including aimed enemies, because vanilla HudEnemyHp stops updating on the death frame!)
        if (!e.isDead) {
            float prevHP = e.curHP;
            bool deadNow = SafeIsEnemyDead(e.enemyPtr);
            float c = 0.0f, m = 0.0f;
            if (deadNow) {
                e.curHP = 0.0f;
                e.isDead = true;
                e.deathTime = now;
                if (prevHP >= g_cfg.minDamage && (now - e.lastPopupTime) > 0.04) {
                    SpawnDamagePopupLocked(e.worldPos, prevHP, e.maxHP, true);
                    e.lastPopupTime = now;
                    e.lastDamageTime = now;
                }
            } else if (SafeReadEnemyHealth(e.enemyPtr, c, m)) {
                float newHP = (c < 0.0f) ? 0.0f : c;
                e.curHP = newHP;
                // Preserve scaled maxHP from HudEnemyHp when larger than base HealthModule+0x7c
                if (m > e.maxHP) e.maxHP = m;
                if (e.curHP > e.maxHP) e.maxHP = e.curHP;
                if (e.curHP <= 0.01f) {
                    e.curHP = 0.0f;
                    e.isDead = true;
                    e.deathTime = now;
                } else {
                    Vec3 p;
                    if (SafeGetEnemyHeadPos(e.enemyPtr, p)) {
                        e.worldPos = p;
                    }
                }
                if ((prevHP - e.curHP) >= g_cfg.minDamage && (now - e.lastPopupTime) > 0.04) {
                    float dealt = prevHP - e.curHP;
                    SpawnDamagePopupLocked(e.worldPos, dealt, e.maxHP, e.isDead);
                    e.lastPopupTime = now;
                    e.lastDamageTime = now;
                }
            } else {
                // Entity despawned or invalid
                it = g_enemies.erase(it);
                continue;
            }
        }

        // Smoothly drain trailing displayHP toward curHP (fast drain so it never feels sluggish)
        if (e.displayHP > e.curHP) {
            float drainSpeed = (std::max)(e.maxHP * 1.4f, (e.displayHP - e.curHP) * 7.5f);
            e.displayHP -= drainSpeed * dt;
            if (e.displayHP < e.curHP) e.displayHP = e.curHP;
        } else {
            e.displayHP = e.curHP;
        }

        out.enemies.push_back(e);
        ++it;
    }

    // Update & prune floating damage popups
    for (auto it = g_popups.begin(); it != g_popups.end(); ) {
        it->age += dt;
        if (it->age >= it->duration) {
            it = g_popups.erase(it);
            continue;
        }
        // Smooth upward float (decelerating slightly)
        float t = it->age / it->duration;
        float speedFactor = 1.0f - 0.55f * t;
        it->screenOffsetY -= g_cfg.dmgFloatSpeed * speedFactor * dt;
        it->screenOffsetX += it->screenVelX * (1.0f - t) * dt;
        out.popups.push_back(*it);
        ++it;
    }

    ReleaseSRWLockExclusive(&g_stateLock);
}

bool WorldToScreen(const Mtx44& vp, const Vec3& world, float screenW, float screenH, float& outX, float& outY) {
    float cx = vp.m[0]  * world.x + vp.m[1]  * world.y + vp.m[2]  * world.z + vp.m[3];
    float cy = vp.m[4]  * world.x + vp.m[5]  * world.y + vp.m[6]  * world.z + vp.m[7];
    float cw = vp.m[12] * world.x + vp.m[13] * world.y + vp.m[14] * world.z + vp.m[15];

    if (cw <= 0.05f) return false;

    float invW = 1.0f / cw;
    float ndcX = cx * invW;
    float ndcY = cy * invW;

    if (ndcX < -1.25f || ndcX > 1.25f || ndcY < -1.25f || ndcY > 1.25f) return false;

    outX = (ndcX * 0.5f + 0.5f) * screenW;
    outY = (0.5f - ndcY * 0.5f) * screenH;
    return true;
}
