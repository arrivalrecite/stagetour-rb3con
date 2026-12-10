#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <atomic>
#include <sstream>
#include <iomanip>
#include <algorithm>

#include "log.hpp"
#include "hook.hpp"
#include "il2cpp.hpp"
#include "stfs.hpp"
#include "dta.hpp"
#include "art.hpp"
#include "mogg.hpp"
#include "midi_compiler.hpp"
#include "audio.hpp"

// ============================================================================
// Custom RB3 CON Song Registry
// ============================================================================

struct CustomSong {
    std::string id;                // e.g. "rb3con_entersandman"
    std::wstring conPath;
    Dta::SongMeta meta;
    MidiCompiler::CompileSummary summary;
    int64_t durationMs = 0;
    uint64_t conFileSize = 0;
    bool hasArt = false;

    // Cached compiled SongFile ("STSG") bytes
    std::mutex cacheMtx;
    std::vector<uint8_t> cachedSongFile;
    std::vector<uint8_t> cachedArtPng;
    bool artProbed = false;
};

static std::wstring g_gameDir;
static HMODULE g_hGA = nullptr;
static std::atomic<bool> g_hooksInstalled{false};
static DWORD g_mainThreadId = 0;

static std::mutex g_regMtx;
static std::vector<std::shared_ptr<CustomSong>> g_customSongs;
static std::unordered_map<std::string, std::shared_ptr<CustomSong>> g_customById;
static std::unordered_map<std::string, Il2CppObject*> g_customNodes;
static std::unordered_set<void*> g_customDatBuffers;
static std::mutex g_datBufMtx;

// IL2CPP classes & field offsets resolved dynamically
static Il2CppClass* g_clsSongNode = nullptr;
static Il2CppClass* g_clsTexture2D = nullptr;
static size_t g_offNodeId = 0x70;
static size_t g_offNodeArt = 0x68;
static void (*g_tex2dCtor4)(Il2CppObject* self, int32_t w, int32_t h, int32_t texFormat, bool mipChain, const MethodInfo* mi) = nullptr;
static void (*g_texLoadRaw)(Il2CppObject* self, const void* data, int32_t size, const MethodInfo* mi) = nullptr;
static void (*g_texApply)(Il2CppObject* self, bool updateMipmaps, bool makeNoLongerReadable, const MethodInfo* mi) = nullptr;
static uint8_t* (*g_loadNativeImage)(const void* data, int32_t length, int32_t* width, int32_t* height, int32_t* components) = nullptr;
static void (*g_freeNativeImage)(void* image) = nullptr;
static bool (*g_isMainThread)() = nullptr;
static bool (*g_isCancelRequested)(void** pToken, const MethodInfo* mi) = nullptr;

// ============================================================================
// JSON Helpers & Manifest Generation
// ============================================================================

static std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back((char)c);
                }
        }
    }
    return out;
}

static std::string Base64Hash16(const std::string& seed) {
    uint64_t h1 = 14695981039346656037ULL;
    uint64_t h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
    for (unsigned char c : seed) {
        h1 ^= c; h1 *= 1099511628211ULL;
        h2 ^= (uint64_t)c + 0x517CC1B727220A95ULL; h2 *= 14695981039346656037ULL;
    }
    uint8_t raw[16];
    memcpy(raw, &h1, 8);
    memcpy(raw + 8, &h2, 8);
    static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (int i = 0; i < 16; i += 3) {
        uint32_t v = ((uint32_t)raw[i] << 16)
                   | ((i + 1 < 16) ? ((uint32_t)raw[i + 1] << 8) : 0)
                   | ((i + 2 < 16) ? (uint32_t)raw[i + 2] : 0);
        out.push_back(b64[(v >> 18) & 63]);
        out.push_back(b64[(v >> 12) & 63]);
        out.push_back((i + 1 < 16) ? b64[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < 16) ? b64[v & 63] : '=');
    }
    return out;
}

static std::string MapStageTourGenre(const std::string& g) {
    std::string l = g;
    for (char& c : l) c = (char)std::tolower((unsigned char)c);
    if (l.find("metal") != std::string::npos) {
        if (l.find("nu") != std::string::npos) return "Nu Metal";
        return "Metal";
    }
    if (l.find("punk") != std::string::npos) return "Punk";
    if (l.find("alt") != std::string::npos) return "Alt";
    if (l.find("indie") != std::string::npos) return "Indie";
    if (l.find("prog") != std::string::npos) return "Prog";
    if (l.find("grunge") != std::string::npos) return "Grunge";
    if (l.find("emo") != std::string::npos) return "Emo";
    if (l.find("blues") != std::string::npos) return "Blues";
    if (l.find("jazz") != std::string::npos) return "Jazz";
    if (l.find("funk") != std::string::npos || l.find("soul") != std::string::npos) return "Funk";
    if (l.find("hip") != std::string::npos || l.find("rap") != std::string::npos) return "Hip Hop";
    if (l.find("ska") != std::string::npos || l.find("reggae") != std::string::npos) return "Ska";
    if (l.find("glam") != std::string::npos) return "Glam";
    if (l.find("new wave") != std::string::npos) return "New Wave";
    if (l.find("pop") != std::string::npos) return "Pop";
    return "Rock";
}

static float RankToRating(int rank) {
    if (rank <= 0) return 2.0f;
    float r = 0.5f + 4.5f * ((float)rank / 450.0f);
    if (r < 0.5f) r = 0.5f;
    if (r > 5.0f) r = 5.0f;
    return r;
}

static std::string BuildGuitarRadarJson(const bool hasDiff[4], float expertRating) {
    static const char* names[4] = { "Easy", "Medium", "Hard", "Expert" };
    static const float scale[4] = { 0.45f, 0.65f, 0.85f, 1.0f };
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2) << "{";
    bool first = true;
    for (int d = 3; d >= 0; d--) {
        if (!hasDiff[d]) continue;
        if (!first) ss << ",";
        first = false;
        float r = std::max(0.5f, expertRating * scale[d]);
        ss << "\"" << names[d] << "\":{"
           << "\"Rating\":" << r << ","
           << "\"Density\":" << r << ","
           << "\"Peak\":" << r << ","
           << "\"Strumming\":" << r << ","
           << "\"Tapping\":" << (r * 0.5f) << ","
           << "\"Chording\":" << (r * 0.7f) << "}";
    }
    ss << "}";
    return ss.str();
}

