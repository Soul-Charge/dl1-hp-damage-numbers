#pragma once
#include <windows.h>
#include <cstdint>
#include <vector>

struct Vec3 {
    float x, y, z;
};

struct Mtx44 {
    float m[16];
};

struct TrackedEnemy {
    uintptr_t enemyPtr = 0;
    float curHP = 0.0f;
    float maxHP = 0.0f;
    float displayHP = 0.0f;     // Smoothly trails curHP for damage-drain animation
    Vec3 worldPos = {0, 0, 0};  // 3D head/bar anchor
    double lastAimedTime = 0.0;
    double lastDamageTime = 0.0;
    double lastPopupTime = 0.0; // Dedup between TakeDamage hook and HP-delta fallback
    double deathTime = 0.0;     // Non-zero once HP <= 0
    bool isAimed = false;
    bool isDead = false;
};

struct DamagePopup {
    Vec3 worldPos = {0, 0, 0};
    float amount = 0.0f;
    float age = 0.0f;
    float duration = 1.15f;
    float screenOffsetX = 0.0f;
    float screenVelX = 0.0f;
    float screenOffsetY = 0.0f;
    bool isCrit = false;
    bool isKill = false;
};

struct BowEvents {
    unsigned hud, damage, resolved, hits, spawned;
    unsigned scans, targets, fallback, deltas;
    unsigned candidates, blocked, picked;
};
BowEvents TakeBowEvents();

struct FrameSnapshot {
    bool hasCamera = false;
    Mtx44 viewProj = {};
    Vec3 camPos = {0, 0, 0};
    std::vector<TrackedEnemy> enemies;
    std::vector<DamagePopup> popups;
};

enum class EnablePatchStatus {
    NotFound,
    UnpatchedRel8,
    UnpatchedRel32,
    AlreadyPatched,
};

struct ResolvedGameLayout {
    uint32_t  gameDllSizeOfImage   = 0;
    uint32_t  gameDllTimeDateStamp = 0;

    uintptr_t hudVtable            = 0;
    int       hudOnUpdateSlot      = -1;
    uint8_t*  fnHudOnUpdate        = nullptr;
    uint8_t*  fnUpdateEnemyBars    = nullptr;
    uint8_t*  fnBarUpdate          = nullptr;
    uint8_t*  fnItemUpdate         = nullptr;
    uintptr_t aimRoster = 0;
    uintptr_t playerRoot = 0;
    uint32_t playerOffset = 0;
    bool hasScaledMax = false;

    EnablePatchStatus enablePatchStatus = EnablePatchStatus::NotFound;
    uint8_t*  enablePatchAddr      = nullptr;
    size_t    enablePatchTestLen   = 0;

    uintptr_t addrGGamePtr         = 0;
    uint32_t  offGameSession       = 0;
    uint32_t  offSessionCamMgr     = 0;
    uint32_t  offCamMgrCamera      = 0;

    uint32_t  offEnemyIsDeadSub    = 0x350;
    uint32_t  offEnemyHealthMod    = 0xce8;
    uint32_t  offEnemyHeadSub      = 0x18;
    uint32_t  offHeadVtblSlot      = 0x1c8;
    bool      resolvedIsDeadSub    = false;
    bool      resolvedHealthMod    = false;
};

// Dynamically resolves gamedll_x64_rwdi.dll HUD hooks, camera chain, and AI struct offsets
// via MSVC x64 RTTI and structural code inspection (Steam / Epic / GOG / DevTools compatible).
bool ResolveGameLayout(uint8_t* gameBase, ResolvedGameLayout& out);

bool GameHooksInit();
void GameHooksShutdown();

// Called once per frame on the render thread (Present) to advance animations & get a thread-safe snapshot.
void GameHooksUpdateAndSnapshot(float dt, FrameSnapshot& out);

// Helper: project 3D world position using Mtx44 to screen pixels.
bool WorldToScreen(const Mtx44& vp, const Vec3& world, float screenW, float screenH, float& outX, float& outY);
