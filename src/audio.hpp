#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <functional>
#include <unordered_map>
#include <algorithm>
#include "log.hpp"
#include "stfs.hpp"
#include "dta.hpp"
#include "mogg.hpp"

namespace CustomAudio {

// Stage Tour SongStem enum values
enum SongStem : int {
    STEM_BACKING = 0,
    STEM_GUITAR  = 1,
    STEM_BASS    = 2,
    STEM_RHYTHM  = 3,
    STEM_KEYS    = 4,
    STEM_DRUMS   = 5,
    STEM_VOCALS  = 6,
    STEM_CROWD   = 7,
    STEM_COUNTIN = 8,
    STEM_MAX     = 9
};

struct FmodCreateSoundExInfo {
    int32_t cbsize;
    uint32_t length;
    uint32_t fileoffset;
    int32_t numchannels;
    int32_t defaultfrequency;
    int32_t format; // 2 = FMOD_SOUND_FORMAT_PCM16
    uint8_t pad[224 - 24];
};
static_assert(sizeof(FmodCreateSoundExInfo) == 224, "FMOD_CREATESOUNDEXINFO must be 224 bytes on x64");

struct FmodProgrammerSoundProps {
    const char* name;
    void* sound;
    int32_t subsoundIndex;
};

struct BankLoadInfo {
    void* stream;
    uint32_t excludedMask;
};

struct DecodedSongStems {
    std::string songId;
    int sampleRate = 44100;
    uint32_t lengthMs = 0;
    std::vector<int16_t> stems[STEM_MAX]; // Stereo interleaved PCM16 per stem

    size_t ApproxBytes() const {
        size_t total = 0;
        for (int i = 0; i < STEM_MAX; i++) total += stems[i].size() * sizeof(int16_t);
        return total;
    }
};

struct ActiveAudioHandle {
    uint64_t magic = 0x524233434F4E4155ULL;
    std::shared_ptr<DecodedSongStems> decoded;
    std::mutex soundMtx;
    std::vector<void*> createdSounds; // FMOD_SOUND* handles created for this EventInstance
};

// FMOD C API pointers loaded dynamically from fmodstudio.dll
struct FmodApi {
    HMODULE hDll = nullptr;
    int (*System_Create)(void** system, uint32_t headerversion) = nullptr;
    int (*System_SetOutput)(void* system, int output) = nullptr;
    int (*System_Init)(void* system, int maxchannels, uint32_t flags, void* extradriverdata) = nullptr;
    int (*System_Release)(void* system) = nullptr;
    int (*System_CreateSound)(void* system, const void* name_or_data, uint32_t mode, void* exinfo, void** sound) = nullptr;
    int (*Sound_GetFormat)(void* sound, int* type, int* format, int* channels, int* bits) = nullptr;
    int (*Sound_GetLength)(void* sound, uint32_t* length, uint32_t lengthtype) = nullptr;
    int (*Sound_GetDefaults)(void* sound, float* frequency, int* priority) = nullptr;
    int (*Sound_Lock)(void* sound, uint32_t offset, uint32_t length, void** ptr1, void** ptr2, uint32_t* len1, uint32_t* len2) = nullptr;
    int (*Sound_Unlock)(void* sound, void* ptr1, void* ptr2, uint32_t len1, uint32_t len2) = nullptr;
    int (*Sound_Release)(void* sound) = nullptr;
    int (*Studio_EventInstance_GetUserData)(void* eventInstance, void** userdata) = nullptr;

