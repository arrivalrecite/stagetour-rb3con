#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <cstdint>
#include <cstring>
#include <vector>
#include "stfs.hpp"

namespace Mogg {

// Well-known public Rock Band 1/2/3 MOGG 0x0B AES-128-CTR key
static constexpr uint8_t RB3_MOGG_KEY[16] = {
    0x37, 0xB2, 0xE2, 0xB9, 0x1C, 0x74, 0xFA, 0x9E,
    0x38, 0x81, 0x08, 0xEA, 0x36, 0x23, 0xDB, 0x04
};

inline uint32_t ReadLE32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t ReadLE64(const uint8_t* p) {
    return (uint64_t)ReadLE32(p) | ((uint64_t)ReadLE32(p + 4) << 32);
}

inline void IncCounterLE128(uint8_t ctr[16], uint64_t add) {
    uint64_t lo = ReadLE64(ctr);
    uint64_t hi = ReadLE64(ctr + 8);
    uint64_t newLo = lo + add;
    if (newLo < lo) hi++;
    memcpy(ctr, &newLo, 8);
    memcpy(ctr + 8, &hi, 8);
}

inline bool DecryptCtrSlice(const uint8_t key[16], const uint8_t iv[16], uint64_t byteOffset,
                            const uint8_t* in, size_t len, uint8_t* out) {
    BCRYPT_ALG_HANDLE hAlg = nullptr;
    BCRYPT_KEY_HANDLE hKey = nullptr;
    if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) != 0) return false;
    BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB, sizeof(BCRYPT_CHAIN_MODE_ECB), 0);
    if (BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0, (PUCHAR)key, 16, 0) != 0) {
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return false;
    }

    uint64_t startBlock = byteOffset / 16;
    size_t skip = (size_t)(byteOffset % 16);
    uint8_t ctr[16];
    memcpy(ctr, iv, 16);
    IncCounterLE128(ctr, startBlock);

    // Process in chunks of 4096 bytes (256 AES blocks) for high throughput
    constexpr size_t CHUNK_BLOCKS = 256;
    uint8_t ctrBuf[CHUNK_BLOCKS * 16];
    uint8_t ksBuf[CHUNK_BLOCKS * 16];

    size_t done = 0;
    while (done < len) {
        size_t need = len - done + skip;
        size_t blocks = (need + 15) / 16;
        if (blocks > CHUNK_BLOCKS) blocks = CHUNK_BLOCKS;

        for (size_t b = 0; b < blocks; b++) {
            memcpy(ctrBuf + b * 16, ctr, 16);
            IncCounterLE128(ctr, 1);
        }
        ULONG outLen = 0;
        if (BCryptEncrypt(hKey, ctrBuf, (ULONG)(blocks * 16), nullptr, nullptr, 0,
                          ksBuf, (ULONG)(blocks * 16), &outLen, 0) != 0) {
            BCryptDestroyKey(hKey);
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return false;
        }
        size_t avail = blocks * 16 - skip;
        size_t take = (len - done < avail) ? (len - done) : avail;
        for (size_t i = 0; i < take; i++) {
            out[done + i] = in[done + i] ^ ksBuf[skip + i];
        }
        done += take;
        skip = 0;
    }

    BCryptDestroyKey(hKey);
    BCryptCloseAlgorithmProvider(hAlg, 0);
    return true;
}

// Extract decrypted Ogg Vorbis bytes from a MOGG file inside an STFS package
inline bool ExtractOggFromCon(const Stfs::Package& pkg, const Stfs::FileEntry& fe, std::vector<uint8_t>& oggOut, uint32_t* outVer = nullptr) {
    oggOut.clear();
    if (outVer) *outVer = 0;
    std::vector<uint8_t> raw;
    if (!pkg.ReadFile(fe, raw) || raw.size() < 24) return false;

    uint32_t ver = ReadLE32(raw.data());
    if (outVer) *outVer = ver;
    uint32_t oggOff = ReadLE32(raw.data() + 4);
    if (oggOff >= raw.size()) return false;

    if (ver == 0x0A) {
        oggOut.assign(raw.begin() + oggOff, raw.end());
        return oggOut.size() >= 4 && memcmp(oggOut.data(), "OggS", 4) == 0;
    }
    if (ver == 0x0B) {
        // Seek table: ver(4) + oggOff(4) + stVer(4) + stRate(4) + stCount(4) + stCount*8 + 16-byte IV
        if (oggOff < 36) return false;
        uint8_t iv[16];
        memcpy(iv, raw.data() + (oggOff - 16), 16);
        size_t encLen = raw.size() - oggOff;
        oggOut.resize(encLen);
        if (!DecryptCtrSlice(RB3_MOGG_KEY, iv, 0, raw.data() + oggOff, encLen, oggOut.data())) {
            oggOut.clear();
            return false;
        }
        if (oggOut.size() >= 4 && memcmp(oggOut.data(), "OggS", 4) == 0) return true;
        // Alternate 0x0B layout where IV is at oggOff and ciphertext at oggOff+16
        if (raw.size() > oggOff + 20) {
            memcpy(iv, raw.data() + oggOff, 16);
            encLen = raw.size() - (oggOff + 16);
            oggOut.resize(encLen);
            if (DecryptCtrSlice(RB3_MOGG_KEY, iv, 0, raw.data() + oggOff + 16, encLen, oggOut.data()) &&
                memcmp(oggOut.data(), "OggS", 4) == 0) {
                return true;
            }
        }
        oggOut.clear();
        return false;
    }
    return false;
}

