#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace Art {

inline uint32_t Crc32(const uint8_t* data, size_t len) {
    static uint32_t tbl[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tbl[i] = c;
        }
        init = true;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) c = tbl[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

inline void PutBE32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back((uint8_t)(v >> 24));
    out.push_back((uint8_t)(v >> 16));
    out.push_back((uint8_t)(v >> 8));
    out.push_back((uint8_t)v);
}

inline void AppendPngChunk(std::vector<uint8_t>& out, const char type[4], const uint8_t* data, size_t len) {
    PutBE32(out, (uint32_t)len);
    size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    if (len) out.insert(out.end(), data, data + len);
    uint32_t crc = Crc32(out.data() + start, 4 + len);
    PutBE32(out, crc);
}

// Encode RGB888 to a valid uncompressed PNG (zero external deps, fast, loads cleanly in stb_image)
inline std::vector<uint8_t> EncodeRgbPng(const uint8_t* rgb, uint32_t w, uint32_t h) {
    std::vector<uint8_t> png;
    static const uint8_t sig[8] = { 137, 80, 78, 71, 13, 10, 26, 10 };
    png.insert(png.end(), sig, sig + 8);

    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)(w >> 24); ihdr[1] = (uint8_t)(w >> 16); ihdr[2] = (uint8_t)(w >> 8); ihdr[3] = (uint8_t)w;
    ihdr[4] = (uint8_t)(h >> 24); ihdr[5] = (uint8_t)(h >> 16); ihdr[6] = (uint8_t)(h >> 8); ihdr[7] = (uint8_t)h;
    ihdr[8] = 8; // bit depth
    ihdr[9] = 2; // RGB
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    AppendPngChunk(png, "IHDR", ihdr, 13);

    size_t rowBytes = (size_t)w * 3 + 1;
    std::vector<uint8_t> raw;
    raw.reserve(rowBytes * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0); // filter None
        const uint8_t* row = rgb + (size_t)y * w * 3;
        raw.insert(raw.end(), row, row + (size_t)w * 3);
    }

    // Zlib stream with stored (uncompressed) DEFLATE blocks
    std::vector<uint8_t> z;
    z.reserve(raw.size() + (raw.size() / 65535 + 2) * 5 + 6);
    z.push_back(0x78); z.push_back(0x01); // zlib header

    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : raw) { s1 = (s1 + b) % 65521; s2 = (s2 + s1) % 65521; }

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t chunk = raw.size() - pos;
        if (chunk > 65535) chunk = 65535;
        bool last = (pos + chunk == raw.size());
        z.push_back(last ? 0x01 : 0x00);
        uint16_t len16 = (uint16_t)chunk;
        uint16_t nlen16 = (uint16_t)~len16;
        z.push_back((uint8_t)(len16 & 0xFF)); z.push_back((uint8_t)(len16 >> 8));
        z.push_back((uint8_t)(nlen16 & 0xFF)); z.push_back((uint8_t)(nlen16 >> 8));
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + chunk);
        pos += chunk;
    }
    uint32_t adler = (s2 << 16) | s1;
    PutBE32(z, adler);
    AppendPngChunk(png, "IDAT", z.data(), z.size());
    AppendPngChunk(png, "IEND", nullptr, 0);
    return png;
}