static std::string BuildDrumsRadarJson(const bool hasDiff[4], float expertRating) {
    static const char* names[4] = { "Easy", "Medium", "Hard", "Expert" };
    static const float scale[4] = { 0.45f, 0.65f, 0.85f, 1.0f };
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2) << "{";
    bool first = true;
    for (int d = 3; d >= 0; d--) {
        if (!hasDiff[d]) continue;
        if (!first) ss << ",";
        first = false;
        float r = std::max(0.5f, expertRating * scale[d]);
        ss << "\"" << names[d] << "\":{"
           << "\"Rating\":" << r << ","
           << "\"Density\":" << r << ","
           << "\"Peak\":" << r << ","
           << "\"Beat\":" << r << ","
           << "\"Fills\":" << (r * 0.6f) << ","
           << "\"Kicks\":" << (r * 0.8f) << "}";
    }
    ss << "}";
    return ss.str();
}

static std::string BuildPadRadarJson(const bool hasDiff[4], float expertRating) {
    static const char* names[4] = { "Easy", "Medium", "Hard", "Expert" };
    static const float scale[4] = { 0.45f, 0.65f, 0.85f, 1.0f };
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2) << "{";
    bool first = true;
    for (int d = 3; d >= 0; d--) {
        if (!hasDiff[d]) continue;
        if (!first) ss << ",";
        first = false;
        float r = std::max(0.5f, expertRating * scale[d]);
        ss << "\"" << names[d] << "\":{"
           << "\"Rating\":" << r << ","
           << "\"Density\":" << r << ","
           << "\"Peak\":" << r << ","
           << "\"Sustains\":" << (r * 0.7f) << ","
           << "\"Chords\":" << (r * 0.7f) << ","
           << "\"Rhythms\":" << r << "}";
    }
    ss << "}";
    return ss.str();
}

static std::string BuildCustomSongJson(const CustomSong& s) {
    std::ostringstream ss;
    ss << std::fixed << std::setprecision(2);

    std::string stGenre = MapStageTourGenre(s.meta.genre);
    const char* genderStr = (s.meta.vocalGender == 1) ? "Male" : (s.meta.vocalGender == 2 ? "Female" : "None");
    int64_t prevStart = s.meta.previewStartMs > 0 ? s.meta.previewStartMs : 30000;
    int64_t prevEnd = s.meta.previewEndMs > prevStart ? s.meta.previewEndMs : (prevStart + 25000);
    if (prevStart >= s.durationMs) prevStart = 0;
    if (prevEnd > s.durationMs) prevEnd = s.durationMs;

    ss << "\"" << JsonEscape(s.id) << "\":{";
    ss << "\"Song\":{"
       << "\"Name\":\"" << JsonEscape(s.meta.name) << "\","
       << "\"Artist\":\"" << JsonEscape(s.meta.artist) << "\","
       << "\"Album\":\"" << JsonEscape(s.meta.album.empty() ? "RB3 Custom" : s.meta.album) << "\","
       << "\"Genre\":\"" << JsonEscape(stGenre) << "\","
       << "\"Year\":" << s.meta.year << ","
       << "\"AlbumTrack\":" << (s.meta.albumTrack > 0 ? s.meta.albumTrack : 1) << ","
       << "\"SongLength\":" << s.durationMs << ","
       << "\"BPM\":" << s.summary.avgBpm << ","
       << "\"Cover\":" << (s.meta.master ? "false" : "true") << ","
       << "\"VocalGender\":\"" << genderStr << "\""
       << "},";

    ss << "\"Chart\":{"
       << "\"Author\":\"" << JsonEscape(s.meta.author.empty() ? "RB3 Custom" : s.meta.author) << "\","
       << "\"PreviewStart\":" << prevStart << ","
       << "\"PreviewEnd\":" << prevEnd << ","
       << "\"AudioStart\":0,"
       << "\"FileSize\":" << s.conFileSize << ","
       << "\"ChartHash\":\"" << Base64Hash16(s.id + ":chart") << "\","
       << "\"AudioHash\":\"" << Base64Hash16(s.id + ":audio") << "\""
       << "},";

    ss << "\"Difficulty\":{"
       << "\"Band\":" << RankToRating(s.meta.rankBand);

    bool anyGtr = s.summary.hasGuitar[0] || s.summary.hasGuitar[1] || s.summary.hasGuitar[2] || s.summary.hasGuitar[3];
    bool anyBass = s.summary.hasBass[0] || s.summary.hasBass[1] || s.summary.hasBass[2] || s.summary.hasBass[3];
    bool anyDrums = s.summary.hasDrums[0] || s.summary.hasDrums[1] || s.summary.hasDrums[2] || s.summary.hasDrums[3];
    bool anyPad4 = s.summary.hasPad4[0] || s.summary.hasPad4[1] || s.summary.hasPad4[2] || s.summary.hasPad4[3];
    bool anyPad5 = s.summary.hasPad5[0] || s.summary.hasPad5[1] || s.summary.hasPad5[2] || s.summary.hasPad5[3];

    if (anyGtr) {
        ss << ",\"LeadGuitar\":" << BuildGuitarRadarJson(s.summary.hasGuitar, RankToRating(s.meta.rankGuitar));
    }
    if (anyBass) {
        ss << ",\"RhythmGuitar\":" << BuildGuitarRadarJson(s.summary.hasBass, RankToRating(s.meta.rankBass));
    }
    if (anyDrums) {
        std::string dr = BuildDrumsRadarJson(s.summary.hasDrums, RankToRating(s.meta.rankDrum));
        ss << ",\"Drums\":" << dr << ",\"ProDrums\":" << dr;
    }
    if (s.summary.hasVocals) {
        float vr = RankToRating(s.meta.rankVocals);
        ss << ",\"Vocals\":{\"Rating\":" << vr << ",\"Density\":" << vr
           << ",\"Peak\":" << vr << ",\"Pitch\":" << vr
           << ",\"Breath\":" << vr << ",\"Talkie\":" << (vr * 0.5f) << "}";
    }
    if (anyPad4) {
        ss << ",\"FourLanePad\":" << BuildPadRadarJson(s.summary.hasPad4, RankToRating(s.meta.rankGuitar));
    } else {
        ss << ",\"FourLanePad\":{}";
    }
    if (anyPad5) {
        ss << ",\"FiveLanePad\":" << BuildPadRadarJson(s.summary.hasPad5, RankToRating(s.meta.rankGuitar));
    } else {
        ss << ",\"FiveLanePad\":{}";
    }
    ss << "},\"Credits\":{}}";
    return ss.str();
}