    bool EnsureLoaded() {
        if (hDll) return true;
        hDll = GetModuleHandleA("fmodstudio.dll");
        if (!hDll) return false;
#define LF(name) name = (decltype(name))GetProcAddress(hDll, "FMOD_" #name); if (!name) return false;
        LF(System_Create)
        LF(System_SetOutput)
        LF(System_Init)
        LF(System_Release)
        LF(System_CreateSound)
        LF(Sound_GetFormat)
        LF(Sound_GetLength)
        LF(Sound_GetDefaults)
        LF(Sound_Lock)
        LF(Sound_Unlock)
        LF(Sound_Release)
        LF(Studio_EventInstance_GetUserData)
#undef LF
        return true;
    }
};

inline FmodApi g_fmod;
inline void* (*g_getCoreSystem)() = nullptr; // FMODUnity.RuntimeManager::get_CoreSystem()

inline std::mutex g_audioMtx;
inline std::mutex g_decodeMtx; // Serializes all MOGG decodes & protects g_decSys
inline void* g_decSys = nullptr; // Persistent FMOD_OUTPUTTYPE_NOSOUND_NRT Core system (no mixer thread)
inline std::unordered_map<void*, std::shared_ptr<ActiveAudioHandle>> g_activeHandles;
// Small cache (up to 2 songs, capped at ~256 MB) so hover-preview -> play is instant (0ms)
inline std::vector<std::shared_ptr<DecodedSongStems>> g_decodedCache;

inline int ProgrammerNameToStem(const char* name) {
    if (!name) return -1;
    if (strcmp(name, "BackingTrack") == 0) return STEM_BACKING;
    if (strcmp(name, "Guitar") == 0) return STEM_GUITAR;
    if (strcmp(name, "Bass") == 0) return STEM_BASS;
    if (strcmp(name, "Rhythm") == 0) return STEM_RHYTHM;
    if (strcmp(name, "Keys") == 0) return STEM_KEYS;
    if (strcmp(name, "Drums") == 0) return STEM_DRUMS;
    if (strcmp(name, "Vocals") == 0) return STEM_VOCALS;
    if (strcmp(name, "Crowd") == 0) return STEM_CROWD;
    if (strcmp(name, "CountIn") == 0) return STEM_COUNTIN;
    return -1;
}

inline std::shared_ptr<DecodedSongStems> FindCachedDecoded(const std::string& songId) {
    std::lock_guard<std::mutex> lk(g_audioMtx);
    for (const auto& c : g_decodedCache) {
        if (c && c->songId == songId) return c;
    }
    return nullptr;
}

// Must be called with g_decodeMtx held
inline void* EnsureDecodeSystemLocked() {
    if (g_decSys) return g_decSys;
    void* sys = nullptr;
    int r = g_fmod.System_Create(&sys, 0x00020309u);
    if (r != 0 || !sys) {
        ModLog::Info("ERROR: FMOD_System_Create failed (%d)", r);
        return nullptr;
    }
    // FMOD_OUTPUTTYPE_NOSOUND_NRT (4): non-realtime, spawns zero background mixer threads
    g_fmod.System_SetOutput(sys, 4);
    r = g_fmod.System_Init(sys, 8, 0, nullptr);
    if (r != 0) {
        // Fallback to FMOD_OUTPUTTYPE_NOSOUND (2)
        g_fmod.System_SetOutput(sys, 2);
        r = g_fmod.System_Init(sys, 8, 0, nullptr);
    }
    if (r != 0) {
        g_fmod.System_Release(sys);
        ModLog::Info("ERROR: FMOD_System_Init failed (%d)", r);
        return nullptr;
    }
    g_decSys = sys;
    return g_decSys;
}

inline std::shared_ptr<DecodedSongStems> DecodeMoggToStems(
    const std::string& songId,
    const std::wstring& conPath,
    const Dta::SongMeta& meta,
    const std::function<bool()>& isCancelled = nullptr)
{
    if (isCancelled && isCancelled()) return nullptr;

    if (auto cached = FindCachedDecoded(songId)) {
        ModLog::Info("Audio cache hit for %s", songId.c_str());
        return cached;
    }

    if (!g_fmod.EnsureLoaded()) {
        ModLog::Info("ERROR: fmodstudio.dll not loaded!");
        return nullptr;
    }

    // Serialize all MOGG decodes so rapid scrolling or duplicate requests never race FMOD or spike RAM
    std::lock_guard<std::mutex> dlk(g_decodeMtx);

    if (isCancelled && isCancelled()) {
        ModLog::Info("Audio decode cancelled before start for %s", songId.c_str());
        return nullptr;
    }
    if (auto cached = FindCachedDecoded(songId)) {
        ModLog::Info("Audio cache hit (post-lock) for %s", songId.c_str());
        return cached;
    }

    try {
        Stfs::Package pkg;
        if (!pkg.Open(conPath)) {
            ModLog::Info("ERROR: Failed to open CON for audio: %s", songId.c_str());
            return nullptr;
        }
        const Stfs::FileEntry* moggFe = pkg.FindFile(meta.moggPath);
        if (!moggFe) moggFe = pkg.FindBySuffix(".mogg");
        if (!moggFe) {
            ModLog::Info("ERROR: No .mogg found in CON for %s", songId.c_str());
            return nullptr;
        }

        if (isCancelled && isCancelled()) return nullptr;

        std::vector<uint8_t> ogg;
        uint32_t moggVer = 0;
        if (!Mogg::ExtractOggFromCon(pkg, *moggFe, ogg, &moggVer)) {
            ModLog::Info("ERROR: Failed to extract/decrypt MOGG for %s (ver=0x%02x size=%u)",
                         songId.c_str(), moggVer, moggFe->fileSize);
            return nullptr;
        }

        if (isCancelled && isCancelled()) {
            ModLog::Info("Audio decode cancelled after OGG extract for %s", songId.c_str());
            return nullptr;
        }

        ModLog::Info("Extracted OGG for %s (%zu bytes), decoding via FMOD...", songId.c_str(), ogg.size());

        void* decSys = EnsureDecodeSystemLocked();
        if (!decSys) return nullptr;

        FmodCreateSoundExInfo ex{};
        ex.cbsize = sizeof(ex);
        ex.length = (uint32_t)ogg.size();

        void* snd = nullptr;
        // FMOD_OPENMEMORY (0x800) | FMOD_CREATESAMPLE (0x2)
        int r = g_fmod.System_CreateSound(decSys, ogg.data(), 0x00000802u, &ex, &snd);
        ogg.clear();
        ogg.shrink_to_fit();
        if (r != 0 || !snd) {
            ModLog::Info("ERROR: FMOD_System_CreateSound (OGG decode) failed (%d) for %s", r, songId.c_str());
            return nullptr;
        }

        if (isCancelled && isCancelled()) {
            g_fmod.Sound_Release(snd);
            ModLog::Info("Audio decode cancelled after FMOD decode for %s", songId.c_str());
            return nullptr;
        }

        int st = 0, sf = 0, nCh = 0, bits = 0;
        uint32_t lenMs = 0, lenPcm = 0, lenBytes = 0;
        float freq = 44100.0f;
        int prio = 0;
        g_fmod.Sound_GetFormat(snd, &st, &sf, &nCh, &bits);
        g_fmod.Sound_GetLength(snd, &lenMs, 1);
        g_fmod.Sound_GetLength(snd, &lenPcm, 2);
        g_fmod.Sound_GetLength(snd, &lenBytes, 4);
        g_fmod.Sound_GetDefaults(snd, &freq, &prio);

        ModLog::Info("Decoded %s: ch=%d bits=%d freq=%.0f lenMs=%u frames=%u",
                     songId.c_str(), nCh, bits, freq, lenMs, lenPcm);

        if (nCh <= 0 || bits != 16 || lenBytes == 0) {
            g_fmod.Sound_Release(snd);
            ModLog::Info("ERROR: Unsupported decoded audio format for %s (ch=%d bits=%d bytes=%u)",
                         songId.c_str(), nCh, bits, lenBytes);
            return nullptr;
        }

        void *p1 = nullptr, *p2 = nullptr;
        uint32_t l1 = 0, l2 = 0;
        r = g_fmod.Sound_Lock(snd, 0, lenBytes, &p1, &p2, &l1, &l2);
        if (r != 0 || !p1) {
            g_fmod.Sound_Release(snd);
            ModLog::Info("ERROR: FMOD_Sound_Lock failed (%d) for %s", r, songId.c_str());
            return nullptr;
        }

        auto decoded = std::make_shared<DecodedSongStems>();
        decoded->songId = songId;
        decoded->sampleRate = (int)std::lround(freq);
        decoded->lengthMs = lenMs;

        // Map each MOGG channel -> Stage Tour stem index (-1 = crowd/ignore)
        std::vector<int> chToStem(nCh, STEM_BACKING);
        auto assignChs = [&](const std::vector<int>& chs, int stemIdx) {
            for (int c : chs) {
                if (c >= 0 && c < nCh) chToStem[c] = stemIdx;
            }
        };
        assignChs(meta.chDrum, STEM_DRUMS);
        assignChs(meta.chBass, STEM_BASS);
        assignChs(meta.chGuitar, STEM_GUITAR);
        assignChs(meta.chVocals, STEM_VOCALS);
        assignChs(meta.chKeys, STEM_KEYS);
        assignChs(meta.chCrowd, -1); // Stage Tour has its own live venue crowd

        // Precompute per-channel left/right equal-power gains from DTA pans & vols
        std::vector<float> gainL(nCh, 0.70710678f);
        std::vector<float> gainR(nCh, 0.70710678f);
        bool stemHasCh[STEM_MAX] = {};

        for (int c = 0; c < nCh; c++) {
            int s = chToStem[c];
            if (s >= 0 && s < STEM_MAX) stemHasCh[s] = true;

            float volDb = (c < (int)meta.vols.size()) ? meta.vols[c] : 0.0f;
            float pan = (c < (int)meta.pans.size()) ? meta.pans[c] : 0.0f;
            if (pan < -1.0f) pan = -1.0f;
            if (pan > 1.0f) pan = 1.0f;
            if (meta.pans.empty() && nCh == 2) pan = (c == 0) ? -1.0f : 1.0f;

            float lin = std::pow(10.0f, volDb / 20.0f);
            float angle = (pan + 1.0f) * (3.14159265f * 0.25f);
            gainL[c] = lin * std::cos(angle);
            gainR[c] = lin * std::sin(angle);
        }

        uint32_t totalFrames = l1 / (uint32_t)(nCh * 2);
        const int16_t* src = (const int16_t*)p1;

        // Mix into stereo int16 buffers for each populated stem
        for (int s = 0; s < STEM_MAX; s++) {
            if (!stemHasCh[s]) continue;
            if (isCancelled && isCancelled()) {
                g_fmod.Sound_Unlock(snd, p1, p2, l1, l2);
                g_fmod.Sound_Release(snd);
                ModLog::Info("Audio mix cancelled for %s", songId.c_str());
                return nullptr;
            }
            std::vector<int> chs;
            for (int c = 0; c < nCh; c++) if (chToStem[c] == s) chs.push_back(c);

            auto& dst = decoded->stems[s];
            dst.resize((size_t)totalFrames * 2);
            int16_t* out = dst.data();

            for (uint32_t f = 0; f < totalFrames; f++) {
                const int16_t* frame = src + (size_t)f * nCh;
                float accL = 0.0f, accR = 0.0f;
                for (int c : chs) {
                    float v = (float)frame[c];
                    accL += v * gainL[c];
                    accR += v * gainR[c];
                }
                if (accL > 32767.0f) accL = 32767.0f;
                else if (accL < -32768.0f) accL = -32768.0f;
                if (accR > 32767.0f) accR = 32767.0f;
                else if (accR < -32768.0f) accR = -32768.0f;
                out[f * 2]     = (int16_t)accL;
                out[f * 2 + 1] = (int16_t)accR;
            }
        }

        g_fmod.Sound_Unlock(snd, p1, p2, l1, l2);
        g_fmod.Sound_Release(snd);

        {
            std::lock_guard<std::mutex> lk(g_audioMtx);
            // Evict oldest cache entries to keep at most 2 songs and <= 320 MB cached
            constexpr size_t MAX_CACHE_BYTES = 320ull * 1024ull * 1024ull;
            size_t newBytes = decoded->ApproxBytes();
            while (!g_decodedCache.empty()) {
                size_t curBytes = 0;
                for (const auto& c : g_decodedCache) curBytes += c->ApproxBytes();
                if (g_decodedCache.size() < 2 && curBytes + newBytes <= MAX_CACHE_BYTES) break;
                g_decodedCache.erase(g_decodedCache.begin());
            }
            g_decodedCache.push_back(decoded);
        }
        ModLog::Info("Mixed stems ready for %s (Backing=%d Guitar=%d Bass=%d Drums=%d Vocals=%d Keys=%d)",
                     songId.c_str(), (int)stemHasCh[0], (int)stemHasCh[1], (int)stemHasCh[2],
                     (int)stemHasCh[5], (int)stemHasCh[6], (int)stemHasCh[4]);
        return decoded;
    } catch (const std::exception& e) {
        ModLog::Info("ERROR: Exception during DecodeMoggToStems(%s): %s", songId.c_str(), e.what());
        return nullptr;
    } catch (...) {
        ModLog::Info("ERROR: Unknown exception during DecodeMoggToStems(%s)", songId.c_str());
        return nullptr;
    }
}

inline void* CreateAudioHandle(const std::string& songId, const std::wstring& conPath,
                               const Dta::SongMeta& meta,
                               const std::function<bool()>& isCancelled = nullptr) {
    auto dec = DecodeMoggToStems(songId, conPath, meta, isCancelled);
    if (!dec) return nullptr;
    auto h = std::make_shared<ActiveAudioHandle>();
    h->decoded = std::move(dec);
    void* key = h.get();
    {
        std::lock_guard<std::mutex> lk(g_audioMtx);
        g_activeHandles[key] = std::move(h);
    }
    return key;
}

inline std::shared_ptr<ActiveAudioHandle> FindCustomAudioHandle(void* ptr) {
    if (!ptr) return nullptr;
    std::lock_guard<std::mutex> lk(g_audioMtx);
    auto it = g_activeHandles.find(ptr);
    if (it == g_activeHandles.end()) return nullptr;
    return it->second;
}

inline bool IsCustomAudioHandle(void* ptr) {
    return FindCustomAudioHandle(ptr) != nullptr;
}

inline void DestroyAudioHandle(void* ptr) {
    std::shared_ptr<ActiveAudioHandle> h;
    {
        std::lock_guard<std::mutex> lk(g_audioMtx);
        auto it = g_activeHandles.find(ptr);
        if (it == g_activeHandles.end()) return;
        h = std::move(it->second);
        g_activeHandles.erase(it);
    }
    if (h) {
        std::vector<void*> toRelease;
        {
            std::lock_guard<std::mutex> slk(h->soundMtx);
            toRelease.swap(h->createdSounds);
        }
        for (void* s : toRelease) {
            if (s && g_fmod.Sound_Release) g_fmod.Sound_Release(s);
        }
    }
}

// Handle FMOD Studio callback for custom RB3 CON audio.
// Returns true if handled (do not call original), false if original should run.
inline bool HandleStemCallback(uint32_t cbType, void* eventInstancePtr, void* paramPtr) {
    if (!g_fmod.EnsureLoaded() || !eventInstancePtr) return false;
    void* userData = nullptr;
    if (g_fmod.Studio_EventInstance_GetUserData(eventInstancePtr, &userData) != 0 || !userData) return false;
    auto* loadInfo = (BankLoadInfo*)userData;
    auto h = FindCustomAudioHandle(loadInfo->stream);
    if (!h) return false;

    if (cbType == 0x80u) { // FMOD_STUDIO_EVENT_CALLBACK_CREATE_PROGRAMMER_SOUND
        auto* props = (FmodProgrammerSoundProps*)paramPtr;
        if (!props || !props->name || !h->decoded) return true;

        int stem = ProgrammerNameToStem(props->name);
        if (stem < 0 || stem >= STEM_MAX) return true;
        if (loadInfo->excludedMask & (1u << stem)) return true;

        const auto& pcm = h->decoded->stems[stem];
        if (pcm.empty()) return true; // No audio for this stem -> FMOD plays silence

        void* coreSys = g_getCoreSystem ? g_getCoreSystem() : nullptr;
        if (!coreSys) {
            ModLog::Info("ERROR: FMOD CoreSystem is null in HandleStemCallback!");
            return true;
        }

        FmodCreateSoundExInfo ex{};
        ex.cbsize = sizeof(ex);
        ex.length = (uint32_t)(pcm.size() * sizeof(int16_t));
        ex.numchannels = 2;
        ex.defaultfrequency = h->decoded->sampleRate;
        ex.format = 2; // FMOD_SOUND_FORMAT_PCM16

        void* fmodSnd = nullptr;
        // FMOD_OPENMEMORY (0x800) | FMOD_OPENRAW (0x1000) | FMOD_CREATESAMPLE (0x2) | FMOD_ACCURATETIME (0x4000)
        // Using FMOD_OPENMEMORY (NOT _POINT) makes FMOD own its own sample buffer copy, preventing
        // any mixer-thread use-after-free when previews stop or cache entries are evicted.
        int r = g_fmod.System_CreateSound(coreSys, pcm.data(), 0x00005802u, &ex, &fmodSnd);
        if (r == 0 && fmodSnd) {
            {
                std::lock_guard<std::mutex> slk(h->soundMtx);
                h->createdSounds.push_back(fmodSnd);
            }
            props->sound = fmodSnd;
            props->subsoundIndex = -1;
        } else {
            ModLog::Info("ERROR: CreateSound failed (%d) for stem %s", r, props->name);
        }
        return true;
    }

    if (cbType == 0x100u) { // FMOD_STUDIO_EVENT_CALLBACK_DESTROY_PROGRAMMER_SOUND
        auto* props = (FmodProgrammerSoundProps*)paramPtr;
        if (props && props->sound) {
            void* snd = props->sound;
            bool removed = false;
            {
                std::lock_guard<std::mutex> slk(h->soundMtx);
                auto it = std::find(h->createdSounds.begin(), h->createdSounds.end(), snd);
                if (it != h->createdSounds.end()) {
                    h->createdSounds.erase(it);
                    removed = true;
                }
            }
            if (removed && g_fmod.Sound_Release) {
                g_fmod.Sound_Release(snd);
            }
        }
        return true;
    }

    if (cbType == 0x02u) { // FMOD_STUDIO_EVENT_CALLBACK_DESTROYED
        // Release any leftover FMOD_SOUND handles; then let original LoadBankStemCallback clean up
        // _soundHandles[stream], call AssetLoading::CloseReencryption(stream) (which frees h), and FreeHGlobal(loadInfo).
        std::vector<void*> toRelease;
        {
            std::lock_guard<std::mutex> slk(h->soundMtx);
            toRelease.swap(h->createdSounds);
        }
        for (void* s : toRelease) {
            if (s && g_fmod.Sound_Release) g_fmod.Sound_Release(s);
        }
        return false; // Let original DESTROYED run cleanly!
    }

    return true;
}

}