inline void DecodeDxt1Block(const uint8_t* blk, uint8_t* rgbOut, uint32_t stride, uint32_t maxW, uint32_t maxH, uint32_t bx, uint32_t by) {
    uint16_t c0 = (uint16_t)blk[0] | ((uint16_t)blk[1] << 8);
    uint16_t c1 = (uint16_t)blk[2] | ((uint16_t)blk[3] << 8);
    uint32_t bits = (uint32_t)blk[4] | ((uint32_t)blk[5] << 8) | ((uint32_t)blk[6] << 16) | ((uint32_t)blk[7] << 24);

    uint8_t col[4][3];
    auto unpack565 = [](uint16_t c, uint8_t out[3]) {
        uint8_t r = (c >> 11) & 31;
        uint8_t g = (c >> 5) & 63;
        uint8_t b = c & 31;
        out[0] = (r << 3) | (r >> 2);
        out[1] = (g << 2) | (g >> 4);
        out[2] = (b << 3) | (b >> 2);
    };
    unpack565(c0, col[0]);
    unpack565(c1, col[1]);
    if (c0 > c1) {
        for (int i = 0; i < 3; i++) {
            col[2][i] = (uint8_t)((2 * col[0][i] + col[1][i]) / 3);
            col[3][i] = (uint8_t)((col[0][i] + 2 * col[1][i]) / 3);
        }
    } else {
        for (int i = 0; i < 3; i++) {
            col[2][i] = (uint8_t)((col[0][i] + col[1][i]) / 2);
            col[3][i] = 0;
        }
    }

    for (uint32_t py = 0; py < 4; py++) {
        for (uint32_t px = 0; px < 4; px++) {
            uint8_t code = (bits >> (2 * (py * 4 + px))) & 3;
            uint32_t x = bx + px, y = by + py;
            if (x < maxW && y < maxH) {
                uint8_t* dst = rgbOut + (size_t)y * stride + (size_t)x * 3;
                dst[0] = col[code][0];
                dst[1] = col[code][1];
                dst[2] = col[code][2];
            }
        }
    }
}

// Convert Harmonix .png_xbox (or raw PNG/JPG) to standard PNG bytes
inline bool DecodePngXboxToPng(const std::vector<uint8_t>& in, std::vector<uint8_t>& pngOut) {
    pngOut.clear();
    if (in.size() < 36) return false;
    // If already PNG or JPEG, pass through!
    if ((in[0] == 0x89 && in[1] == 'P' && in[2] == 'N' && in[3] == 'G') ||
        (in[0] == 0xFF && in[1] == 0xD8)) {
        pngOut = in;
        return true;
    }

    // Harmonix .png_xbox 32-byte header:
    // +0: version (1), +1: bpp (4 or 8), +2..5: encoding (8=DXT1, 24=DXT5), +6: mipmaps, +7..8: width, +9..10: height
    uint8_t bpp = in[1];
    uint32_t enc = (uint32_t)in[2] | ((uint32_t)in[3] << 8) | ((uint32_t)in[4] << 16) | ((uint32_t)in[5] << 24);
    uint16_t w = (uint16_t)in[7] | ((uint16_t)in[8] << 8);
    uint16_t h = (uint16_t)in[9] | ((uint16_t)in[10] << 8);
    if (w == 0 || h == 0 || w > 2048 || h > 2048) return false;

    const size_t hdrSize = 32;
    size_t bxCount = (w + 3) / 4;
    size_t byCount = (h + 3) / 4;
    bool isDxt1 = (enc == 8 || bpp == 4);
    size_t blkSize = isDxt1 ? 8 : 16;
    size_t need = hdrSize + bxCount * byCount * blkSize;
    if (in.size() < need) return false;

    // Xbox 360 stores DXT data byte-swapped in 16-bit pairs
    std::vector<uint8_t> swapped(bxCount * byCount * blkSize);
    for (size_t i = 0; i + 1 < swapped.size(); i += 2) {
        swapped[i]     = in[hdrSize + i + 1];
        swapped[i + 1] = in[hdrSize + i];
    }

    std::vector<uint8_t> rgb((size_t)w * h * 3, 0);
    for (size_t by = 0; by < byCount; by++) {
        for (size_t bx = 0; bx < bxCount; bx++) {
            const uint8_t* blk = swapped.data() + (by * bxCount + bx) * blkSize;
            const uint8_t* colorBlk = isDxt1 ? blk : (blk + 8);
            DecodeDxt1Block(colorBlk, rgb.data(), (uint32_t)w * 3, w, h, (uint32_t)(bx * 4), (uint32_t)(by * 4));
        }
    }

    pngOut = EncodeRgbPng(rgb.data(), w, h);
    return !pngOut.empty();
}

}