// ============================================================================
// Recursive Customs Directory Scanner
// ============================================================================

static std::string SanitizeId(const std::string& raw) {
    std::string out = "rb3con_";
    for (unsigned char c : raw) {
        if (std::isalnum(c)) out.push_back((char)std::tolower(c));
        else if (c == '_' || c == '-') out.push_back('_');
    }
    return out;
}

static void ScanConFile(const std::wstring& path, uint64_t fileSize) {
    Stfs::Package pkg;
    if (!pkg.Open(path)) return;

    const Stfs::FileEntry* dtaFe = pkg.FindFile("songs/songs.dta");
    if (!dtaFe) dtaFe = pkg.FindBySuffix("songs.dta");
    if (!dtaFe) return;

    std::vector<uint8_t> dtaBytes;
    if (!pkg.ReadFile(*dtaFe, dtaBytes)) return;

    auto metas = Dta::ParseSongsDta((const char*)dtaBytes.data(), dtaBytes.size());
    for (auto& meta : metas) {
        const Stfs::FileEntry* midFe = pkg.FindFile(meta.midiPath);
        if (!midFe) midFe = pkg.FindBySuffix(".mid");
        const Stfs::FileEntry* moggFe = pkg.FindFile(meta.moggPath);
        if (!moggFe) moggFe = pkg.FindBySuffix(".mogg");
        if (!midFe || !moggFe) continue;

        // Fast probe MOGG duration (<1ms)
        int64_t moggMs = 0;
        int moggCh = 0, moggSr = 0;
        Mogg::ProbeMoggInfo(pkg, *moggFe, moggMs, moggCh, moggSr);

        // Read MIDI (~100KB) and compile to check tracks & cache SongFile
        std::vector<uint8_t> midBytes;
        if (!pkg.ReadFile(*midFe, midBytes)) continue;

        // Check album art
        std::vector<uint8_t> artPng;
        const Stfs::FileEntry* artFe = meta.artPath.empty() ? nullptr : pkg.FindFile(meta.artPath);
        if (!artFe && metas.size() == 1) artFe = pkg.FindBySuffix("_keep.png_xbox");
        if (!artFe && metas.size() == 1) artFe = pkg.FindBySuffix(".png_xbox");
        if (!artFe && metas.size() == 1) artFe = pkg.FindBySuffix(".png");
        if (!artFe && metas.size() == 1) artFe = pkg.FindBySuffix(".jpg");
        if (artFe) {
            std::vector<uint8_t> artRaw;
            if (pkg.ReadFile(*artFe, artRaw)) {
                Art::DecodePngXboxToPng(artRaw, artPng);
            }
        }

        int64_t durMs = meta.songLengthMs;
        if (moggMs > 0) durMs = moggMs;

        auto song = std::make_shared<CustomSong>();
        std::string baseId = SanitizeId(meta.shortName);
        std::string id = baseId;
        int suffix = 2;
        while (g_customById.count(id)) {
            id = baseId + "_" + std::to_string(suffix++);
        }
        song->id = id;
        song->conPath = path;
        song->meta = meta;
        song->conFileSize = fileSize;
        song->hasArt = !artPng.empty();
        song->cachedArtPng = artPng;
        song->artProbed = true;

        std::vector<uint8_t> songFile;
        MidiCompiler::CompileSummary sum{};
        // Album art is loaded directly onto SongNode.AlbumArt from cs->cachedArtPng, so pass empty art here
        // to avoid duplicating ~787 KB uncompressed PNG per song in RAM.
        static const std::vector<uint8_t> emptyArt;
        if (!MidiCompiler::CompileToSongFile(midBytes.data(), midBytes.size(), meta, emptyArt, durMs, songFile, sum)) {
            ModLog::Info("WARN: Failed to compile MIDI for %s", meta.name.c_str());
            continue;
        }
        if (durMs <= 0) durMs = sum.endTimeUs / 1000LL;
        song->durationMs = durMs;
        song->summary = sum;
        song->cachedSongFile = std::move(songFile);

        g_customSongs.push_back(song);
        g_customById[song->id] = song;

        ModLog::Info("Loaded RB3 CON: id=%s title=\"%s\" artist=\"%s\" dur=%lldms bpm=%d art=%d gtr=%d bass=%d drums=%d vox=%d",
                     song->id.c_str(), song->meta.name.c_str(), song->meta.artist.c_str(),
                     (long long)song->durationMs, song->summary.avgBpm, (int)song->hasArt,
                     (int)song->summary.hasGuitar[3], (int)song->summary.hasBass[3],
                     (int)song->summary.hasDrums[3], (int)song->summary.hasVocals);
    }
}

