#include "hook.h"
#include <cstring>

static size_t DecodeSafeModRM(const uint8_t* p, size_t avail, bool& outIsRipRel) {
    outIsRipRel = false;
    if (avail < 1) return 0;
    uint8_t modrm = p[0];
    uint8_t mod = (modrm >> 6) & 3;
    uint8_t rm  = modrm & 7;
    size_t len = 1;

    if (mod == 3) {
        return len;
    }
    if (mod == 0 && rm == 5) {
        outIsRipRel = true;
        return 0;
    }

    uint8_t base = rm;
    if (rm == 4) {
        // SIB byte follows
        if (avail < 2) return 0;
        base = p[1] & 7;
        len += 1;
    }

    if (mod == 0) {
        if (rm == 4 && base == 5) len += 4; // [index*scale + disp32]
    } else if (mod == 1) {
        len += 1;
    } else if (mod == 2) {
        len += 4;
    }
    return (len <= avail) ? len : 0;
}

static size_t DecodeSingleSafeX64Insn(const uint8_t* code, size_t avail) {
    if (!code || avail == 0) return 0;

    // Recognize CET endbr64 (F3 0F 1E FA)
    if (avail >= 4 && code[0] == 0xF3 && code[1] == 0x0F && code[2] == 0x1E && code[3] == 0xFA) {
        return 4;
    }

    size_t pos = 0;
    bool has66 = false;
    bool hasF2 = false;
    bool hasF3 = false;

    // Legacy prefixes (safe subset)
    while (pos < avail) {
        uint8_t b = code[pos];
        if (b == 0x66) { has66 = true; ++pos; }
        else if (b == 0xF2) { hasF2 = true; ++pos; }
        else if (b == 0xF3) { hasF3 = true; ++pos; }
        else break;
    }
    if (pos >= avail) return 0;

    // Optional REX prefix
    bool rexW = false;
    if ((code[pos] & 0xF0) == 0x40) {
        rexW = (code[pos] & 0x08) != 0;
        ++pos;
    }
    if (pos >= avail) return 0;

    uint8_t op = code[pos++];
    bool hasModRM = false;
    size_t immSize = 0;

    if (op == 0x0F) {
        if (pos >= avail) return 0;
        uint8_t op2 = code[pos++];
        switch (op2) {
            case 0x10: case 0x11: case 0x12: case 0x13:
            case 0x14: case 0x15: case 0x16: case 0x17:
            case 0x1F: // multi-byte nop
            case 0x28: case 0x29: case 0x2A: case 0x2C: case 0x2D: case 0x2E: case 0x2F:
            case 0x51: case 0x54: case 0x55: case 0x56: case 0x57:
            case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            case 0x6E: case 0x7E:
            case 0xAF: // imul
            case 0xB6: case 0xB7: case 0xBE: case 0xBF: // movzx / movsx
                hasModRM = true;
                break;
            default:
                // cmovcc (0x40..0x4F) and setcc (0x90..0x9F)
                if ((op2 >= 0x40 && op2 <= 0x4F) || (op2 >= 0x90 && op2 <= 0x9F)) {
                    hasModRM = true;
                } else {
                    return 0; // Reject Jcc (0x80..0x8F) and unknown 0F opcodes
                }
                break;
        }
    } else if (op >= 0x50 && op <= 0x5F) {
        // push/pop r64
        return pos;
    } else if (op == 0x90 || op == 0x98 || op == 0x99) {
        // nop / cdqe / cqo
        return pos;
    } else if (op >= 0xB0 && op <= 0xB7) {
        // mov r8, imm8
        immSize = 1;
    } else if (op >= 0xB8 && op <= 0xBF) {
        // mov r32/r64, imm
        immSize = rexW ? 8 : (has66 ? 2 : 4);
    } else if (op == 0x6A) {
        immSize = 1; // push imm8
    } else if (op == 0x68) {
        immSize = has66 ? 2 : 4; // push imm32
    } else if ((op & 0xC4) == 0x00 && (op & 7) <= 3) {
        // 00..03, 08..0B, 10..13, 18..1B, 20..23, 28..2B, 30..33, 38..3B (ALU r/m, r)
        hasModRM = true;
    } else if ((op & 0xC4) == 0x04 && ((op & 7) == 4 || (op & 7) == 5)) {
        // 04/05, 0C/0D, ..., 3C/3D (ALU al/rax, imm)
        immSize = ((op & 1) == 0) ? 1 : (has66 && !rexW ? 2 : 4);
    } else if (op == 0xA8) {
        immSize = 1; // test al, imm8
    } else if (op == 0xA9) {
        immSize = (has66 && !rexW) ? 2 : 4; // test eax/rax, imm32
    } else if (op == 0x63 || (op >= 0x84 && op <= 0x8B) || op == 0x8D) {
        // movsxd, test, xchg, mov, lea
        hasModRM = true;
    } else if (op == 0x80 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6 || op == 0x6B) {
        hasModRM = true;
        immSize = 1;
    } else if (op == 0x81 || op == 0xC7 || op == 0x69) {
        hasModRM = true;
        immSize = (has66 && !rexW) ? 2 : 4;
    } else if (op == 0xD0 || op == 0xD1 || op == 0xD2 || op == 0xD3) {
        hasModRM = true;
    } else if (op == 0xF6 || op == 0xF7) {
        if (pos >= avail) return 0;
        uint8_t reg = (code[pos] >> 3) & 7;
        hasModRM = true;
        if (reg <= 1) {
            immSize = (op == 0xF6) ? 1 : ((has66 && !rexW) ? 2 : 4);
        }
    } else {
        // Reject branches (E8/E9/EB/70..7F/FF), ret (C2/C3), int3 (CC), and unknown opcodes
        (void)hasF2;
        (void)hasF3;
        return 0;
    }

    if (hasModRM) {
        bool isRipRel = false;
        size_t mlen = DecodeSafeModRM(code + pos, avail - pos, isRipRel);
        if (mlen == 0 || isRipRel) return 0;
        pos += mlen;
    }

    if (pos + immSize > avail) return 0;
    return pos + immSize;
}

