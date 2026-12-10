#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>

namespace Stfs {

struct FileEntry {
    std::string path;      // lowercase normalized forward-slash path
    std::string rawName;
    bool isDir = false;
    bool contiguous = false;
    uint32_t startBlock = 0;
    uint32_t numBlocks = 0;
    uint32_t fileSize = 0;
    int16_t pathIdx = -1;
};

class Package {
public:
    std::wstring filePath;
    uint32_t headerSize = 0;
    uint32_t tableStart = 0;
    uint32_t shift = 0; // 0 = female (1 hash block/table), 1 = male (2 hash blocks/table)
    uint32_t totalAllocBlocks = 0;
    std::vector<FileEntry> entries;

    static inline uint32_t ReadBE32(const uint8_t* p) {
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    }
    static inline int16_t ReadBE16S(const uint8_t* p) {
        return (int16_t)(((uint16_t)p[0] << 8) | p[1]);
    }
    static inline uint16_t ReadLE16(const uint8_t* p) {
        return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
    }
    static inline uint32_t ReadLE24(const uint8_t* p) {
        return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
    }
    static inline uint32_t ReadBE24(const uint8_t* p) {
        return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2];
    }

    uint64_t DataBlockToOffset(uint32_t blk) const {
        return DataBlockToOffsetEx(blk, shift, tableStart);
    }

    static uint64_t DataBlockToOffsetEx(uint32_t blk, uint32_t sh, uint32_t ts) {
        uint32_t l0 = ((blk + 0xAAu) / 0xAAu) << sh;
        uint32_t backing = blk + l0;
        if (blk >= 0xAAu) {
            uint32_t l1 = ((blk + 0x70E4u) / 0x70E4u) << sh;
            backing += l1;
            if (blk >= 0x70E4u) {
                backing += (1u << sh);
            }
        }
        return (uint64_t)ts + (uint64_t)backing * 0x1000ULL;
    }

    uint64_t HashTableL0Offset(uint32_t blk) const {
        // L0 hash table immediately precedes the first data block of its 0xAA group
        uint32_t groupFirst = (blk / 0xAAu) * 0xAAu;
        uint64_t dataOff = DataBlockToOffset(groupFirst);
        return dataOff - ((uint64_t)(1u << shift) * 0x1000ULL);
    }

    bool Open(const std::wstring& path) {
        filePath = path;
        entries.clear();

        FILE* f = _wfopen(path.c_str(), L"rb");
        if (!f) return false;

        _fseeki64(f, 0, SEEK_END);
        int64_t fileLen = _ftelli64(f);
        if (fileLen < 0xD000) { fclose(f); return false; }

        uint8_t hdr[0x3B0];
        _fseeki64(f, 0, SEEK_SET);
        if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return false; }

        if (memcmp(hdr, "CON ", 4) != 0 && memcmp(hdr, "LIVE", 4) != 0 && memcmp(hdr, "PIRS", 4) != 0) {
            fclose(f);
            return false;
        }

        headerSize = ReadBE32(hdr + 0x340);
        const uint8_t* vd = hdr + 0x379;
        uint8_t blockSep = vd[2];
        uint16_t ftCount = ReadLE16(vd + 3);
        uint32_t ftStart = ReadLE24(vd + 5);
        totalAllocBlocks = ReadBE32(vd + 28);

        if (ftCount == 0 || ftCount > 4096) { fclose(f); return false; }

        uint32_t roundedHdr = (headerSize + 0xFFFu) & ~0xFFFu;
        uint32_t guessShift = (blockSep & 1) ? 0 : 1;
        uint32_t guessTs = (roundedHdr == 0xB000 || roundedHdr == 0xA000 || roundedHdr == 0xC000) ? roundedHdr : 0xA000;

        auto looksLikeFileTable = [&](uint32_t sh, uint32_t ts) -> bool {
            uint64_t off = DataBlockToOffsetEx(ftStart, sh, ts);
            if ((int64_t)(off + 0x40) > fileLen) return false;
            uint8_t e[0x40];
            _fseeki64(f, (int64_t)off, SEEK_SET);
            if (fread(e, 1, 0x40, f) != 0x40) return false;
            uint8_t nlen = e[0x28] & 0x3F;
            if (nlen == 0 || nlen > 40) return false;
            for (uint8_t i = 0; i < nlen; i++) {
                if (e[i] < 0x20 || e[i] > 0x7E) return false;
            }
            return true;
        };

        bool ok = looksLikeFileTable(guessShift, guessTs);
        if (ok) {
            shift = guessShift;
            tableStart = guessTs;
        } else {
            uint32_t candsTs[3] = { 0xB000, 0xA000, 0xC000 };
            for (uint32_t ts : candsTs) {
                for (uint32_t sh = 0; sh <= 1; sh++) {
                    if (looksLikeFileTable(sh, ts)) {
                        shift = sh;
                        tableStart = ts;
                        ok = true;
                        break;
                    }
                }
                if (ok) break;
            }
        }
        if (!ok) { fclose(f); return false; }

        // Read file table blocks (follow hash chain if multi-block)
        std::vector<uint8_t> ftData;
        ftData.reserve((size_t)ftCount * 0x1000);
        uint32_t curBlk = ftStart;
        for (uint16_t b = 0; b < ftCount && curBlk != 0xFFFFFFu; b++) {
            uint64_t off = DataBlockToOffset(curBlk);
            if ((int64_t)(off + 0x1000) > fileLen) break;
            size_t oldSz = ftData.size();
            ftData.resize(oldSz + 0x1000);
            _fseeki64(f, (int64_t)off, SEEK_SET);
            if (fread(ftData.data() + oldSz, 1, 0x1000, f) != 0x1000) break;
            if (b + 1 < ftCount) {
                uint32_t nxt = GetNextBlock(f, curBlk);
                curBlk = (nxt != 0xFFFFFFu && nxt < 0xF00000u) ? nxt : (curBlk + 1);
            }
        }
        fclose(f);