static void ScanDirectoryRecursive(const std::wstring& dir) {
    WIN32_FIND_DATAW fd{};
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring full = dir + L"\\" + fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ScanDirectoryRecursive(full);
        } else {
            uint64_t sz = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            if (sz >= 0xD000) {
                // Quick magic check (4 bytes)
                FILE* f = _wfopen(full.c_str(), L"rb");
                if (f) {
                    char mag[4]{};
                    bool isCon = (fread(mag, 1, 4, f) == 4) &&
                                 (memcmp(mag, "CON ", 4) == 0 || memcmp(mag, "LIVE", 4) == 0 || memcmp(mag, "PIRS", 4) == 0);
                    fclose(f);
                    if (isCon) ScanConFile(full, sz);
                }
            }
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static void ScanAllCustoms() {
    std::lock_guard<std::mutex> lk(g_regMtx);
    if (!g_customSongs.empty()) return;
    std::wstring customsDir = g_gameDir + L"\\customs";
    CreateDirectoryW(customsDir.c_str(), nullptr);
    ModLog::Info("Scanning customs directory...");
    ScanDirectoryRecursive(customsDir);
    ModLog::Info("Scan complete: %zu RB3 CON song(s) found.", g_customSongs.size());
}

// ============================================================================
// Album Art Texture2D Loader (Unity Main Thread)
// ============================================================================

static bool IsOnUnityMainThread() {
    if (g_isMainThread) return g_isMainThread();
    return (g_mainThreadId != 0 && GetCurrentThreadId() == g_mainThreadId);
}

static Il2CppObject* CreateTextureFromPng(const std::vector<uint8_t>& png) {
    if (png.empty()) return nullptr;
    if (!g_clsTexture2D || !g_tex2dCtor4 || !g_texLoadRaw || !g_texApply || !g_loadNativeImage || !g_freeNativeImage) {
        ModLog::Info("WARN: CreateTextureFromPng missing APIs (cls=%p ctor4=%p raw=%p apply=%p load=%p free=%p)",
                     (void*)g_clsTexture2D, (void*)g_tex2dCtor4, (void*)g_texLoadRaw,
                     (void*)g_texApply, (void*)g_loadNativeImage, (void*)g_freeNativeImage);
        return nullptr;
    }

    int32_t w = 0, h = 0, comp = 0;
    uint8_t* pixels = g_loadNativeImage(png.data(), (int32_t)png.size(), &w, &h, &comp);
    if (!pixels || w <= 0 || h <= 0 || comp < 1 || comp > 4) {
        ModLog::Info("WARN: TextureLoader::LoadNativeImage failed (pixels=%p w=%d h=%d comp=%d)",
                     (void*)pixels, w, h, comp);
        if (pixels) g_freeNativeImage(pixels);
        return nullptr;
    }

    // Texture2D(w, h) creates an RGBA32 sRGB texture with mipmaps enabled.
    size_t pixelCount = (size_t)w * (size_t)h;
    std::vector<uint8_t> rgba(pixelCount * 4);
    if (comp == 4) {
        memcpy(rgba.data(), pixels, pixelCount * 4);
    } else if (comp == 3) {
        for (size_t i = 0; i < pixelCount; i++) {
            rgba[i * 4 + 0] = pixels[i * 3 + 0];
            rgba[i * 4 + 1] = pixels[i * 3 + 1];
            rgba[i * 4 + 2] = pixels[i * 3 + 2];
            rgba[i * 4 + 3] = 255;
        }
    } else if (comp == 1) {
        for (size_t i = 0; i < pixelCount; i++) {
            uint8_t v = pixels[i];
            rgba[i * 4 + 0] = v;
            rgba[i * 4 + 1] = v;
            rgba[i * 4 + 2] = v;
            rgba[i * 4 + 3] = 255;
        }
    } else { // comp == 2
        for (size_t i = 0; i < pixelCount; i++) {
            uint8_t v = pixels[i * 2 + 0];
            uint8_t a = pixels[i * 2 + 1];
            rgba[i * 4 + 0] = v;
            rgba[i * 4 + 1] = v;
            rgba[i * 4 + 2] = v;
            rgba[i * 4 + 3] = a;
        }
    }
    g_freeNativeImage(pixels);

    Il2CppObject* tex = Il2Cpp::object_new(g_clsTexture2D);
    if (!tex) return nullptr;
    // TextureFormat.RGBA32 = 4, mipChain = false -> buffer size is exactly w * h * 4 bytes
    g_tex2dCtor4(tex, w, h, 4, false, nullptr);
    g_texLoadRaw(tex, rgba.data(), (int32_t)rgba.size(), nullptr);
    g_texApply(tex, false, true, nullptr);
    return tex;
}

// ============================================================================
// IL2CPP Hooks
// ============================================================================

struct NativeSpanBytes {
    void* ptr;
    int32_t length;
    int32_t pad;
};

using FnIl2CppInit = int(*)(const char*);
using FnIl2CppInitUtf16 = int(*)(const wchar_t*);
using FnLoadSongs = void*(*)(Il2CppArray* arrays);
using FnGetSongNode = Il2CppObject*(*)(void* self, Il2CppString* id);
using FnLoadSongDatFile = NativeSpanBytes*(*)(NativeSpanBytes* outRet, Il2CppObject* self, void* ct);
using FnFreeAsset = void(*)(void* ptr, int32_t len);
using FnLoadAudioFile = void*(*)(Il2CppObject* self, void* ct);
using FnCloseReencryption = void(*)(void* reenc);
using FnLoadBankStemCallback = int32_t(*)(uint32_t cbType, void* instancePtr, void* paramPtr);
using FnLoadAlbumArt = void*(*)(void* outRet, Il2CppObject* songEntry, void* ct);

struct SoloPhraseStruct {
    int32_t totalNotes;
    int32_t hitCount;
    int32_t missCount;
    int32_t overhitPenalty;
    uint64_t maxScore;
    uint64_t score;
};
using FnSoloAddHit = void(*)(SoloPhraseStruct* self, const MethodInfo* mi);
using FnSoloAddMiss = void(*)(SoloPhraseStruct* self, int32_t count, const MethodInfo* mi);

static FnIl2CppInit o_il2cpp_init = nullptr;
static FnIl2CppInitUtf16 o_il2cpp_init_utf16 = nullptr;
static FnLoadSongs o_LoadSongs = nullptr;
static FnGetSongNode o_GetSongNode = nullptr;
static FnLoadSongDatFile o_LoadSongDatFile = nullptr;
static FnFreeAsset o_FreeAsset = nullptr;
static FnLoadAudioFile o_LoadAudioFile = nullptr;
static FnCloseReencryption o_CloseReencryption = nullptr;
static FnLoadBankStemCallback o_LoadBankStemCallback = nullptr;
static FnLoadAlbumArt o_LoadAlbumArt = nullptr;
static FnSoloAddHit o_SoloAddHit = nullptr;
static FnSoloAddMiss o_SoloAddMiss = nullptr;

// Guard against Stage Tour's SoloPhrase::AddHit / AddMiss throwing InvalidOperationException
// during engine sustain/Star Power rebases inside solos (prevents mid-song kick to menu).
static void hk_SoloAddHit(SoloPhraseStruct* self, const MethodInfo* mi) {
    if (self && (self->hitCount + self->missCount >= self->totalNotes)) {
        return;
    }
    o_SoloAddHit(self, mi);
}

static void hk_SoloAddMiss(SoloPhraseStruct* self, int32_t count, const MethodInfo* mi) {
    if (self && count > 0) {
        int32_t rem = self->totalNotes - (self->hitCount + self->missCount);
        if (rem <= 0) return;
        if (count > rem) count = rem;
    }
    o_SoloAddMiss(self, count, mi);
}

// Hook 0: SongEntryExtensions::LoadAlbumArt -> captures Unity main thread ID reliably
static void* hk_LoadAlbumArt(void* outRet, Il2CppObject* songEntry, void* ct) {
    if (g_mainThreadId == 0) g_mainThreadId = GetCurrentThreadId();
    return o_LoadAlbumArt(outRet, songEntry, ct);
}

static void RunSelfTestIfRequested(void* songContainer);

// Hook 1: SongContainer::LoadSongs(NativeArray<byte>[] arrays)
static void* hk_LoadSongs(Il2CppArray* arrays) {
    ScanAllCustoms();

    if (arrays && arrays->max_length > 0 && !g_customSongs.empty()) {
        void** items = (void**)Il2Cpp::ArrayData(arrays);
        uint8_t* first = (uint8_t*)items[0];
        if (first) {
            const char* origPtr = *(const char**)(first + 0x18);
            int32_t origLen = *(int32_t*)(first + 0x20);
            if (origPtr && origLen > 0) {
                std::string origJson(origPtr, (size_t)origLen);
                // Find `"Songs"` key and its opening `{`
                size_t songsKey = origJson.find("\"Songs\"");
                size_t bracePos = (songsKey != std::string::npos) ? origJson.find('{', songsKey) : std::string::npos;
                if (bracePos != std::string::npos) {
                    std::string inject;
                    for (const auto& cs : g_customSongs) {
                        inject += BuildCustomSongJson(*cs);
                        inject += ",";
                    }
                    std::string merged;
                    merged.reserve(origJson.size() + inject.size() + 16);
                    merged.append(origJson, 0, bracePos + 1);
                    merged.append(inject);
                    merged.append(origJson, bracePos + 1, std::string::npos);

                    ModLog::Info("Injecting %zu RB3 CON song(s) into songs.manifest (%zu -> %zu bytes)",
                                 g_customSongs.size(), origJson.size(), merged.size());

                    // Temporarily point NativeArray<byte> at merged JSON, then restore!
                    *(const char**)(first + 0x18) = merged.data();
                    *(int32_t*)(first + 0x20) = (int32_t)merged.size();
                    void* res = o_LoadSongs(arrays);
                    *(const char**)(first + 0x18) = origPtr;
                    *(int32_t*)(first + 0x20) = origLen;
                    ModLog::Info("SongContainer::LoadSongs completed! container=%p", res);
                    RunSelfTestIfRequested(res);
                    return res;
                }
            }
        }
    }
    return o_LoadSongs(arrays);
}

// Hook 2: SongManager::GetSongNode(string id)
static Il2CppObject* hk_GetSongNode(void* self, Il2CppString* id) {
    if (id && g_clsSongNode) {
        std::string sid = Il2Cpp::ToUtf8(id);
        std::shared_ptr<CustomSong> cs;
        {
            std::lock_guard<std::mutex> lk(g_regMtx);
            auto it = g_customById.find(sid);
            if (it != g_customById.end()) cs = it->second;
        }
        if (cs) {
            std::lock_guard<std::mutex> lk(g_regMtx);
            Il2CppObject* node = nullptr;
            auto nit = g_customNodes.find(sid);
            if (nit != g_customNodes.end()) {
                node = nit->second;
            } else {
                node = Il2Cpp::object_new(g_clsSongNode);
                if (node) {
                    Il2Cpp::gchandle_new(node, false); // keep alive for lifetime of process
                    *(Il2CppString**)((uint8_t*)node + g_offNodeId) = Il2Cpp::string_new(sid.c_str());
                    *(Il2CppObject**)((uint8_t*)node + g_offNodeArt) = nullptr;
                    g_customNodes[sid] = node;
                    ModLog::Info("Created custom SongNode %p for %s", node, sid.c_str());
                }
            }
            // Lazily load AlbumArt Texture2D on the Unity main thread if available
            if (node && cs->hasArt && *(Il2CppObject**)((uint8_t*)node + g_offNodeArt) == nullptr &&
                IsOnUnityMainThread()) {
                Il2CppObject* tex = CreateTextureFromPng(cs->cachedArtPng);
                if (tex) {
                    *(Il2CppObject**)((uint8_t*)node + g_offNodeArt) = tex;
                    // Free raw PNG bytes once uploaded to GPU Texture2D to save RAM on large libraries
                    cs->cachedArtPng.clear();
                    cs->cachedArtPng.shrink_to_fit();
                    ModLog::Info("Loaded AlbumArt Texture2D %p for %s", tex, sid.c_str());
                } else {
                    ModLog::Info("WARN: Failed to create AlbumArt Texture2D for %s", sid.c_str());
                    cs->hasArt = false; // don't retry
                }
            }
            return node;
        }
    }
    return o_GetSongNode(self, id);
}

// Hook 3: SongNode::LoadSongDatFile(CancellationToken ct)
static NativeSpanBytes* hk_LoadSongDatFile(NativeSpanBytes* outRet, Il2CppObject* self, void* ct) {
    if (self) {
        Il2CppString* idStr = *(Il2CppString**)((uint8_t*)self + g_offNodeId);
        if (idStr) {
            std::string sid = Il2Cpp::ToUtf8(idStr);
            std::shared_ptr<CustomSong> cs;
            {
                std::lock_guard<std::mutex> lk(g_regMtx);
                auto it = g_customById.find(sid);
                if (it != g_customById.end()) cs = it->second;
            }
            if (cs) {
                std::lock_guard<std::mutex> clk(cs->cacheMtx);
                size_t sz = cs->cachedSongFile.size();
                void* buf = (sz > 0) ? malloc(sz) : nullptr;
                if (buf) {
                    memcpy(buf, cs->cachedSongFile.data(), sz);
                    {
                        std::lock_guard<std::mutex> blk(g_datBufMtx);
                        g_customDatBuffers.insert(buf);
                    }
                    outRet->ptr = buf;
                    outRet->length = (int32_t)sz;
                    outRet->pad = 0;
                    ModLog::Info("Served compiled SongFile for %s (%zu bytes, ptr=%p)", sid.c_str(), sz, buf);
                } else {
                    outRet->ptr = nullptr;
                    outRet->length = 0;
                    outRet->pad = 0;
                }
                return outRet;
            }
        }
    }
    return o_LoadSongDatFile(outRet, self, ct);
}

// Hook 4: AssetLoading::FreeAsset(void* ptr, int32_t len)
static void hk_FreeAsset(void* ptr, int32_t len) {
    if (ptr) {
        bool ours = false;
        {
            std::lock_guard<std::mutex> lk(g_datBufMtx);
            auto it = g_customDatBuffers.find(ptr);
            if (it != g_customDatBuffers.end()) {
                g_customDatBuffers.erase(it);
                ours = true;
            }
        }
        if (ours) {
            free(ptr);
            return;
        }
    }
    o_FreeAsset(ptr, len);
}

// Hook 5: SongNode::LoadAudioFile(CancellationToken ct)
static void* hk_LoadAudioFile(Il2CppObject* self, void* ct) {
    if (self) {
        Il2CppString* idStr = *(Il2CppString**)((uint8_t*)self + g_offNodeId);
        if (idStr) {
            std::string sid = Il2Cpp::ToUtf8(idStr);
            std::shared_ptr<CustomSong> cs;
            {
                std::lock_guard<std::mutex> lk(g_regMtx);
                auto it = g_customById.find(sid);
                if (it != g_customById.end()) cs = it->second;
            }
            if (cs) {
                ModLog::Info("hk_LoadAudioFile for custom song %s", sid.c_str());
                auto cancelCheck = [ct]() -> bool {
                    if (!ct || !g_isCancelRequested) return false;
                    void* tok = ct;
                    return g_isCancelRequested(&tok, nullptr);
                };
                return CustomAudio::CreateAudioHandle(cs->id, cs->conPath, cs->meta, cancelCheck);
            }
        }
    }
    return o_LoadAudioFile(self, ct);
}

// Hook 6: AssetLoading::CloseReencryption(void* reenc)
static void hk_CloseReencryption(void* reenc) {
    if (CustomAudio::IsCustomAudioHandle(reenc)) {
        CustomAudio::DestroyAudioHandle(reenc);
        return;
    }
    o_CloseReencryption(reenc);
}

static void RunSelfTestIfRequested(void* songContainer) {
    char envBuf[16]{};
    if (!GetEnvironmentVariableA("RB3CON_SELFTEST", envBuf, sizeof(envBuf)) || envBuf[0] != '1') return;
    if (!songContainer || g_customSongs.empty()) return;

    auto cs = g_customSongs[0];
    ModLog::Info("[SELFTEST] Starting live runtime verification on %s...", cs->id.c_str());

    // 1. Verify SongContainer lookup
    auto* clsSC = Il2Cpp::FindClass("RebirthCommon.Package.dll", "RebirthCommon.Song", "SongContainer");
    auto* clsChart = Il2Cpp::FindClass("RebirthCommon.Package.dll", "RebirthCommon.Parsing", "Chart");
    auto* clsBank = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Audio", "BankSongAudio");
    auto* clsSongAudio = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Audio", "SongAudio");
    auto* clsSongStem = Il2Cpp::FindClass("RebirthCommon.Package.dll", "RebirthCommon.Info", "SongStem");

    using FnGetById = Il2CppObject*(*)(void* container, Il2CppString* id);
    using FnNodeLoadChart = Il2CppObject*(*)(Il2CppObject* node, void* ct);
    using FnChartHas = bool(*)(Il2CppObject* chart, uint8_t inst);
    using FnChartEnd = int64_t(*)(Il2CppObject* chart);
    using FnChartDispose = void(*)(Il2CppObject* chart);
    using FnBankLoad = Il2CppObject*(*)(Il2CppObject* songEntry, float speed, void* ct, Il2CppArray* excluded);
    using FnAudioDispose = void(*)(Il2CppObject* audio);

    // Find SongContainer::get_Item(string) (1 arg - note there is also get_Item(int), let's check SongsByID or get_Item)
    // Better: call SongNode::LoadChart directly via our hooked SongNode::LoadSongDatFile!
    Il2CppString* idStr = Il2Cpp::string_new(cs->id.c_str());
    Il2CppObject* node = hk_GetSongNode(nullptr, idStr);
    ModLog::Info("[SELFTEST] Custom SongNode = %p", node);

    auto fnLoadChart = (FnNodeLoadChart)Il2Cpp::GetMethodPtr(g_clsSongNode, "LoadChart", 1);
    auto fnHas = (FnChartHas)Il2Cpp::GetMethodPtr(clsChart, "Has", 1);
    auto fnEnd = (FnChartEnd)Il2Cpp::GetMethodPtr(clsChart, "GetEndTime", 0);
    auto fnChartDisp = (FnChartDispose)Il2Cpp::GetMethodPtr(clsChart, "Dispose", 0);
    if (fnLoadChart && node) {
        Il2CppObject* chart = fnLoadChart(node, nullptr);
        ModLog::Info("[SELFTEST] SongNode::LoadChart returned chart=%p", chart);
        if (chart && fnHas && fnEnd) {
            ModLog::Info("[SELFTEST] Chart verified! EndUs=%lld Gtr=%d Rhy=%d Drums=%d ProDrums=%d Pad4=%d Pad5=%d Vox=%d",
                         (long long)fnEnd(chart),
                         (int)fnHas(chart, 0), (int)fnHas(chart, 2),
                         (int)fnHas(chart, 20), (int)fnHas(chart, 21),
                         (int)fnHas(chart, 30), (int)fnHas(chart, 31),
                         (int)fnHas(chart, 50));
            if (fnChartDisp) fnChartDisp(chart);
        }
    }

    // 1b. Verify SongNode::LoadLipSync & TextureLoader::LoadNativeImage
    auto fnLoadLip = (FnNodeLoadChart)Il2Cpp::GetMethodPtr(g_clsSongNode, "LoadLipSync", 1);
    if (fnLoadLip && node) {
        Il2CppObject* lip = fnLoadLip(node, nullptr);
        ModLog::Info("[SELFTEST] SongNode::LoadLipSync returned lip=%p", lip);
    }
    if (cs->hasArt && g_loadNativeImage && g_freeNativeImage) {
        int32_t w = 0, h = 0, comp = 0;
        uint8_t* px = g_loadNativeImage(cs->cachedArtPng.data(), (int32_t)cs->cachedArtPng.size(), &w, &h, &comp);
        ModLog::Info("[SELFTEST] TextureLoader::LoadNativeImage returned px=%p w=%d h=%d comp=%d", (void*)px, w, h, comp);
        if (px) g_freeNativeImage(px);
    }

    // 2. Find SongEntry from SongContainer._songList or via get_Item(string)
    // Let's resolve get_Item(string) by checking method param or SongContainer.get_SongsByID()
    using FnGetDict = Il2CppObject*(*)(void* container);
    auto fnGetSongsById = (FnGetDict)Il2Cpp::GetMethodPtr(clsSC, "get_SongsByID", 0);
    Il2CppObject* songEntry = nullptr;
    if (fnGetSongsById) {
        Il2CppObject* dict = fnGetSongsById(songContainer);
        if (dict) {
            auto* miTryGet = Il2Cpp::class_get_method_from_name(dict->klass, "TryGetValue", 2);
            if (miTryGet && miTryGet->methodPointer) {
                auto fnTryGet = (bool(*)(Il2CppObject*, Il2CppString*, Il2CppObject**, const MethodInfo*))miTryGet->methodPointer;
                bool found = fnTryGet(dict, idStr, &songEntry, miTryGet);
                ModLog::Info("[SELFTEST] SongsByID.TryGetValue(%s) = %d, entry=%p", cs->id.c_str(), (int)found, songEntry);
            }
        }
    }

    // 3. Test full BankSongAudio::Load + FMOD programmer instrument callbacks + Dispose!
    auto fnBankLoad = (FnBankLoad)Il2Cpp::GetMethodPtr(clsBank, "Load", 4);
    auto fnAudioDisp = (FnAudioDispose)Il2Cpp::GetMethodPtr(clsSongAudio, "Dispose", 0);
    if (songEntry && fnBankLoad && clsSongStem) {
        Il2CppArray* emptyExcl = Il2Cpp::array_new(clsSongStem, 0);
        Il2CppObject* songAudio = fnBankLoad(songEntry, 1.0f, nullptr, emptyExcl);
        ModLog::Info("[SELFTEST] BankSongAudio::Load returned SongAudio=%p", songAudio);
        if (songAudio) {
            auto fnGetLen = (int32_t(*)(Il2CppObject*))Il2Cpp::GetMethodPtr(clsSongAudio, "get_LengthMS", 0);
            auto fnIsReady = (bool(*)(Il2CppObject*))Il2Cpp::GetMethodPtr(clsSongAudio, "IsReady", 0);
            ModLog::Info("[SELFTEST] SongAudio verified! IsReady=%d LengthMS=%d",
                         fnIsReady ? (int)fnIsReady(songAudio) : -1,
                         fnGetLen ? fnGetLen(songAudio) : -1);
            if (fnAudioDisp) fnAudioDisp(songAudio);
            ModLog::Info("[SELFTEST] SongAudio::Dispose succeeded!");
        }
    }
    ModLog::Info("[SELFTEST] COMPLETE!");
}

// Hook 7: BankSongAudio::LoadBankStemCallback(type, instancePtr, paramPtr)
static int32_t hk_LoadBankStemCallback(uint32_t cbType, void* instancePtr, void* paramPtr) {
    if (CustomAudio::HandleStemCallback(cbType, instancePtr, paramPtr)) {
        return 0; // FMOD_OK
    }
    return o_LoadBankStemCallback(cbType, instancePtr, paramPtr);
}

// ============================================================================
// Hook Installation & Bootstrap
// ============================================================================

static void InstallGameHooks() {
    if (g_hooksInstalled.exchange(true)) return;

    if (!Il2Cpp::Init(g_hGA)) {
        ModLog::Info("ERROR: Il2Cpp::Init failed!");
        return;
    }

    auto* clsSongContainer = Il2Cpp::FindClass("RebirthCommon.Package.dll", "RebirthCommon.Song", "SongContainer");
    auto* clsSongManager   = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Song", "SongManager");
    g_clsSongNode          = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Song", "SongNode");
    auto* clsAssetLoading  = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Song", "AssetLoading");
    auto* clsBankSongAudio = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Audio", "BankSongAudio");
    auto* clsFmodRT        = Il2Cpp::FindClass("FMODUnity.dll", "FMODUnity", "RuntimeManager");
    auto* clsTexLoader     = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Helpers", "TextureLoader");
    auto* clsThreadHelper  = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Helpers", "ThreadHelper");
    auto* clsCancelTok     = Il2Cpp::FindClass("mscorlib.dll", "System.Threading", "CancellationToken");
    auto* clsSoloPhrase    = Il2Cpp::FindClass("RebirthCommon.Package.dll", "RebirthCommon.Engine.Phrases", "SoloPhrase");
    g_clsTexture2D         = Il2Cpp::FindClass("UnityEngine.CoreModule.dll", "UnityEngine", "Texture2D");

    if (g_clsSongNode) {
        size_t oId = Il2Cpp::GetFieldOffset(g_clsSongNode, "<Id>k__BackingField");
        size_t oArt = Il2Cpp::GetFieldOffset(g_clsSongNode, "<AlbumArt>k__BackingField");
        if (oId) g_offNodeId = oId;
        if (oArt) g_offNodeArt = oArt;
        ModLog::Info("SongNode offsets: Id=0x%zx AlbumArt=0x%zx", g_offNodeId, g_offNodeArt);
    }

    if (clsFmodRT) {
        CustomAudio::g_getCoreSystem = (void*(*)())Il2Cpp::GetMethodPtr(clsFmodRT, "get_CoreSystem", 0);
        ModLog::Info("FMODUnity.RuntimeManager::get_CoreSystem = %p", (void*)CustomAudio::g_getCoreSystem);
    }
    if (clsThreadHelper) {
        g_isMainThread = (decltype(g_isMainThread))Il2Cpp::GetMethodPtr(clsThreadHelper, "get_IsCurrentThreadMain", 0);
    }
    if (clsCancelTok) {
        g_isCancelRequested = (decltype(g_isCancelRequested))Il2Cpp::GetMethodPtr(clsCancelTok, "get_IsCancellationRequested", 0);
    }
    if (clsTexLoader) {
        g_loadNativeImage = (decltype(g_loadNativeImage))Il2Cpp::GetMethodPtr(clsTexLoader, "LoadNativeImage", 5);
        g_freeNativeImage = (decltype(g_freeNativeImage))Il2Cpp::GetMethodPtr(clsTexLoader, "FreeNativeImage", 1);
    }
    if (g_clsTexture2D) {
        g_tex2dCtor4 = (decltype(g_tex2dCtor4))Il2Cpp::GetMethodPtrByParamName(g_clsTexture2D, ".ctor", 4, 3, "mipChain");
        g_texLoadRaw = (decltype(g_texLoadRaw))Il2Cpp::GetMethodPtr(g_clsTexture2D, "LoadRawTextureData", 2);
        g_texApply   = (decltype(g_texApply))Il2Cpp::GetMethodPtr(g_clsTexture2D, "Apply", 2);
    }
    ModLog::Info("AlbumArt APIs: tex2d=%p ctor4=%p raw=%p apply=%p loadImg=%p freeImg=%p isMain=%p",
                 (void*)g_clsTexture2D, (void*)g_tex2dCtor4, (void*)g_texLoadRaw,
                 (void*)g_texApply, (void*)g_loadNativeImage, (void*)g_freeNativeImage, (void*)g_isMainThread);

    auto* clsSongExt       = Il2Cpp::FindClass("RebirthClient.Common.dll", "RebirthClient.Common.Helpers", "SongEntryExtensions");
    void* pLoadArt   = Il2Cpp::GetMethodPtr(clsSongExt, "LoadAlbumArt", 2);
    void* pLoadSongs = Il2Cpp::GetMethodPtr(clsSongContainer, "LoadSongs", 1);
    void* pGetNode   = Il2Cpp::GetMethodPtr(clsSongManager, "GetSongNode", 1);
    void* pLoadDat   = Il2Cpp::GetMethodPtr(g_clsSongNode, "LoadSongDatFile", 1);
    void* pFreeAsset = Il2Cpp::GetMethodPtr(clsAssetLoading, "FreeAsset", 2);
    void* pLoadAudio = Il2Cpp::GetMethodPtr(g_clsSongNode, "LoadAudioFile", 1);
    void* pCloseRe   = Il2Cpp::GetMethodPtr(clsAssetLoading, "CloseReencryption", 1);
    void* pStemCb    = Il2Cpp::GetMethodPtr(clsBankSongAudio, "LoadBankStemCallback", 3);

    if (pLoadArt) Hook::Install(pLoadArt, (void*)&hk_LoadAlbumArt, (void**)&o_LoadAlbumArt, "SongEntryExtensions::LoadAlbumArt");

    Hook::Install(pLoadSongs, (void*)&hk_LoadSongs,           (void**)&o_LoadSongs,           "SongContainer::LoadSongs");
    Hook::Install(pGetNode,   (void*)&hk_GetSongNode,         (void**)&o_GetSongNode,         "SongManager::GetSongNode");
    Hook::Install(pLoadDat,   (void*)&hk_LoadSongDatFile,     (void**)&o_LoadSongDatFile,     "SongNode::LoadSongDatFile");
    Hook::Install(pFreeAsset, (void*)&hk_FreeAsset,           (void**)&o_FreeAsset,           "AssetLoading::FreeAsset");
    Hook::Install(pLoadAudio, (void*)&hk_LoadAudioFile,       (void**)&o_LoadAudioFile,       "SongNode::LoadAudioFile");
    Hook::Install(pCloseRe,   (void*)&hk_CloseReencryption,   (void**)&o_CloseReencryption,   "AssetLoading::CloseReencryption");
    Hook::Install(pStemCb,    (void*)&hk_LoadBankStemCallback,(void**)&o_LoadBankStemCallback,"BankSongAudio::LoadBankStemCallback");

    if (clsSoloPhrase) {
        void* pSoloHit  = Il2Cpp::GetMethodPtr(clsSoloPhrase, "AddHit", 0);
        void* pSoloMiss = Il2Cpp::GetMethodPtr(clsSoloPhrase, "AddMiss", 1);
        if (pSoloHit)  Hook::Install(pSoloHit,  (void*)&hk_SoloAddHit,  (void**)&o_SoloAddHit,  "SoloPhrase::AddHit");
        if (pSoloMiss) Hook::Install(pSoloMiss, (void*)&hk_SoloAddMiss, (void**)&o_SoloAddMiss, "SoloPhrase::AddMiss");
    }

    ModLog::Info("All RB3 CON mod hooks installed! (cancelToken=%p)", (void*)g_isCancelRequested);
}

static int hk_il2cpp_init(const char* domain_name) {
    g_mainThreadId = GetCurrentThreadId();
    int res = o_il2cpp_init(domain_name);
    InstallGameHooks();
    return res;
}

static int hk_il2cpp_init_utf16(const wchar_t* domain_name) {
    g_mainThreadId = GetCurrentThreadId();
    int res = o_il2cpp_init_utf16(domain_name);
    InstallGameHooks();
    return res;
}

void ModStart(HMODULE hMod) {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(hMod, path, MAX_PATH);
    std::wstring wp(path);
    size_t sl = wp.find_last_of(L"\\/");
    g_gameDir = (sl != std::wstring::npos) ? wp.substr(0, sl) : L".";

    ModLog::Init(g_gameDir + L"\\rb3con_mod.log");
    ModLog::Info("StageTour RB3 CON Mod v1.0 starting...");

    uint64_t t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 20000) {
        g_hGA = GetModuleHandleA("GameAssembly.dll");
        if (g_hGA) break;
        Sleep(1);
    }
    if (!g_hGA) {
        ModLog::Info("ERROR: GameAssembly.dll never loaded!");
        return;
    }

    void* pInit = (void*)GetProcAddress(g_hGA, "il2cpp_init");
    void* pInit16 = (void*)GetProcAddress(g_hGA, "il2cpp_init_utf16");
    if (pInit) Hook::Install(pInit, (void*)&hk_il2cpp_init, (void**)&o_il2cpp_init, "il2cpp_init");
    if (pInit16) Hook::Install(pInit16, (void*)&hk_il2cpp_init_utf16, (void**)&o_il2cpp_init_utf16, "il2cpp_init_utf16");

    Sleep(1000);
    if (!g_hooksInstalled.load()) {
        ModLog::Info("Fallback timer fired: installing hooks directly");
        InstallGameHooks();
    }
}