size_t ComputeSafeHookStolenLen(const void* target, size_t minLen, size_t maxLen) {
    if (!target || minLen == 0 || maxLen < minLen) return 0;
    __try {
        const uint8_t* p = static_cast<const uint8_t*>(target);
        size_t total = 0;
        while (total < minLen) {
            size_t ilen = DecodeSingleSafeX64Insn(p + total, maxLen - total);
            if (ilen == 0) return 0;
            total += ilen;
            if (total > maxLen) return 0;
        }
        return total;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

static void WriteAbsJump(uint8_t* dst, void* target) {
    // jmp qword ptr [rip+0]
    dst[0] = 0xFF;
    dst[1] = 0x25;
    dst[2] = 0x00;
    dst[3] = 0x00;
    dst[4] = 0x00;
    dst[5] = 0x00;
    uint64_t addr = reinterpret_cast<uint64_t>(target);
    memcpy(dst + 6, &addr, 8);
}

bool InstallInlineHook(InlineHook& hook, void* target, void* detour, size_t stolenLen) {
    if (!target || !detour || stolenLen < 14 || stolenLen > sizeof(hook.origBytes)) {
        return false;
    }

    uint8_t* tramp = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return false;

    memcpy(hook.origBytes, target, stolenLen);
    memcpy(tramp, target, stolenLen);
    WriteAbsJump(tramp + stolenLen, static_cast<uint8_t*>(target) + stolenLen);

    DWORD oldProt = 0;
    if (!VirtualProtect(target, stolenLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        VirtualFree(tramp, 0, MEM_RELEASE);
        return false;
    }

    WriteAbsJump(static_cast<uint8_t*>(target), detour);
    for (size_t i = 14; i < stolenLen; ++i) {
        static_cast<uint8_t*>(target)[i] = 0x90; // NOP pad
    }

    DWORD dummy = 0;
    VirtualProtect(target, stolenLen, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, stolenLen);
    FlushInstructionCache(GetCurrentProcess(), tramp, 64);

    hook.target = target;
    hook.trampoline = tramp;
    hook.stolenLen = stolenLen;
    hook.installed = true;
    return true;
}

void RemoveInlineHook(InlineHook& hook) {
    if (!hook.installed || !hook.target) return;
    DWORD oldProt = 0;
    if (VirtualProtect(hook.target, hook.stolenLen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        memcpy(hook.target, hook.origBytes, hook.stolenLen);
        DWORD dummy = 0;
        VirtualProtect(hook.target, hook.stolenLen, oldProt, &dummy);
        FlushInstructionCache(GetCurrentProcess(), hook.target, hook.stolenLen);
    }
    if (hook.trampoline) {
        VirtualFree(hook.trampoline, 0, MEM_RELEASE);
        hook.trampoline = nullptr;
    }
    hook.installed = false;
}

bool PatchVTableSlot(void** vtable, size_t index, void* detour, void** outOrig) {
    if (!vtable || !detour) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    if (outOrig) *outOrig = vtable[index];
    vtable[index] = detour;
    DWORD dummy = 0;
    VirtualProtect(&vtable[index], sizeof(void*), oldProt, &dummy);
    return true;
}
