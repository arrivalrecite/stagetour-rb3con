#pragma once
#include <string>
#include <vector>
#include <cstdint>
#include <cstdlib>
#include <cctype>
#include <algorithm>

namespace Dta {

struct Node {
    enum Type { List, String, Symbol, Number } type = Symbol;
    std::string text;
    double number = 0.0;
    std::vector<Node> children;

    const Node* Find(const char* key) const {
        if (type != List) return nullptr;
        for (const auto& ch : children) {
            if (ch.type == List && !ch.children.empty() && ch.children[0].text == key) {
                return &ch;
            }
        }
        return nullptr;
    }

    std::string GetString(const char* key, const std::string& def = "") const {
        const Node* n = Find(key);
        if (!n || n->children.size() < 2) return def;
        return n->children[1].text;
    }

    int64_t GetInt(const char* key, int64_t def = 0) const {
        const Node* n = Find(key);
        if (!n || n->children.size() < 2) return def;
        if (n->children[1].type == Number) return (int64_t)n->children[1].number;
        return std::strtoll(n->children[1].text.c_str(), nullptr, 10);
    }

    bool GetBool(const char* key, bool def = false) const {
        const Node* n = Find(key);
        if (!n || n->children.size() < 2) return def;
        const std::string& t = n->children[1].text;
        if (t == "TRUE" || t == "true" || t == "1") return true;
        if (t == "FALSE" || t == "false" || t == "0") return false;
        return def;
    }
};

inline std::string Latin1ToUtf8(const std::string& s) {
    // If already valid UTF-8, keep as-is; otherwise convert Latin-1 bytes >= 0x80 to UTF-8
    bool validUtf8 = true;
    for (size_t i = 0; i < s.size(); ) {
        uint8_t c = (uint8_t)s[i];
        if (c < 0x80) { i++; }
        else if ((c & 0xE0) == 0xC0 && i + 1 < s.size() && ((uint8_t)s[i+1] & 0xC0) == 0x80) { i += 2; }
        else if ((c & 0xF0) == 0xE0 && i + 2 < s.size() && ((uint8_t)s[i+1] & 0xC0) == 0x80 && ((uint8_t)s[i+2] & 0xC0) == 0x80) { i += 3; }
        else { validUtf8 = false; break; }
    }
    if (validUtf8) return s;
    std::string out;
    out.reserve(s.size() + 16);
    for (uint8_t c : s) {
        if (c < 0x80) out.push_back((char)c);
        else {
            out.push_back((char)(0xC0 | (c >> 6)));
            out.push_back((char)(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

class Parser {
    const char* p;
    const char* end;

    void SkipWs() {
        while (p < end) {
            if ((unsigned char)*p <= ' ') { p++; continue; }
            if (*p == ';') {
                while (p < end && *p != '\n') p++;
                continue;
            }
            if (*p == '/' && p + 1 < end && p[1] == '*') {
                p += 2;
                while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
                if (p + 1 < end) p += 2;
                continue;
            }
            break;
        }
    }

    Node ParseOne() {
        SkipWs();
        Node n{};
        if (p >= end) return n;
        if (*p == '(' || *p == '{') {
            char closeCh = (*p == '(') ? ')' : '}';
            p++;
            n.type = Node::List;
            while (true) {
                SkipWs();
                if (p >= end) break;
                if (*p == closeCh) { p++; break; }
                n.children.push_back(ParseOne());
            }
            return n;
        }
        if (*p == '"' || *p == '\'') {
            char q = *p++;
            n.type = (q == '"') ? Node::String : Node::Symbol;
            std::string raw;
            while (p < end && *p != q) {
                if (*p == '\\' && p + 1 < end) {
                    p++;
                    if (*p == 'n') raw.push_back('\n');
                    else if (*p == 't') raw.push_back('\t');
                    else raw.push_back(*p);
                    p++;
                } else {
                    raw.push_back(*p++);
                }
            }
            if (p < end && *p == q) p++;
            n.text = Latin1ToUtf8(raw);
            return n;
        }
        const char* start = p;
        while (p < end && (unsigned char)*p > ' ' && *p != '(' && *p != ')' && *p != '{' && *p != '}' && *p != ';') {
            p++;
        }
        std::string tok(start, p - start);
        char* numEnd = nullptr;
        double val = std::strtod(tok.c_str(), &numEnd);
        if (numEnd && *numEnd == '\0' && !tok.empty() && (std::isdigit((unsigned char)tok[0]) || tok[0] == '-' || tok[0] == '.' || tok[0] == '+')) {
            n.type = Node::Number;
            n.number = val;
            n.text = tok;
        } else {
            n.type = Node::Symbol;
            n.text = tok;
        }
        return n;
    }

public:
    Parser(const char* data, size_t len) : p(data), end(data + len) {
        if (len >= 3 && (uint8_t)data[0] == 0xEF && (uint8_t)data[1] == 0xBB && (uint8_t)data[2] == 0xBF) {
            p += 3; // skip UTF-8 BOM
        }
    }

    std::vector<Node> ParseAll() {
        std::vector<Node> out;
        while (true) {
            SkipWs();
            if (p >= end) break;
            if (*p == ')' || *p == '}') { p++; continue; }
            out.push_back(ParseOne());
        }
        return out;
    }
};

struct SongMeta {
    std::string shortName;
    std::string name;
    std::string artist;
    std::string album;
    std::string genre;
    std::string subGenre;
    std::string author;
    std::string songBasePath; // e.g. "songs/entersandman/entersandman"
    std::string midiPath;     // e.g. "songs/entersandman/entersandman.mid"
    std::string moggPath;     // e.g. "songs/entersandman/entersandman.mogg"
    std::string artPath;      // e.g. "songs/entersandman/gen/entersandman_keep.png_xbox"
    int year = 0;
    int albumTrack = 0;
    int64_t songLengthMs = 0;
    int64_t previewStartMs = 0;
    int64_t previewEndMs = 0;
    bool master = true;
    int vocalGender = 0; // 0=None, 1=Male, 2=Female
    int hopoThreshold = 170;

    int rankBand = 0;
    int rankGuitar = 0;
    int rankBass = 0;
    int rankDrum = 0;
    int rankVocals = 0;
    int rankKeys = 0;

    std::vector<int> chDrum;
    std::vector<int> chBass;
    std::vector<int> chGuitar;
    std::vector<int> chVocals;
    std::vector<int> chKeys;
    std::vector<int> chCrowd;
    std::vector<float> pans;
    std::vector<float> vols;
};

inline void ExtractInts(const Node& n, std::vector<int>& out) {
    if (n.type == Node::Number) {
        out.push_back((int)n.number);
    } else if (n.type == Node::List) {
        for (const auto& c : n.children) ExtractInts(c, out);
    }
}

inline std::string MapGenre(const std::string& g) {
    if (g == "metal") return "Metal";
    if (g == "rock") return "Rock";
    if (g == "classicrock") return "Classic Rock";
    if (g == "alternative") return "Alternative";
    if (g == "indierock") return "Indie Rock";
    if (g == "punk") return "Punk";
    if (g == "poprock") return "Pop-Rock";
    if (g == "popdanceelectronic") return "Pop/Dance/Electronic";
    if (g == "prog") return "Prog";
    if (g == "southernrock") return "Southern Rock";
    if (g == "numetal") return "Nu-Metal";
    if (g == "grunge") return "Grunge";
    if (g == "emo") return "Emo";
    if (g == "blues") return "Blues";
    if (g == "country") return "Country";
    if (g == "hiphoprap") return "Hip-Hop/Rap";
    if (g == "rbsoulfunk") return "R&B/Soul/Funk";
    if (g == "reggaeska") return "Reggae/Ska";
    if (g == "glam") return "Glam";
    if (g == "newwave") return "New Wave";
    if (g == "jazz") return "Jazz";
    if (g == "classical") return "Classical";
    if (g == "latin") return "Latin";
    if (g == "fusion") return "Fusion";
    if (g == "novelty") return "Novelty";
    if (g.empty()) return "Rock";
    std::string out = g;
    out[0] = (char)std::toupper((unsigned char)out[0]);
    return out;
}

inline std::vector<SongMeta> ParseSongsDta(const char* data, size_t len) {
    Parser parser(data, len);
    auto roots = parser.ParseAll();
    std::vector<SongMeta> result;

    for (const auto& entry : roots) {
        if (entry.type != Node::List || entry.children.empty()) continue;
        const Node* songNode = entry.Find("song");
        if (!songNode) continue;

        SongMeta m{};
        m.shortName = entry.children[0].text;
        m.name = entry.GetString("name", m.shortName);
        m.artist = entry.GetString("artist", "Unknown Artist");
        m.album = entry.GetString("album_name", "");
        m.genre = MapGenre(entry.GetString("genre", "rock"));
        m.subGenre = entry.GetString("sub_genre", "");
        m.author = entry.GetString("author", "RB3 Custom");
        m.year = (int)entry.GetInt("year_released", 0);
        if (m.year == 0) m.year = (int)entry.GetInt("year_recorded", 0);
        if (m.year == 0) {
            std::string dec = entry.GetString("decade", "");
            if (dec == "the60s") m.year = 1965;
            else if (dec == "the70s") m.year = 1975;
            else if (dec == "the80s") m.year = 1985;
            else if (dec == "the90s") m.year = 1995;
            else if (dec == "the00s") m.year = 2005;
            else if (dec == "the10s") m.year = 2015;
            else if (dec == "the20s") m.year = 2020;
        }
        m.albumTrack = (int)entry.GetInt("album_track_number", 0);
        m.songLengthMs = entry.GetInt("song_length", 0);
        m.master = entry.GetBool("master", true);
        m.hopoThreshold = (int)songNode->GetInt("hopo_threshold", 170);

        std::string vg = entry.GetString("vocal_gender", "");
        if (vg == "male") m.vocalGender = 1;
        else if (vg == "female") m.vocalGender = 2;

        if (const Node* prev = entry.Find("preview")) {
            if (prev->children.size() >= 3) {
                m.previewStartMs = (int64_t)prev->children[1].number;
                m.previewEndMs = (int64_t)prev->children[2].number;
            }
        }
        if (const Node* rk = entry.Find("rank")) {
            m.rankBand = (int)rk->GetInt("band", 0);
            m.rankGuitar = (int)rk->GetInt("guitar", 0);
            m.rankBass = (int)rk->GetInt("bass", 0);
            m.rankDrum = (int)rk->GetInt("drum", 0);
            m.rankVocals = (int)rk->GetInt("vocals", 0);
            m.rankKeys = (int)rk->GetInt("keys", 0);
        }

        m.songBasePath = songNode->GetString("name", "songs/" + m.shortName + "/" + m.shortName);
        for (char& c : m.songBasePath) c = (char)std::tolower((unsigned char)c);
        m.midiPath = songNode->GetString("midi_file", m.songBasePath + ".mid");
        for (char& c : m.midiPath) c = (char)std::tolower((unsigned char)c);
        m.moggPath = m.songBasePath + ".mogg";

        // Default art path: songs/<dir>/gen/<leaf>_keep.png_xbox
        size_t sl = m.songBasePath.find_last_of('/');
        if (sl != std::string::npos) {
            m.artPath = m.songBasePath.substr(0, sl) + "/gen/" + m.songBasePath.substr(sl + 1) + "_keep.png_xbox";
        }

        if (const Node* tracks = songNode->Find("tracks")) {
            if (tracks->children.size() >= 2 && tracks->children[1].type == Node::List) {
                for (const auto& t : tracks->children[1].children) {
                    if (t.type != Node::List || t.children.size() < 2) continue;
                    const std::string& tn = t.children[0].text;
                    std::vector<int> chs;
                    for (size_t i = 1; i < t.children.size(); i++) ExtractInts(t.children[i], chs);
                    if (tn == "drum") m.chDrum = std::move(chs);
                    else if (tn == "bass") m.chBass = std::move(chs);
                    else if (tn == "guitar") m.chGuitar = std::move(chs);
                    else if (tn == "vocals") m.chVocals = std::move(chs);
                    else if (tn == "keys") m.chKeys = std::move(chs);
                }
            }
        }
        if (const Node* crowd = songNode->Find("crowd_channels")) {
            for (size_t i = 1; i < crowd->children.size(); i++) ExtractInts(crowd->children[i], m.chCrowd);
        }
        if (const Node* pans = songNode->Find("pans")) {
            if (pans->children.size() >= 2 && pans->children[1].type == Node::List) {
                for (const auto& v : pans->children[1].children) m.pans.push_back((float)v.number);
            }
        }
        if (const Node* vols = songNode->Find("vols")) {
            if (vols->children.size() >= 2 && vols->children[1].type == Node::List) {
                for (const auto& v : vols->children[1].children) m.vols.push_back((float)v.number);
            }
        }

        result.push_back(std::move(m));
    }
    return result;
}

}