        for (size_t off = 0; off + 0x40 <= ftData.size(); off += 0x40) {
            const uint8_t* e = ftData.data() + off;
            if (e[0] == 0) break;
            uint8_t flags = e[0x28];
            uint8_t nlen = flags & 0x3F;
            if (nlen == 0 || nlen > 40) break;
            FileEntry fe{};
            fe.rawName.assign((const char*)e, nlen);
            fe.isDir = (flags & 0x80) != 0;
            fe.contiguous = (flags & 0x40) != 0;
            fe.numBlocks = ReadLE24(e + 0x29);
            fe.startBlock = ReadLE24(e + 0x2F);
            fe.pathIdx = ReadBE16S(e + 0x32);
            fe.fileSize = ReadBE32(e + 0x34);
            entries.push_back(std::move(fe));
        }

        // Resolve full normalized lowercase paths
        for (size_t i = 0; i < entries.size(); i++) {
            std::vector<std::string> parts;
            int cur = (int)i;
            int guard = 0;
            while (cur >= 0 && cur < (int)entries.size() && guard++ < 32) {
                parts.push_back(entries[cur].rawName);
                cur = entries[cur].pathIdx;
            }
            std::reverse(parts.begin(), parts.end());
            std::string full;
            for (size_t k = 0; k < parts.size(); k++) {
                if (k) full.push_back('/');
                full += parts[k];
            }
            for (char& c : full) c = (char)std::tolower((unsigned char)c);
            entries[i].path = std::move(full);
        }
        return !entries.empty();
    }

    uint32_t GetNextBlock(FILE* f, uint32_t blk) const {
        uint64_t tblOff = HashTableL0Offset(blk);
        uint32_t inTbl = blk % 0xAAu;
        uint8_t entry[24];
        _fseeki64(f, (int64_t)(tblOff + (uint64_t)inTbl * 24ULL), SEEK_SET);
        if (fread(entry, 1, 24, f) != 24) return 0xFFFFFFu;
        return ReadBE24(entry + 21);
    }

    const FileEntry* FindFile(const std::string& pathLower) const {
        for (const auto& e : entries) {
            if (!e.isDir && e.path == pathLower) return &e;
        }
        return nullptr;
    }

    const FileEntry* FindBySuffix(const std::string& suffixLower) const {
        for (const auto& e : entries) {
            if (!e.isDir && e.path.size() >= suffixLower.size() &&
                e.path.compare(e.path.size() - suffixLower.size(), suffixLower.size(), suffixLower) == 0) {
                return &e;
            }
        }
        return nullptr;
    }

    bool ReadFile(const FileEntry& fe, std::vector<uint8_t>& out, size_t maxBytes = 0) const {
        out.clear();
        if (fe.isDir || fe.fileSize == 0) return false;
        size_t want = (maxBytes > 0 && maxBytes < fe.fileSize) ? maxBytes : fe.fileSize;
        FILE* f = _wfopen(filePath.c_str(), L"rb");
        if (!f) return false;

        out.resize(want);
        size_t done = 0;
        uint32_t curBlk = fe.startBlock;
        uint32_t blkCount = 0;
        while (done < want && curBlk != 0xFFFFFFu && blkCount <= fe.numBlocks + 1) {
            uint64_t off = DataBlockToOffset(curBlk);
            size_t chunk = (want - done > 0x1000) ? 0x1000 : (want - done);
            _fseeki64(f, (int64_t)off, SEEK_SET);
            size_t rd = fread(out.data() + done, 1, chunk, f);
            if (rd == 0) break;
            done += rd;
            blkCount++;
            if (done < want) {
                if (fe.contiguous) curBlk++;
                else curBlk = GetNextBlock(f, curBlk);
            }
        }
        fclose(f);
        out.resize(done);
        return done == want;
    }

    // Read a range [offset, offset+len) of a file without reading the entire file into RAM
    bool ReadFileRange(const FileEntry& fe, size_t offset, size_t len, std::vector<uint8_t>& out) const {
        out.clear();
        if (fe.isDir || offset >= fe.fileSize || len == 0) return false;
        if (offset + len > fe.fileSize) len = fe.fileSize - offset;

        FILE* f = _wfopen(filePath.c_str(), L"rb");
        if (!f) return false;

        uint32_t skipBlocks = (uint32_t)(offset / 0x1000);
        size_t inBlkOff = offset % 0x1000;
        uint32_t curBlk = fe.startBlock;
        if (fe.contiguous) {
            curBlk += skipBlocks;
        } else {
            for (uint32_t i = 0; i < skipBlocks && curBlk != 0xFFFFFFu; i++) {
                curBlk = GetNextBlock(f, curBlk);
            }
        }

        out.resize(len);
        size_t done = 0;
        while (done < len && curBlk != 0xFFFFFFu) {
            uint64_t off = DataBlockToOffset(curBlk) + inBlkOff;
            size_t avail = 0x1000 - inBlkOff;
            size_t chunk = (len - done > avail) ? avail : (len - done);
            _fseeki64(f, (int64_t)off, SEEK_SET);
            size_t rd = fread(out.data() + done, 1, chunk, f);
            if (rd == 0) break;
            done += rd;
            inBlkOff = 0;
            if (done < len) {
                if (fe.contiguous) curBlk++;
                else curBlk = GetNextBlock(f, curBlk);
            }
        }
        fclose(f);
        out.resize(done);
        return done == len;
    }
};

}
