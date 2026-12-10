#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cctype>
#include "dta.hpp"

namespace MidiCompiler {

struct BinWriter {
    std::vector<uint8_t> buf;

    void WriteByte(uint8_t v) { buf.push_back(v); }
    void WriteInt32(int32_t v) {
        uint8_t b[4]; memcpy(b, &v, 4);
        buf.insert(buf.end(), b, b + 4);
    }
    void WriteInt64(int64_t v) {
        uint8_t b[8]; memcpy(b, &v, 8);
        buf.insert(buf.end(), b, b + 8);
    }
    void Write7Bit(uint32_t v) {
        while (v >= 0x80u) {
            buf.push_back((uint8_t)((v & 0x7Fu) | 0x80u));
            v >>= 7;
        }
        buf.push_back((uint8_t)v);
    }
    void Write7BitClamped(int64_t delta) {
        if (delta < 0) delta = 0;
        if (delta > 0x7FFFFFFFLL) delta = 0x7FFFFFFFLL;
        Write7Bit((uint32_t)delta);
    }
    void WriteString(const std::string& s) {
        Write7Bit((uint32_t)s.size());
        buf.insert(buf.end(), s.begin(), s.end());
    }
    void WriteTrackChunk(const std::vector<uint8_t>& payload) {
        WriteInt32(0x6B745453); // "STtk"
        WriteInt32((int32_t)payload.size());
        if (!payload.empty()) buf.insert(buf.end(), payload.begin(), payload.end());
    }
};

struct RawNote {
    int64_t startTick;
    int64_t endTick;
    uint8_t pitch;
    uint8_t velocity;
};

struct RawText {
    int64_t tick;
    std::string text;
};

struct TempoEv {
    int64_t tick;
    int32_t usPerQuarter;
    int64_t timeUs;
};

struct TimeSigEv {
    int64_t tick;
    uint8_t num;
    uint8_t denomExp;
};

struct PhraseSpan {
    int64_t startUs;
    int64_t endUs;
};

struct MidiTrackData {
    std::string name;
    std::vector<RawNote> notes;
    std::vector<RawText> texts;
    std::vector<RawText> lyrics;
    std::vector<std::pair<int64_t, int64_t>> tapPhrases; // SysEx PS tap ranges (ticks)
};

struct ParsedMidi {
    int32_t resolution = 480;
    std::vector<TempoEv> tempos;
    std::vector<TimeSigEv> timeSigs;
    std::map<std::string, MidiTrackData> tracks;
    int64_t maxTick = 0;

    int64_t TickToUs(int64_t tick) const {
        if (tempos.empty()) return (tick * 500000LL) / (resolution > 0 ? resolution : 480);
        size_t lo = 0, hi = tempos.size();
        while (lo + 1 < hi) {
            size_t mid = (lo + hi) / 2;
            if (tempos[mid].tick <= tick) lo = mid;
            else hi = mid;
        }
        const auto& t = tempos[lo];
        double dt = (double)(tick - t.tick) / (double)resolution;
        return t.timeUs + (int64_t)std::llround(dt * (double)t.usPerQuarter);
    }