// Ultra-fast (<1ms) Ogg Vorbis duration + channel count reader from STFS MOGG without decoding the whole file!
inline bool ProbeMoggInfo(const Stfs::Package& pkg, const Stfs::FileEntry& fe,
                          int64_t& durationMsOut, int& channelsOut, int& sampleRateOut) {
    durationMsOut = 0; channelsOut = 0; sampleRateOut = 0;
    std::vector<uint8_t> head;
    if (!pkg.ReadFileRange(fe, 0, 8192, head) || head.size() < 64) return false;

    uint32_t ver = ReadLE32(head.data());
    uint32_t oggOff = ReadLE32(head.data() + 4);
    if (oggOff >= fe.fileSize) return false;

    std::vector<uint8_t> oggHead;
    std::vector<uint8_t> oggTail;
    size_t tailSize = 65536;
    size_t oggDataStart = oggOff;
    uint8_t iv[16]{};
    bool encrypted = false;

    if (ver == 0x0A) {
        if (!pkg.ReadFileRange(fe, oggDataStart, 512, oggHead)) return false;
    } else if (ver == 0x0B) {
        encrypted = true;
        std::vector<uint8_t> ivBuf;
        if (oggOff >= 16 && pkg.ReadFileRange(fe, oggOff - 16, 16, ivBuf) && ivBuf.size() == 16) {
            memcpy(iv, ivBuf.data(), 16);
            std::vector<uint8_t> enc;
            if (pkg.ReadFileRange(fe, oggOff, 512, enc) && enc.size() >= 64) {
                oggHead.resize(enc.size());
                DecryptCtrSlice(RB3_MOGG_KEY, iv, 0, enc.data(), enc.size(), oggHead.data());
                if (memcmp(oggHead.data(), "OggS", 4) != 0) {
                    // Try IV at oggOff
                    oggDataStart = oggOff + 16;
                    if (pkg.ReadFileRange(fe, oggOff, 16, ivBuf) && ivBuf.size() == 16 &&
                        pkg.ReadFileRange(fe, oggDataStart, 512, enc) && enc.size() >= 64) {
                        memcpy(iv, ivBuf.data(), 16);
                        oggHead.resize(enc.size());
                        DecryptCtrSlice(RB3_MOGG_KEY, iv, 0, enc.data(), enc.size(), oggHead.data());
                    }
                }
            }
        }
    } else {
        return false;
    }

    if (oggHead.size() < 64 || memcmp(oggHead.data(), "OggS", 4) != 0) return false;

    // Locate "\x01vorbis" identification header
    for (size_t i = 0; i + 16 < oggHead.size(); i++) {
        if (oggHead[i] == 0x01 && memcmp(oggHead.data() + i + 1, "vorbis", 6) == 0) {
            channelsOut = oggHead[i + 11];
            sampleRateOut = (int)ReadLE32(oggHead.data() + i + 12);
            break;
        }
    }
    if (sampleRateOut <= 0) return false;

    size_t oggTotal = fe.fileSize - oggDataStart;
    if (tailSize > oggTotal) tailSize = oggTotal;
    size_t tailOggOff = oggTotal - tailSize;
    std::vector<uint8_t> rawTail;
    if (!pkg.ReadFileRange(fe, oggDataStart + tailOggOff, tailSize, rawTail) || rawTail.size() < 27) return false;

    if (encrypted) {
        oggTail.resize(rawTail.size());
        DecryptCtrSlice(RB3_MOGG_KEY, iv, tailOggOff, rawTail.data(), rawTail.size(), oggTail.data());
    } else {
        oggTail = std::move(rawTail);
    }

    // Scan backwards for last valid OggS page with non-negative granule position
    for (size_t i = oggTail.size() - 27; ; i--) {
        if (memcmp(oggTail.data() + i, "OggS", 4) == 0 && oggTail[i + 4] == 0) {
            int64_t gran = (int64_t)ReadLE64(oggTail.data() + i + 6);
            if (gran > 0) {
                durationMsOut = (gran * 1000LL) / sampleRateOut;
                return true;
            }
        }
        if (i == 0) break;
    }
    return false;
}

}
