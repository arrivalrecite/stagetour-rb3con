#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstring>
#include "log.hpp"

namespace Hook {

struct InsnInfo {
    uint8_t len = 0;
    bool hasRipRel = false;
    uint8_t dispOffset = 0;
    bool isRel32Branch = false; // E8 call / E9 jmp
};

// Minimal x86-64 instruction length decoder covering standard MSVC/LLVM/IL2CPP prologues
inline InsnInfo DecodeX64(const uint8_t* p) {
    InsnInfo info{};
    size_t i = 0;
    bool pfx66 = false;
    uint8_t rex = 0;

    // Legacy prefixes
    while (i < 15) {
        uint8_t b = p[i];
        if (b == 0x66) { pfx66 = true; i++; }
        else if (b == 0x67 || b == 0xF0 || b == 0xF2 || b == 0xF3 ||
                 b == 0x26 || b == 0x2E || b == 0x36 || b == 0x3E ||
                 b == 0x64 || b == 0x65) { i++; }
        else break;
    }
    if (i < 15 && (p[i] & 0xF0) == 0x40) {
        rex = p[i++];
    }
    bool rexW = (rex & 0x08) != 0;

    auto decodeModRM = [&](size_t& idx, int immBytes) -> bool {
        uint8_t modrm = p[idx++];
        uint8_t mod = (modrm >> 6) & 3;
        uint8_t rm = modrm & 7;
        if (mod != 3 && rm == 4) {
            uint8_t sib = p[idx++];
            uint8_t base = sib & 7;
            if (mod == 0 && base == 5) idx += 4;
        } else if (mod == 0 && rm == 5) {
            info.hasRipRel = true;
            info.dispOffset = (uint8_t)idx;
            idx += 4;
        }
        if (mod == 1) idx += 1;
        else if (mod == 2) idx += 4;
        idx += immBytes;
        return true;
    };

    uint8_t op = p[i++];
    if (op == 0x0F) {
        uint8_t op2 = p[i++];
        // 0F 1F /0 (multi-byte NOP), 0F 10/11/28/29 (SSE mov), 0F 40..4F (cmov), 0F AF (imul), 0F B6/B7/BE/BF (movzx/movsx)
        if (op2 == 0x1F || op2 == 0x10 || op2 == 0x11 || op2 == 0x28 || op2 == 0x29 ||
            (op2 >= 0x40 && op2 <= 0x4F) || op2 == 0xAF ||
            op2 == 0xB6 || op2 == 0xB7 || op2 == 0xBE || op2 == 0xBF ||
            op2 == 0x2E || op2 == 0x2F || op2 == 0x57 || op2 == 0x58 || op2 == 0x59) {
            decodeModRM(i, 0);
        } else if (op2 >= 0x80 && op2 <= 0x8F) {
            // jcc rel32
            info.isRel32Branch = true;
            info.dispOffset = (uint8_t)i;
            i += 4;
        } else if (op2 == 0x38 || op2 == 0x3A) {
            i++; // 3-byte opcode
            decodeModRM(i, (op2 == 0x3A) ? 1 : 0);
        } else {
            // fallback: assume ModRM with 0 imm
            decodeModRM(i, 0);
        }
    } else if ((op >= 0x50 && op <= 0x5F) || op == 0x90 || op == 0xC3 || op == 0xCC) {
        // push/pop reg, nop, ret, int3
    } else if ((op >= 0x00 && op <= 0x3B && (op & 7) < 4) ||
               op == 0x63 || op == 0x84 || op == 0x85 ||
               (op >= 0x88 && op <= 0x8E)) {
        decodeModRM(i, 0);
    } else if (op == 0x80 || op == 0x83 || op == 0xC0 || op == 0xC1 || op == 0xC6) {
        decodeModRM(i, 1);
    } else if (op == 0x81 || op == 0xC7) {
        decodeModRM(i, pfx66 ? 2 : 4);
    } else if (op == 0x69) {
        decodeModRM(i, pfx66 ? 2 : 4);
    } else if (op == 0x6B) {
        decodeModRM(i, 1);
    } else if (op == 0xF6) {
        uint8_t reg = (p[i] >> 3) & 7;
        decodeModRM(i, (reg == 0 || reg == 1) ? 1 : 0);
    } else if (op == 0xF7) {
        uint8_t reg = (p[i] >> 3) & 7;
        decodeModRM(i, (reg == 0 || reg == 1) ? (pfx66 ? 2 : 4) : 0);
    } else if (op == 0xFF) {
        decodeModRM(i, 0);
    } else if (op >= 0xB0 && op <= 0xB7) {
        i += 1;
    } else if (op >= 0xB8 && op <= 0xBF) {
        i += rexW ? 8 : (pfx66 ? 2 : 4);
    } else if (op == 0x68) {
        i += pfx66 ? 2 : 4;
    } else if (op == 0x6A || op == 0xEB || (op >= 0x70 && op <= 0x7F)) {
        i += 1;
    } else if (op == 0xE8 || op == 0xE9) {
        info.isRel32Branch = true;
        info.dispOffset = (uint8_t)i;
        i += 4;
    } else if ((op & 7) == 4 && op < 0x40) {
        i += 1;
    } else if ((op & 7) == 5 && op < 0x40) {
        i += pfx66 ? 2 : 4;
    } else if (op == 0xA8) {
        i += 1;
    } else if (op == 0xA9) {
        i += pfx66 ? 2 : 4;
    } else {
        return info; // len=0 signals unknown opcode
    }

    info.len = (uint8_t)i;
    return info;
}

inline uint8_t* AllocNear(void* target) {
    uintptr_t base = (uintptr_t)target;
    const uintptr_t gran = 0x10000;
    uintptr_t start = (base > 0x70000000ULL) ? ((base - 0x70000000ULL) & ~(gran - 1)) : gran;
    uintptr_t end = base + 0x70000000ULL;

    // Search forward from target first, then backward
    for (uintptr_t off = gran; off < 0x70000000ULL; off += gran) {
        for (int dir = 0; dir < 2; dir++) {
            uintptr_t cand = (dir == 0) ? ((base + off) & ~(gran - 1)) : ((base - off) & ~(gran - 1));
            if (cand < start || cand > end) continue;
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery((void*)cand, &mbi, sizeof(mbi)) && mbi.State == MEM_FREE) {
                void* mem = VirtualAlloc((void*)cand, 0x1000, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
                if (mem) return (uint8_t*)mem;
            }
        }
    }
    return nullptr;
}

inline uint8_t* g_page = nullptr;
inline size_t g_pageUsed = 0;

inline uint8_t* AllocStubSlot(void* target, size_t size) {
    auto inRange = [&](uint8_t* p) {
        int64_t diff = (int64_t)((uintptr_t)p - (uintptr_t)target);
        return diff > -0x78000000LL && diff < 0x78000000LL;
    };
    if (!g_page || g_pageUsed + size > 0x1000 || !inRange(g_page + g_pageUsed)) {
        g_page = AllocNear(target);
        g_pageUsed = 0;
        if (!g_page) return nullptr;
    }
    uint8_t* res = g_page + g_pageUsed;
    g_pageUsed = (g_pageUsed + size + 15) & ~size_t(15);
    return res;
}

inline void WriteAbsJmp(uint8_t* dst, void* target) {
    dst[0] = 0xFF;
    dst[1] = 0x25;
    uint32_t zero = 0;
    memcpy(dst + 2, &zero, 4);
    uint64_t addr = (uint64_t)target;
    memcpy(dst + 6, &addr, 8);
}

inline bool Install(void* target, void* detour, void** origOut, const char* name = "") {
    if (!target || !detour) return false;
    uint8_t* src = (uint8_t*)target;

    // Decode at least 5 bytes
    size_t stolen = 0;
    InsnInfo insns[8];
    int nInsns = 0;
    while (stolen < 5 && nInsns < 8) {
        InsnInfo ii = DecodeX64(src + stolen);
        if (ii.len == 0) {
            ModLog::Info("Hook::Install(%s): failed to decode opcode 0x%02X at +%zu", name, src[stolen], stolen);
            return false;
        }
        insns[nInsns++] = ii;
        stolen += ii.len;
    }
    if (stolen < 5) return false;

    // Allocate near slot: [0..15] relay to detour, [16..63] trampoline (stolen bytes + abs jmp back)
    uint8_t* slot = AllocStubSlot(target, 64);
    if (!slot) {
        ModLog::Info("Hook::Install(%s): AllocStubSlot failed", name);
        return false;
    }
    uint8_t* relay = slot;
    uint8_t* tramp = slot + 16;

    WriteAbsJmp(relay, detour);

    // Copy stolen instructions into trampoline, fixing any RIP-relative displacements
    size_t off = 0;
    for (int k = 0; k < nInsns; k++) {
        memcpy(tramp + off, src + off, insns[k].len);
        if (insns[k].hasRipRel || insns[k].isRel32Branch) {
            uint8_t dOff = insns[k].dispOffset;
            int32_t oldDisp = 0;
            memcpy(&oldDisp, src + off + dOff, 4);
            int64_t origTarget = (int64_t)(src + off + insns[k].len) + (int64_t)oldDisp;
            int64_t newDisp = origTarget - (int64_t)(tramp + off + insns[k].len);
            if (newDisp < INT32_MIN || newDisp > INT32_MAX) {
                ModLog::Info("Hook::Install(%s): RIP-rel out of range!", name);
                return false;
            }
            int32_t d32 = (int32_t)newDisp;
            memcpy(tramp + off + dOff, &d32, 4);
        }
        off += insns[k].len;
    }
    WriteAbsJmp(tramp + stolen, src + stolen);

    if (origOut) *origOut = tramp;

    // Patch target with 5-byte E9 rel32 to relay
    int64_t rel = (int64_t)relay - (int64_t)(src + 5);
    if (rel < INT32_MIN || rel > INT32_MAX) {
        ModLog::Info("Hook::Install(%s): relay out of 32-bit range!", name);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(src, stolen, PAGE_EXECUTE_READWRITE, &oldProt)) {
        ModLog::Info("Hook::Install(%s): VirtualProtect failed", name);
        return false;
    }
    src[0] = 0xE9;
    int32_t rel32 = (int32_t)rel;
    memcpy(src + 1, &rel32, 4);
    for (size_t k = 5; k < stolen; k++) src[k] = 0x90;
    VirtualProtect(src, stolen, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), src, stolen);

    ModLog::Info("Hook::Install(%s): target=%p relay=%p tramp=%p stolen=%zu", name, target, relay, tramp, stolen);
    return true;
}

}