    int GetAvgBpm() const {
        if (tempos.empty()) return 120;
        double sum = 0.0;
        for (const auto& t : tempos) {
            if (t.usPerQuarter > 0) sum += 60000000.0 / (double)t.usPerQuarter;
        }
        int avg = (int)std::lround(sum / (double)tempos.size());
        return (avg > 20 && avg < 400) ? avg : 120;
    }
};

inline uint32_t ReadBE32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
inline uint16_t ReadBE16(const uint8_t* p) {
    return ((uint16_t)p[0] << 8) | p[1];
}

inline uint32_t ReadVlq(const uint8_t* data, size_t len, size_t& pos) {
    uint32_t val = 0;
    for (int i = 0; i < 4 && pos < len; i++) {
        uint8_t b = data[pos++];
        val = (val << 7) | (b & 0x7Fu);
        if ((b & 0x80u) == 0) break;
    }
    return val;
}

inline bool ParseSmf(const uint8_t* data, size_t len, ParsedMidi& out) {
    if (len < 14 || memcmp(data, "MThd", 4) != 0) return false;
    uint32_t hdrLen = ReadBE32(data + 4);
    uint16_t nTracks = ReadBE16(data + 10);
    uint16_t div = ReadBE16(data + 12);
    if (div == 0 || (div & 0x8000u)) return false;
    out.resolution = div;

    size_t pos = 8 + hdrLen;
    for (uint16_t t = 0; t < nTracks && pos + 8 <= len; t++) {
        if (memcmp(data + pos, "MTrk", 4) != 0) break;
        uint32_t tlen = ReadBE32(data + pos + 4);
        pos += 8;
        if (pos + tlen > len) tlen = (uint32_t)(len - pos);

        const uint8_t* td = data + pos;
        size_t tp = 0;
        pos += tlen;

        MidiTrackData trk{};
        int64_t tick = 0;
        uint8_t runStatus = 0;
        // active notes [pitch] -> (startTick, velocity)
        int64_t activeStart[128];
        uint8_t activeVel[128];
        for (int i = 0; i < 128; i++) { activeStart[i] = -1; activeVel[i] = 0; }
        int64_t tapStart = -1;

        while (tp < tlen) {
            uint32_t delta = ReadVlq(td, tlen, tp);
            tick += delta;
            if (tick > out.maxTick) out.maxTick = tick;
            if (tp >= tlen) break;

            uint8_t status = td[tp];
            if (status & 0x80u) {
                tp++;
                if (status < 0xF0u) runStatus = status;
            } else {
                status = runStatus;
            }

            if (status == 0xFFu) {
                if (tp >= tlen) break;
                uint8_t mtype = td[tp++];
                uint32_t mlen = ReadVlq(td, tlen, tp);
                if (tp + mlen > tlen) mlen = (uint32_t)(tlen - tp);
                const uint8_t* md = td + tp;
                tp += mlen;

                if (mtype == 0x03) {
                    trk.name.assign((const char*)md, mlen);
                    while (!trk.name.empty() && (unsigned char)trk.name.back() <= ' ') trk.name.pop_back();
                } else if (mtype == 0x51 && mlen == 3) {
                    int32_t uspq = ((int32_t)md[0] << 16) | ((int32_t)md[1] << 8) | md[2];
                    if (uspq > 0) out.tempos.push_back({ tick, uspq, 0 });
                } else if (mtype == 0x58 && mlen >= 2) {
                    out.timeSigs.push_back({ tick, md[0], md[1] });
                } else if (mtype == 0x01) {
                    trk.texts.push_back({ tick, Dta::Latin1ToUtf8(std::string((const char*)md, mlen)) });
                } else if (mtype == 0x05) {
                    trk.lyrics.push_back({ tick, Dta::Latin1ToUtf8(std::string((const char*)md, mlen)) });
                } else if (mtype == 0x2F) {
                    break;
                }
            } else if (status == 0xF0u || status == 0xF7u) {
                uint32_t slen = ReadVlq(td, tlen, tp);
                if (tp + slen > tlen) slen = (uint32_t)(tlen - tp);
                const uint8_t* sd = td + tp;
                tp += slen;
                // Phase Shift / RB3 SysEx tap phrase: "PS\0\0<diff>\x04<on/off>"
                if (slen >= 7 && sd[0] == 'P' && sd[1] == 'S' && sd[2] == 0 && sd[3] == 0 && sd[5] == 0x04) {
                    if (sd[6] == 1 && tapStart < 0) tapStart = tick;
                    else if (sd[6] == 0 && tapStart >= 0) {
                        trk.tapPhrases.push_back({ tapStart, tick });
                        tapStart = -1;
                    }
                }
            } else {
                uint8_t hi = status & 0xF0u;
                if (hi == 0x80u || hi == 0x90u) {
                    if (tp + 2 > tlen) break;
                    uint8_t pitch = td[tp++] & 0x7Fu;
                    uint8_t vel = td[tp++] & 0x7Fu;
                    bool isOn = (hi == 0x90u && vel > 0);
                    if (isOn) {
                        if (activeStart[pitch] >= 0) {
                            trk.notes.push_back({ activeStart[pitch], tick, pitch, activeVel[pitch] });
                        }
                        activeStart[pitch] = tick;
                        activeVel[pitch] = vel;
                    } else {
                        if (activeStart[pitch] >= 0) {
                            trk.notes.push_back({ activeStart[pitch], tick, pitch, activeVel[pitch] });
                            activeStart[pitch] = -1;
                        }
                    }
                } else if (hi == 0xA0u || hi == 0xB0u || hi == 0xE0u) {
                    tp = std::min<size_t>(tlen, tp + 2);
                } else if (hi == 0xC0u || hi == 0xD0u) {
                    tp = std::min<size_t>(tlen, tp + 1);
                }
            }
        }
        for (int p = 0; p < 128; p++) {
            if (activeStart[p] >= 0) {
                trk.notes.push_back({ activeStart[p], tick, (uint8_t)p, activeVel[p] });
            }
        }
        if (tapStart >= 0) trk.tapPhrases.push_back({ tapStart, tick });

        if (!trk.name.empty()) {
            std::string upper = trk.name;
            for (char& c : upper) c = (char)std::toupper((unsigned char)c);
            out.tracks[upper] = std::move(trk);
        }
    }

    // Normalize tempos: sort, deduplicate same tick (keep last), ensure tick 0 exists
    std::stable_sort(out.tempos.begin(), out.tempos.end(), [](const TempoEv& a, const TempoEv& b) {
        return a.tick < b.tick;
    });
    std::vector<TempoEv> cleanTempos;
    for (const auto& t : out.tempos) {
        if (!cleanTempos.empty() && cleanTempos.back().tick == t.tick) cleanTempos.back() = t;
        else cleanTempos.push_back(t);
    }
    if (cleanTempos.empty() || cleanTempos[0].tick > 0) {
        cleanTempos.insert(cleanTempos.begin(), { 0, 500000, 0 });
    }
    cleanTempos[0].timeUs = 0;
    for (size_t i = 1; i < cleanTempos.size(); i++) {
        double dt = (double)(cleanTempos[i].tick - cleanTempos[i - 1].tick) / (double)out.resolution;
        cleanTempos[i].timeUs = cleanTempos[i - 1].timeUs + (int64_t)std::llround(dt * (double)cleanTempos[i - 1].usPerQuarter);
    }
    out.tempos = std::move(cleanTempos);

    // Normalize time signatures
    std::stable_sort(out.timeSigs.begin(), out.timeSigs.end(), [](const TimeSigEv& a, const TimeSigEv& b) {
        return a.tick < b.tick;
    });
    std::vector<TimeSigEv> cleanTs;
    for (const auto& ts : out.timeSigs) {
        if (!cleanTs.empty() && cleanTs.back().tick == ts.tick) cleanTs.back() = ts;
        else cleanTs.push_back(ts);
    }
    if (cleanTs.empty() || cleanTs[0].tick > 0) {
        cleanTs.insert(cleanTs.begin(), { 0, 4, 2 });
    }
    out.timeSigs = std::move(cleanTs);
    return true;
}

inline void WritePhraseList(BinWriter& w, const std::vector<PhraseSpan>& phrases, int64_t mergeGapUs = 0) {
    // Ensure non-overlapping strictly monotonic phrases
    std::vector<PhraseSpan> clean;
    clean.reserve(phrases.size());
    for (auto p : phrases) {
        if (p.endUs <= p.startUs) continue;
        if (!clean.empty() && p.startUs <= clean.back().endUs + mergeGapUs) {
            if (p.endUs > clean.back().endUs) clean.back().endUs = p.endUs;
            continue;
        }
        clean.push_back(p);
    }
    w.WriteInt32((int32_t)clean.size());
    int64_t cur = 0;
    for (const auto& p : clean) {
        w.Write7BitClamped(p.startUs - cur);
        cur = p.startUs;
        w.Write7BitClamped(p.endUs - cur);
        cur = p.endUs;
    }
}

inline std::vector<PhraseSpan> CollectNotePhrases(const MidiTrackData& trk, const ParsedMidi& midi, uint8_t pitch) {
    std::vector<PhraseSpan> out;
    for (const auto& n : trk.notes) {
        if (n.pitch == pitch && n.endTick > n.startTick) {
            out.push_back({ midi.TickToUs(n.startTick), midi.TickToUs(n.endTick) });
        }
    }
    std::sort(out.begin(), out.end(), [](const PhraseSpan& a, const PhraseSpan& b) {
        return a.startUs < b.startUs;
    });
    return out;
}

inline bool TickInRanges(int64_t tick, const std::vector<std::pair<int64_t, int64_t>>& ranges) {
    for (const auto& r : ranges) {
        if (tick >= r.first && tick < r.second) return true;
    }
    return false;
}

inline std::string CleanSectionName(const std::string& raw) {
    std::string s = raw;
    if (s.size() >= 2 && s.front() == '[' && s.back() == ']') s = s.substr(1, s.size() - 2);
    if (s.rfind("prc_", 0) == 0) s = s.substr(4);
    else if (s.rfind("section ", 0) == 0) s = s.substr(8);
    bool cap = true;
    for (char& c : s) {
        if (c == '_') { c = ' '; cap = true; }
        else if (cap) { c = (char)std::toupper((unsigned char)c); cap = false; }
    }
    return s;
}

struct CompileSummary {
    int64_t endTimeUs = 0;
    int avgBpm = 120;
    bool hasGuitar[4] = {};
    bool hasBass[4] = {};
    bool hasDrums[4] = {};
    bool hasVocals = false;
    bool hasPad4[4] = {};
    bool hasPad5[4] = {};
};

inline void BuildFiveFretPayload(const MidiTrackData& trk, const ParsedMidi& midi, int hopoThreshTicks,
                                 std::vector<uint8_t>& outPayload, bool hasDiff[4]) {
    BinWriter w;
    WritePhraseList(w, CollectNotePhrases(trk, midi, 116));        // PowerPhrases (Overdrive)
    WritePhraseList(w, CollectNotePhrases(trk, midi, 103), 10000); // SoloPhrases (merge <10ms touching)
    WritePhraseList(w, CollectNotePhrases(trk, midi, 105));        // FaceOff1
    WritePhraseList(w, CollectNotePhrases(trk, midi, 106));        // FaceOff2
    w.WriteInt32(0); // FretPositions
    w.WriteInt32(0); // ActiveInstrumentEvents

    // Collect tap phrases (SysEx + note 104)
    auto tapRanges = trk.tapPhrases;
    for (const auto& n : trk.notes) {
        if (n.pitch == 104 && n.endTick > n.startTick) tapRanges.push_back({ n.startTick, n.endTick });
    }

    int64_t scaledHopo = (int64_t)std::llround((double)hopoThreshTicks * (double)midi.resolution / 480.0);
    int64_t minSustainTicks = midi.resolution / 3; // ~160 ticks at 480 PPQ

    static const uint8_t basePitch[4] = { 60, 72, 84, 96 }; // Easy, Medium, Hard, Expert
    for (int d = 0; d < 4; d++) {
        uint8_t b = basePitch[d];
        std::vector<std::pair<int64_t, int64_t>> forceHopo, forceStrum;
        struct TickChord {
            uint8_t mask = 0;
            int64_t maxEndTick = 0;
        };
        std::map<int64_t, TickChord> chords;

        for (const auto& n : trk.notes) {
            if (n.pitch >= b && n.pitch <= b + 4) {
                uint8_t laneBit = (uint8_t)(1u << (n.pitch - b + 1)); // Green=0x02 .. Orange=0x20
                auto& ch = chords[n.startTick];
                ch.mask |= laneBit;
                if (n.endTick > ch.maxEndTick) ch.maxEndTick = n.endTick;
            } else if (n.pitch == b + 5) {
                forceHopo.push_back({ n.startTick, std::max(n.endTick, n.startTick + 1) });
            } else if (n.pitch == b + 6) {
                forceStrum.push_back({ n.startTick, std::max(n.endTick, n.startTick + 1) });
            }
        }

        hasDiff[d] = !chords.empty();
        w.WriteInt32((int32_t)chords.size());

        int64_t sustainGapTicks = std::max<int64_t>(1, midi.resolution / 16); // ~30 ticks at 480 PPQ
        int64_t curUs = 0;
        int64_t prevTick = -1000000;
        uint8_t prevMask = 0;
        bool firstNote = true;

        for (auto it = chords.begin(); it != chords.end(); ++it) {
            int64_t tick = it->first;
            const auto& ch = it->second;
            int64_t tUs = midi.TickToUs(tick);
            int64_t deltaUs = tUs - curUs;
            if (deltaUs < 0) deltaUs = 0;
            curUs = tUs;

            int popcnt = __builtin_popcount((unsigned)ch.mask);
            uint8_t style = 0; // 0=Strum, 1=HOPO, 2=Tap
            if (!firstNote) {
                if (TickInRanges(tick, tapRanges)) {
                    style = 2;
                } else {
                    bool fOn = TickInRanges(tick, forceHopo);
                    bool fOff = TickInRanges(tick, forceStrum);
                    bool naturalHopo = (popcnt == 1) && (ch.mask != prevMask) && ((tick - prevTick) <= scaledHopo);
                    if (fOn) style = 1;
                    else if (fOff) style = 0;
                    else if (naturalHopo) style = 1;
                }
            } else if (TickInRanges(tick, tapRanges)) {
                style = 2; // Tap allowed on first note; HOPO (1) is forbidden on first note!
            }

            uint8_t flagsByte = (ch.mask & 0x3Fu) | ((style & 0x03u) << 6);
            int64_t endTick = ch.maxEndTick;
            // Trim sustains cleanly before the next note unless it's a genuine extended sustain
            // (single fret sustained well past a different-fret note).
            auto nextIt = std::next(it);
            if (nextIt != chords.end() && endTick > nextIt->first - sustainGapTicks) {
                int64_t nextTick = nextIt->first;
                uint8_t nextMask = nextIt->second.mask;
                bool allowExtended = (popcnt == 1) && ((ch.mask & nextMask) == 0) &&
                                     (endTick >= nextTick + midi.resolution / 4);
                if (!allowExtended) {
                    endTick = std::max(tick, nextTick - sustainGapTicks);
                }
            }

            int64_t sustainUs = 0;
            if (endTick - tick > minSustainTicks) {
                sustainUs = midi.TickToUs(endTick) - tUs;
                if (sustainUs < 0) sustainUs = 0;
            }

            w.Write7BitClamped(deltaUs);
            w.WriteByte(flagsByte);
            w.Write7BitClamped(sustainUs);

            prevTick = tick;
            prevMask = ch.mask;
            firstNote = false;
        }
    }
    outPayload = std::move(w.buf);
}

inline void BuildFourLaneDrumsPayload(const MidiTrackData& trk, const ParsedMidi& midi,
                                      std::vector<uint8_t>& outPayload, bool hasDiff[4]) {
    BinWriter w;
    WritePhraseList(w, CollectNotePhrases(trk, midi, 116)); // PowerPhrases (Overdrive)
    WritePhraseList(w, CollectNotePhrases(trk, midi, 103)); // SoloPhrases
    WritePhraseList(w, CollectNotePhrases(trk, midi, 126)); // SingleLanes
    WritePhraseList(w, CollectNotePhrases(trk, midi, 127)); // DoubleLanes
    // Drum fills / activations: notes 120..124
    WritePhraseList(w, CollectNotePhrases(trk, midi, 120)); // Activations
    WritePhraseList(w, {}); // DiscoFlips
    WritePhraseList(w, CollectNotePhrases(trk, midi, 105)); // FaceOff1
    WritePhraseList(w, CollectNotePhrases(trk, midi, 106)); // FaceOff2
    w.WriteInt32(0); // BodyAnimations
    w.WriteInt32(0); // LegAnimations
    w.WriteInt32(0); // HihatAnimations

    // Pro Drums tom markers: 110=Yellow Tom, 111=Blue Tom, 112=Green Tom
    std::vector<std::pair<int64_t, int64_t>> yTom, bTom, gTom;
    for (const auto& n : trk.notes) {
        int64_t endT = std::max(n.endTick, n.startTick + 1);
        if (n.pitch == 110) yTom.push_back({ n.startTick, endT });
        else if (n.pitch == 111) bTom.push_back({ n.startTick, endT });
        else if (n.pitch == 112) gTom.push_back({ n.startTick, endT });
    }

    static const uint8_t basePitch[4] = { 60, 72, 84, 96 };
    std::vector<std::pair<int64_t, uint8_t>> expertFlags; // (timeUs, DrumFlags)

    for (int d = 0; d < 4; d++) {
        uint8_t b = basePitch[d];
        struct DrumTick {
            uint8_t lanes = 0;
            uint8_t dynamics = 0;
            uint8_t flags = 0;
        };
        std::map<int64_t, DrumTick> notes;

        for (const auto& n : trk.notes) {
            if (n.pitch >= b && n.pitch <= b + 4) {
                auto& dn = notes[n.startTick];
                int lane = n.pitch - b;
                if (lane == 0) {
                    dn.lanes |= 0x01; // Kick
                } else if (lane == 1) {
                    dn.lanes |= 0x02; // Snare
                    if (n.velocity >= 120) dn.dynamics |= 0x01;
                    else if (n.velocity <= 40) dn.dynamics |= 0x10;
                } else if (lane == 2) {
                    dn.lanes |= TickInRanges(n.startTick, yTom) ? 0x04 : 0x20;
                    if (n.velocity >= 120) dn.dynamics |= 0x02;
                    else if (n.velocity <= 40) dn.dynamics |= 0x20;
                } else if (lane == 3) {
                    dn.lanes |= TickInRanges(n.startTick, bTom) ? 0x08 : 0x40;
                    if (n.velocity >= 120) dn.dynamics |= 0x04;
                    else if (n.velocity <= 40) dn.dynamics |= 0x40;
                } else if (lane == 4) {
                    dn.lanes |= TickInRanges(n.startTick, gTom) ? 0x10 : 0x80;
                    if (n.velocity >= 120) dn.dynamics |= 0x08;
                    else if (n.velocity <= 40) dn.dynamics |= 0x80;
                }
            } else if (d == 3 && n.pitch == 95) {
                // Expert+ double-kick note
                auto& dn = notes[n.startTick];
                dn.lanes |= 0x01;
                dn.flags |= 0x01; // DrumFlags::PlusKickOnly
            }
        }

        hasDiff[d] = !notes.empty();
        w.WriteInt32((int32_t)notes.size());
        int64_t curUs = 0;
        for (const auto& [tick, dn] : notes) {
            int64_t tUs = midi.TickToUs(tick);
            int64_t deltaUs = tUs - curUs;
            if (deltaUs < 0) deltaUs = 0;
            curUs = tUs;
            w.Write7BitClamped(deltaUs);
            w.WriteByte(dn.lanes);
            w.WriteByte(dn.dynamics);
            if (d == 3 && dn.flags != 0) {
                expertFlags.push_back({ curUs, dn.flags });
            }
        }
    }

    // Expert DrumFlags list
    w.WriteInt32((int32_t)expertFlags.size());
    int64_t curFlagUs = 0;
    for (const auto& [tUs, fl] : expertFlags) {
        w.Write7BitClamped(tUs - curFlagUs);
        curFlagUs = tUs;
        w.WriteByte(fl);
    }

    outPayload = std::move(w.buf);
}

inline void BuildLeadVocalsPayload(const MidiTrackData& trk, const ParsedMidi& midi,
                                   std::vector<uint8_t>& outPayload, bool& hasVocals) {
    // Collect pitch notes 36..84
    std::vector<RawNote> pitchNotes;
    std::vector<int64_t> percPlay, percSound;
    for (const auto& n : trk.notes) {
        if (n.pitch >= 36 && n.pitch <= 84 && n.endTick > n.startTick) pitchNotes.push_back(n);
        else if (n.pitch == 96) percPlay.push_back(midi.TickToUs(n.startTick));
        else if (n.pitch == 97) percSound.push_back(midi.TickToUs(n.startTick));
    }
    std::sort(pitchNotes.begin(), pitchNotes.end(), [](const RawNote& a, const RawNote& b) {
        return a.startTick < b.startTick;
    });
    std::sort(percPlay.begin(), percPlay.end());
    std::sort(percSound.begin(), percSound.end());

    if (pitchNotes.empty()) {
        hasVocals = false;
        outPayload.clear();
        return;
    }
    hasVocals = true;

    // Helper: convert Latin-1 bytes to UTF-8 if not already valid UTF-8
    auto toUtf8 = [](const std::string& in) -> std::string {
        // Check if valid UTF-8 first
        bool validUtf8 = true;
        for (size_t i = 0; i < in.size(); ) {
            unsigned char c = (unsigned char)in[i];
            if (c < 0x80) { i++; continue; }
            int need = 0;
            if ((c & 0xE0) == 0xC0 && c >= 0xC2) need = 1;
            else if ((c & 0xF0) == 0xE0) need = 2;
            else if ((c & 0xF8) == 0xF0 && c <= 0xF4) need = 3;
            else { validUtf8 = false; break; }
            if (i + need >= in.size()) { validUtf8 = false; break; }
            for (int k = 1; k <= need; k++) {
                if (((unsigned char)in[i + k] & 0xC0) != 0x80) { validUtf8 = false; break; }
            }
            if (!validUtf8) break;
            i += need + 1;
        }
        if (validUtf8) return in;
        std::string out;
        out.reserve(in.size() + 8);
        for (unsigned char c : in) {
            if (c < 0x80) out.push_back((char)c);
            else {
                out.push_back((char)(0xC0 | (c >> 6)));
                out.push_back((char)(0x80 | (c & 0x3F)));
            }
        }
        return out;
    };

    // Collect lyrics (from both Lyric meta 0x05 and non-bracket Text meta 0x01)
    std::map<int64_t, std::string> lyricByTick;
    for (const auto& l : trk.lyrics) {
        if (!l.text.empty() && l.text[0] != '[') lyricByTick[l.tick] = toUtf8(l.text);
    }
    for (const auto& l : trk.texts) {
        if (!l.text.empty() && l.text[0] != '[' && lyricByTick.find(l.tick) == lyricByTick.end()) {
            lyricByTick[l.tick] = toUtf8(l.text);
        }
    }

    auto odPhrases = CollectNotePhrases(trk, midi, 116);
    auto vPhrasesRaw = CollectNotePhrases(trk, midi, 105);
    if (vPhrasesRaw.empty()) vPhrasesRaw = CollectNotePhrases(trk, midi, 106);

    // Clean vocal phrases & assign VocalPhraseType (0=Vocal, 1=PoweredVocal, 2=Percussion)
    struct VPhrase { int64_t startUs, endUs; uint8_t type; };
    std::vector<VPhrase> vPhrases;
    for (const auto& p : vPhrasesRaw) {
        if (p.endUs <= p.startUs) continue;
        if (!vPhrases.empty() && p.startUs < vPhrases.back().endUs) continue;
        uint8_t pt = 0;
        for (const auto& od : odPhrases) {
            if (od.startUs < p.endUs && od.endUs > p.startUs) { pt = 1; break; }
        }
        // Check if phrase has only percussion and no pitch notes
        bool hasSing = false, hasPerc = false;
        for (const auto& n : pitchNotes) {
            int64_t s = midi.TickToUs(n.startTick);
            if (s >= p.startUs && s < p.endUs) { hasSing = true; break; }
        }
        if (!hasSing) {
            for (int64_t t : percPlay) {
                if (t >= p.startUs && t < p.endUs) { hasPerc = true; break; }
            }
            if (hasPerc) pt = 2;
        }
        vPhrases.push_back({ p.startUs, p.endUs, pt });
    }

    BinWriter w;
    // VocalPhrases_1
    w.WriteInt32((int32_t)vPhrases.size());
    int64_t cur = 0;
    for (const auto& p : vPhrases) {
        w.Write7BitClamped(p.startUs - cur); cur = p.startUs;
        w.Write7BitClamped(p.endUs - cur); cur = p.endUs;
        w.WriteByte(p.type);
    }
    // VocalPhrases_2 (empty)
    w.WriteInt32(0);
    // RangeShifts, LyricShifts, PowerWindows, PowerPhrases
    w.WriteInt32(0);
    w.WriteInt32(0);
    w.WriteInt32(0);
    WritePhraseList(w, odPhrases);
    w.WriteInt32(0); // TuningInMidiCents

    // Helper: find phrase index containing timeUs (-1 if none)
    auto findPhraseIdx = [&](int64_t tUs) -> int {
        for (size_t pi = 0; pi < vPhrases.size(); pi++) {
            if (tUs >= vPhrases[pi].startUs && tUs < vPhrases[pi].endUs) return (int)pi;
        }
        return -1;
    };

    // Build Lyrics & NoteSpline for Lead VocalPart (1 part)
    std::vector<std::pair<int64_t, std::string>> outLyrics;
    std::vector<std::pair<int64_t, uint8_t>> spline;
    int prevPhraseIdx = -2;

    for (size_t i = 0; i < pitchNotes.size(); i++) {
        const auto& n = pitchNotes[i];
        int64_t sUs = midi.TickToUs(n.startTick);
        int64_t eUs = midi.TickToUs(n.endTick);
        if (eUs <= sUs) eUs = sUs + 50000;

        // Match lyric at exact tick or within +-15 ticks tolerance
        std::string lyr;
        auto it = lyricByTick.find(n.startTick);
        if (it == lyricByTick.end()) {
            auto lb = lyricByTick.lower_bound(n.startTick - 15);
            if (lb != lyricByTick.end() && lb->first <= n.startTick + 15) {
                it = lb;
            }
        }
        if (it != lyricByTick.end()) {
            lyr = it->second;
            lyricByTick.erase(it);
        }

        // Trim leading/trailing ASCII whitespace
        while (!lyr.empty() && (lyr.front() == ' ' || lyr.front() == '\t' || lyr.front() == '\r' || lyr.front() == '\n'))
            lyr.erase(lyr.begin());
        while (!lyr.empty() && (lyr.back() == ' ' || lyr.back() == '\t' || lyr.back() == '\r' || lyr.back() == '\n'))
            lyr.pop_back();

        // Parse & strip RB3 vocal control suffixes (#, ^, * = talkie/unpitched; $, %, / = hidden/range/line-break)
        bool isTalkie = false;
        bool stripped = true;
        while (stripped && !lyr.empty()) {
            stripped = false;
            char c = lyr.back();
            if (c == '#' || c == '^' || c == '*') {
                isTalkie = true;
                lyr.pop_back();
                stripped = true;
            } else if (c == '$' || c == '%' || c == '/') {
                lyr.pop_back();
                stripped = true;
            }
        }
        // Also strip leading '/' or '$' if present
        while (!lyr.empty() && (lyr.front() == '/' || lyr.front() == '$')) lyr.erase(lyr.begin());

        // Replace RB3 non-breaking space '§' (UTF-8 0xC2 0xA7) and '_' with space;
        // strip stray '/' unless between two alphanumeric characters (e.g. "AC/DC", "24/7")
        {
            std::string cleaned;
            cleaned.reserve(lyr.size());
            for (size_t k = 0; k < lyr.size(); k++) {
                if (k + 1 < lyr.size() && (unsigned char)lyr[k] == 0xC2 && (unsigned char)lyr[k + 1] == 0xA7) {
                    cleaned.push_back(' ');
                    k++;
                } else if (lyr[k] == '_') {
                    cleaned.push_back(' ');
                } else if (lyr[k] == '/') {
                    bool prevAlnum = (k > 0) && std::isalnum((unsigned char)lyr[k - 1]);
                    bool nextAlnum = (k + 1 < lyr.size()) && std::isalnum((unsigned char)lyr[k + 1]);
                    if (prevAlnum && nextAlnum) cleaned.push_back('/');
                } else {
                    cleaned.push_back(lyr[k]);
                }
            }
            lyr = std::move(cleaned);
        }

        // Slide ('+') continuation: Stage Tour links slides via consecutive VocalState.On points in NoteSpline
        // so all segments of the slide share ONE SyllableMetadata (keeping lyrics 1-to-1 in sync!).
        int curPhraseIdx = findPhraseIdx(sUs);
        bool samePhrase = (!spline.empty() && curPhraseIdx >= 0 && curPhraseIdx == prevPhraseIdx);
        bool isSlide = ((lyr == "+") || lyr.empty()) && samePhrase;
        if (lyr == "+") lyr.clear();

        if (!isSlide) {
            // Ensure every non-slide note emits a lyric entry (never leave an orphan SyllableMetadata)
            int64_t lyrUs = sUs;
            if (!outLyrics.empty() && lyrUs < outLyrics.back().first) lyrUs = outLyrics.back().first;
            outLyrics.push_back({ lyrUs, lyr.empty() ? " " : lyr });
        }

        uint8_t pVal = isTalkie ? 0 : n.pitch;
        if (!spline.empty() && sUs < spline.back().first) sUs = spline.back().first;
        if (eUs < sUs) eUs = sUs;

        if (isSlide && !spline.empty()) {
            // Connect slide directly from the previous note's end point (even across RB3's 20-60 tick gap!):
            // Mark previous endpoint as VocalState.On (bit 7 = 1) so Stage Tour sets IsLastNoteOfAGroup=false
            // and glides smoothly into the new pitch without closing or creating a new SyllableMetadata.
            if (spline.back().first == sUs) {
                spline.back().second = (uint8_t)(pVal | 0x80u);
            } else {
                spline.back().second |= 0x80u;
                spline.push_back({ sUs, (uint8_t)(pVal | 0x80u) });
            }
        } else {
            spline.push_back({ sUs, (uint8_t)(pVal | 0x80u) }); // VocalState.On -> bit 7 = 1
        }
        spline.push_back({ eUs, (uint8_t)(pVal & 0x7Fu) });     // VocalState.Off -> bit 7 = 0
        prevPhraseIdx = curPhraseIdx;
    }

    // Write Lyrics
    w.WriteInt32((int32_t)outLyrics.size());
    cur = 0;
    for (const auto& [tUs, txt] : outLyrics) {
        w.Write7BitClamped(tUs - cur); cur = tUs;
        w.WriteString(txt);
    }
    // Write NoteSpline
    w.WriteInt32((int32_t)spline.size());
    cur = 0;
    for (const auto& [tUs, raw] : spline) {
        w.Write7BitClamped(tUs - cur); cur = tUs;
        w.WriteByte(raw);
    }

    // PlayablePercussion & SoundOnlyPercussion
    w.WriteInt32((int32_t)percPlay.size());
    cur = 0;
    for (int64_t tUs : percPlay) { w.Write7BitClamped(tUs - cur); cur = tUs; }

    w.WriteInt32((int32_t)percSound.size());
    cur = 0;
    for (int64_t tUs : percSound) { w.Write7BitClamped(tUs - cur); cur = tUs; }

    // KeySignatureChanges
    w.WriteInt32(0);

    outPayload = std::move(w.buf);
}

inline void BuildPadFromFiveFret(const MidiTrackData& trk, const ParsedMidi& midi, int numLanes,
                                 std::vector<uint8_t>& outPayload, bool hasDiff[4]) {
    BinWriter w;
    WritePhraseList(w, CollectNotePhrases(trk, midi, 116)); // PowerPhrases
    WritePhraseList(w, CollectNotePhrases(trk, midi, 103)); // SoloPhrases

    int64_t minSustainTicks = midi.resolution / 3;
    static const uint8_t basePitch[4] = { 60, 72, 84, 96 };
    for (int d = 0; d < 4; d++) {
        uint8_t b = basePitch[d];
        struct PadChord { uint8_t mask = 0; int64_t maxEnd = 0; };
        std::map<int64_t, PadChord> chords;
        for (const auto& n : trk.notes) {
            if (n.pitch >= b && n.pitch <= b + 4) {
                int lane = n.pitch - b; // 0..4
                if (numLanes == 4 && lane == 4) lane = 3; // fold orange onto lane 4
                auto& c = chords[n.startTick];
                c.mask |= (uint8_t)(1u << lane);
                if (n.endTick > c.maxEnd) c.maxEnd = n.endTick;
            }
        }
        hasDiff[d] = !chords.empty();
        w.WriteInt32((int32_t)chords.size());
        int64_t curUs = 0;
        for (const auto& [tick, c] : chords) {
            int64_t tUs = midi.TickToUs(tick);
            int64_t deltaUs = tUs - curUs;
            if (deltaUs < 0) deltaUs = 0;
            curUs = tUs;
            int64_t susUs = 0;
            if (c.maxEnd - tick > minSustainTicks) {
                susUs = midi.TickToUs(c.maxEnd) - tUs;
                if (susUs < 0) susUs = 0;
            }
            w.Write7BitClamped(deltaUs);
            w.WriteByte(c.mask);
            w.Write7BitClamped(susUs);
        }
    }
    outPayload = std::move(w.buf);
}

inline bool CompileToSongFile(const uint8_t* midiBytes, size_t midiLen,
                              const Dta::SongMeta& meta,
                              const std::vector<uint8_t>& albumArtPng,
                              int64_t audioDurationMs,
                              std::vector<uint8_t>& songFileOut,
                              CompileSummary& summaryOut) {
    ParsedMidi midi;
    if (!ParseSmf(midiBytes, midiLen, midi)) return false;

    summaryOut = {};
    summaryOut.avgBpm = midi.GetAvgBpm();

    // Determine song end time
    int64_t endUs = midi.TickToUs(midi.maxTick);
    if (auto it = midi.tracks.find("EVENTS"); it != midi.tracks.end()) {
        for (const auto& tx : it->second.texts) {
            if (tx.text == "[end]") {
                int64_t e = midi.TickToUs(tx.tick);
                if (e > 0) endUs = e;
            }
        }
    }
    if (audioDurationMs > 0 && audioDurationMs * 1000LL > endUs) {
        endUs = audioDurationMs * 1000LL;
    }
    if (endUs < 1000000LL) endUs = 1000000LL;
    summaryOut.endTimeUs = endUs;

    // 1. Build SyncTrack payload
    BinWriter syncW;
    syncW.WriteInt32((int32_t)midi.tempos.size());
    int64_t prevTick = 0;
    for (const auto& t : midi.tempos) {
        syncW.Write7BitClamped(t.tick - prevTick);
        prevTick = t.tick;
        syncW.WriteInt32(t.usPerQuarter);
    }
    syncW.WriteInt32((int32_t)midi.timeSigs.size());
    prevTick = 0;
    for (const auto& ts : midi.timeSigs) {
        syncW.Write7BitClamped(ts.tick - prevTick);
        prevTick = ts.tick;
        syncW.WriteByte(ts.num);
        syncW.WriteByte(ts.denomExp);
    }

    // 2. Build BeatMap payload
    BinWriter beatW;
    std::vector<std::pair<int64_t, uint8_t>> beats;
    if (auto it = midi.tracks.find("BEAT"); it != midi.tracks.end() && !it->second.notes.empty()) {
        for (const auto& n : it->second.notes) {
            if (n.pitch == 12) beats.push_back({ midi.TickToUs(n.startTick), 0 }); // Measure
            else if (n.pitch == 13) beats.push_back({ midi.TickToUs(n.startTick), 1 }); // Strong
        }
        std::sort(beats.begin(), beats.end());
    } else {
        // Auto-generate from SyncTrack
        int64_t tick = 0;
        size_t tsIdx = 0;
        while (midi.TickToUs(tick) < endUs) {
            while (tsIdx + 1 < midi.timeSigs.size() && midi.timeSigs[tsIdx + 1].tick <= tick) tsIdx++;
            int num = std::max(1, (int)midi.timeSigs[tsIdx].num);
            int denom = 1 << std::min(5, (int)midi.timeSigs[tsIdx].denomExp);
            int64_t beatTicks = std::max<int64_t>(1, (midi.resolution * 4LL) / denom);
            for (int b = 0; b < num && midi.TickToUs(tick) < endUs; b++) {
                beats.push_back({ midi.TickToUs(tick), (uint8_t)(b == 0 ? 0 : 1) });
                tick += beatTicks;
            }
        }
    }
    if (!beats.empty()) {
        beatW.WriteInt32((int32_t)beats.size());
        int64_t curUs = 0;
        for (const auto& [tUs, bt] : beats) {
            beatW.Write7BitClamped(tUs - curUs);
            curUs = tUs;
            beatW.WriteByte(bt);
        }
    }

    // 3. Build Sections payload
    BinWriter secW;
    std::vector<std::pair<int64_t, std::string>> secs;
    if (auto it = midi.tracks.find("EVENTS"); it != midi.tracks.end()) {
        for (const auto& tx : it->second.texts) {
            if (tx.text.rfind("[prc_", 0) == 0 || tx.text.rfind("[section ", 0) == 0) {
                secs.push_back({ midi.TickToUs(tx.tick), CleanSectionName(tx.text) });
            }
        }
        std::sort(secs.begin(), secs.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    if (!secs.empty()) {
        secW.WriteInt32((int32_t)secs.size());
        int64_t curUs = 0;
        for (const auto& [tUs, nm] : secs) {
            secW.Write7BitClamped(tUs - curUs);
            curUs = tUs;
            secW.WriteString(nm);
        }
    }

    // 4. VenueTrack (empty is completely valid)
    std::vector<uint8_t> venuePayload;

    // 5. FiveFretGuitar
    std::vector<uint8_t> guitarPayload;
    const MidiTrackData* gtrTrk = nullptr;
    if (auto it = midi.tracks.find("PART GUITAR"); it != midi.tracks.end()) {
        gtrTrk = &it->second;
        BuildFiveFretPayload(*gtrTrk, midi, meta.hopoThreshold, guitarPayload, summaryOut.hasGuitar);
        if (!summaryOut.hasGuitar[0] && !summaryOut.hasGuitar[1] && !summaryOut.hasGuitar[2] && !summaryOut.hasGuitar[3]) {
            guitarPayload.clear();
            gtrTrk = nullptr;
        }
    }

    // 6. FiveFretRhythm (RB3 PART BASS, fallback PART RHYTHM)
    std::vector<uint8_t> bassPayload;
    const MidiTrackData* bassTrk = nullptr;
    if (auto it = midi.tracks.find("PART BASS"); it != midi.tracks.end()) bassTrk = &it->second;
    else if (auto it = midi.tracks.find("PART RHYTHM"); it != midi.tracks.end()) bassTrk = &it->second;
    if (bassTrk) {
        BuildFiveFretPayload(*bassTrk, midi, meta.hopoThreshold, bassPayload, summaryOut.hasBass);
        if (!summaryOut.hasBass[0] && !summaryOut.hasBass[1] && !summaryOut.hasBass[2] && !summaryOut.hasBass[3]) {
            bassPayload.clear();
            bassTrk = nullptr;
        }
    }

    // 7. FourLaneDrums
    std::vector<uint8_t> drumsPayload;
    if (auto it = midi.tracks.find("PART DRUMS"); it != midi.tracks.end()) {
        BuildFourLaneDrumsPayload(it->second, midi, drumsPayload, summaryOut.hasDrums);
        if (!summaryOut.hasDrums[0] && !summaryOut.hasDrums[1] && !summaryOut.hasDrums[2] && !summaryOut.hasDrums[3]) {
            drumsPayload.clear();
        }
    }

    // 8. LeadVocals
    std::vector<uint8_t> vocalsPayload;
    if (auto it = midi.tracks.find("PART VOCALS"); it != midi.tracks.end()) {
        BuildLeadVocalsPayload(it->second, midi, vocalsPayload, summaryOut.hasVocals);
    }

    // 9 & 10. FourLanePad & FiveLanePad (auto-mapped from Guitar or Bass)
    std::vector<uint8_t> pad4Payload, pad5Payload;
    const MidiTrackData* padSrc = gtrTrk ? gtrTrk : bassTrk;
    if (padSrc) {
        BuildPadFromFiveFret(*padSrc, midi, 4, pad4Payload, summaryOut.hasPad4);
        BuildPadFromFiveFret(*padSrc, midi, 5, pad5Payload, summaryOut.hasPad5);
    }

    // Assemble STct chart binary
    BinWriter chartW;
    chartW.WriteInt32(0x74635453); // "STct"
    chartW.WriteInt32(0x018E6AED); // FILE_VERSION
    chartW.WriteInt32(midi.resolution);
    chartW.WriteInt64(endUs);
    chartW.WriteTrackChunk(syncW.buf);
    chartW.WriteTrackChunk(beatW.buf);
    chartW.WriteTrackChunk(secW.buf);
    chartW.WriteTrackChunk(venuePayload);
    chartW.WriteTrackChunk(guitarPayload);
    chartW.WriteTrackChunk(bassPayload);
    chartW.WriteTrackChunk(drumsPayload);
    chartW.WriteTrackChunk(vocalsPayload);
    chartW.WriteTrackChunk(pad4Payload);
    chartW.WriteTrackChunk(pad5Payload);

    // Minimal valid silent LipSync ("STlp" v0x018DD169) with 1 silent frame so
    // LipSyncController.ChartUpdate() never throws ArgumentOutOfRangeException.
    BinWriter lipW;
    lipW.WriteInt32(0x706c5453); // "STlp"
    lipW.WriteInt32(0x018DD169); // VERSION
    lipW.WriteInt32(1);          // 1 frame
    lipW.Write7Bit(0);           // deltaUs = 0
    lipW.WriteByte(0xFF);        // viseme = -1 (none/silent)
    lipW.WriteByte(0);           // weight = 0.0f

    // Wrap in SongFile ("STSG" v0x018DD169)
    const int64_t hdrSize = 56;
    int64_t artPos = albumArtPng.empty() ? 0 : hdrSize;
    int64_t artLen = (int64_t)albumArtPng.size();
    int64_t chartPos = hdrSize + artLen;
    int64_t chartLen = (int64_t)chartW.buf.size();
    int64_t lipPos = chartPos + chartLen;
    int64_t lipLen = (int64_t)lipW.buf.size();

    BinWriter sg;
    sg.WriteInt32(0x47535453); // "STSG"
    sg.WriteInt32(0x018DD169); // VERSION
    sg.WriteInt64(artPos);   sg.WriteInt64(artLen);
    sg.WriteInt64(chartPos); sg.WriteInt64(chartLen);
    sg.WriteInt64(lipPos);   sg.WriteInt64(lipLen);
    if (!albumArtPng.empty()) sg.buf.insert(sg.buf.end(), albumArtPng.begin(), albumArtPng.end());
    sg.buf.insert(sg.buf.end(), chartW.buf.begin(), chartW.buf.end());
    sg.buf.insert(sg.buf.end(), lipW.buf.begin(), lipW.buf.end());

    songFileOut = std::move(sg.buf);
    return true;
}

}
