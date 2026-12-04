// Decodes a PC (Direct3D 8/9) RenderWare texture dictionary into RGBA images, and writes PNGs.
// Android's RenderWare can't read D3D rasters, so std.stream turns each PC .txd into per-texture PNGs
// that the game loads through its own PNG path (TextureDatabaseRuntime::LoadFullTexture).
// Only the top mip level is decoded; the game builds the raster from the image.
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <vector>
#include <zlib.h>

namespace txd
{
    struct texture { std::string name; int width = 0, height = 0; std::vector<uint8_t> rgba; };

    namespace detail
    {
        struct reader
        {
            const uint8_t* p; size_t n, i = 0; bool ok = true;
            template<class T> T get() { T v{}; if (i + sizeof(T) <= n) { memcpy(&v, p + i, sizeof(T)); i += sizeof(T); } else ok = false; return v; }
            const uint8_t* take(size_t k) { if (k > n - i || i > n) { ok = false; return nullptr; } auto r = p + i; i += k; return r; }
        };

        inline void rgb565(uint16_t c, uint8_t* o)
        {
            o[0] = uint8_t((c >> 11 & 31) * 255 / 31); o[1] = uint8_t((c >> 5 & 63) * 255 / 63); o[2] = uint8_t((c & 31) * 255 / 31); o[3] = 255;
        }

        // One 4x4 block of DXT1/3/5 into `out` (RGBA, `stride` bytes per row), clipped to bw x bh
        inline void dxt_block(const uint8_t* b, int fmt, uint8_t* out, size_t stride, int bw, int bh)
        {
            const uint8_t* cb = fmt == 1 ? b : b + 8;
            uint16_t c0 = uint16_t(cb[0] | cb[1] << 8), c1 = uint16_t(cb[2] | cb[3] << 8);
            uint8_t pal[4][4];
            rgb565(c0, pal[0]); rgb565(c1, pal[1]);
            for (int k = 0; k < 3; ++k)
            {
                if (fmt != 1 || c0 > c1)
                {
                    pal[2][k] = uint8_t((2 * pal[0][k] + pal[1][k]) / 3);
                    pal[3][k] = uint8_t((pal[0][k] + 2 * pal[1][k]) / 3);
                }
                else { pal[2][k] = uint8_t((pal[0][k] + pal[1][k]) / 2); pal[3][k] = 0; }
            }
            pal[2][3] = 255; pal[3][3] = (fmt != 1 || c0 > c1) ? 255 : 0;
            uint32_t idx = cb[4] | cb[5] << 8 | cb[6] << 16 | uint32_t(cb[7]) << 24;

            uint8_t a[16];
            if (fmt == 3)
                for (int i = 0; i < 16; ++i) a[i] = uint8_t(((b[i / 2] >> ((i & 1) * 4)) & 15) * 17);
            else if (fmt == 5)
            {
                uint8_t ap[8] = { b[0], b[1] };
                if (b[0] > b[1]) for (int k = 1; k <= 6; ++k) ap[k + 1] = uint8_t(((7 - k) * b[0] + k * b[1]) / 7);
                else { for (int k = 1; k <= 4; ++k) ap[k + 1] = uint8_t(((5 - k) * b[0] + k * b[1]) / 5); ap[6] = 0; ap[7] = 255; }
                uint64_t bits = 0;
                for (int k = 0; k < 6; ++k) bits |= uint64_t(b[2 + k]) << (8 * k);
                for (int i = 0; i < 16; ++i) a[i] = ap[(bits >> (3 * i)) & 7];
            }
            for (int y = 0; y < bh; ++y)
                for (int x = 0; x < bw; ++x)
                {
                    int i = y * 4 + x;
                    uint8_t* px = out + y * stride + x * 4;
                    memcpy(px, pal[(idx >> (2 * i)) & 3], 4);
                    if (fmt != 1) px[3] = a[i];
                }
        }

        // RW raster formats (rasterFormat & 0xF00)
        enum { F1555 = 0x100, F565 = 0x200, F4444 = 0x300, FLUM8 = 0x400, F8888 = 0x500, F888 = 0x600, F555 = 0xA00 };

        inline bool decode_plain(int fmt, const uint8_t* s, size_t size, texture& t)
        {
            size_t px = size_t(t.width) * t.height;
            size_t bpp = (fmt == F8888 || fmt == F888) ? 4 : fmt == FLUM8 ? 1 : 2;
            if (size < px * bpp) return false;
            t.rgba.resize(px * 4);
            for (size_t i = 0; i < px; ++i)
            {
                uint8_t* o = &t.rgba[i * 4];
                const uint8_t* q = s + i * bpp;
                uint16_t v = uint16_t(q[0] | (bpp > 1 ? q[1] << 8 : 0));
                switch (fmt)
                {
                    case F8888: o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; o[3] = q[3]; break;   // D3D: B G R A in memory
                    case F888:  o[0] = q[2]; o[1] = q[1]; o[2] = q[0]; o[3] = 255;  break;
                    case F565:  rgb565(v, o); break;
                    case F1555: o[0] = uint8_t((v >> 10 & 31) * 255 / 31); o[1] = uint8_t((v >> 5 & 31) * 255 / 31); o[2] = uint8_t((v & 31) * 255 / 31); o[3] = (v & 0x8000) ? 255 : 0; break;
                    case F555:  o[0] = uint8_t((v >> 10 & 31) * 255 / 31); o[1] = uint8_t((v >> 5 & 31) * 255 / 31); o[2] = uint8_t((v & 31) * 255 / 31); o[3] = 255; break;
                    case F4444: o[0] = uint8_t((v >> 8 & 15) * 17); o[1] = uint8_t((v >> 4 & 15) * 17); o[2] = uint8_t((v & 15) * 17); o[3] = uint8_t((v >> 12) * 17); break;
                    case FLUM8: o[0] = o[1] = o[2] = q[0]; o[3] = 255; break;
                    default: return false;
                }
            }
            return true;
        }

        // Body of a TextureNative's struct chunk. Returns "" on success, else why it was skipped.
        inline std::string decode_native(const uint8_t* p, size_t n, texture& t)
        {
            reader r{ p, n };
            uint32_t platform = r.get<uint32_t>();
            r.get<uint32_t>();                                   // filtering / addressing
            char name[33] = {};
            if (const uint8_t* nm = r.take(32)) memcpy(name, nm, 32);
            t.name = name;
            if (platform != 8 && platform != 9) return "not a PC texture (platform " + std::to_string(platform) + ")";
            r.take(32);                                          // mask name
            uint32_t rformat = r.get<uint32_t>();
            uint32_t d3dfmt = r.get<uint32_t>();                 // D3D9: D3DFORMAT/FourCC; D3D8: has alpha
            t.width = r.get<uint16_t>(); t.height = r.get<uint16_t>();
            r.get<uint8_t>(); r.get<uint8_t>(); r.get<uint8_t>(); // depth, mip levels, raster type
            uint8_t flags = r.get<uint8_t>();                    // D3D8: DXT compression 0..5; D3D9: bit 3 = compressed
            if (!r.ok || t.width <= 0 || t.height <= 0 || t.width > 8192 || t.height > 8192) return "bad header";

            const uint8_t* palette = nullptr;
            if (rformat & 0x4000) return "4-bit palette not supported";
            if (rformat & 0x2000) palette = r.take(256 * 4);
            uint32_t size = r.get<uint32_t>();
            const uint8_t* data = r.take(size);
            if (!r.ok) return "truncated";

            int dxt = 0;
            if (platform == 8 && flags) dxt = flags <= 1 ? 1 : flags <= 3 ? 3 : 5;
            if (platform == 9 && (flags & 8))
            {
                if (d3dfmt == 0x31545844) dxt = 1;        // 'DXT1'
                else if (d3dfmt == 0x33545844 || d3dfmt == 0x32545844) dxt = 3;
                else if (d3dfmt == 0x35545844 || d3dfmt == 0x34545844) dxt = 5;
                else return "unknown compressed format";
            }

            size_t stride = size_t(t.width) * 4;
            if (dxt)
            {
                int bx = (t.width + 3) / 4, by = (t.height + 3) / 4;
                size_t bs = dxt == 1 ? 8 : 16;
                if (size < bs * bx * by) return "truncated";
                t.rgba.assign(stride * t.height, 0);
                for (int y = 0; y < by; ++y)
                    for (int x = 0; x < bx; ++x)
                        dxt_block(data + bs * (size_t(y) * bx + x), dxt, &t.rgba[y * 4 * stride + x * 16], stride,
                                  std::min(4, t.width - x * 4), std::min(4, t.height - y * 4));
                return "";
            }
            if (palette)
            {
                size_t px = size_t(t.width) * t.height;
                if (size < px) return "truncated";
                t.rgba.resize(px * 4);
                for (size_t i = 0; i < px; ++i) memcpy(&t.rgba[i * 4], palette + data[i] * 4, 4);   // palette is R G B A
                return "";
            }
            return decode_plain(int(rformat & 0xF00), data, size, t) ? "" : "unsupported raster format";
        }
    }

    // Calls `out` for each texture of a PC texture dictionary, `skip(name, why)` for each it can't decode.
    // Returns false if `data` isn't a texture dictionary.
    inline bool convert(const uint8_t* data, size_t n, const std::function<void(texture&)>& out,
                        const std::function<void(const std::string&, const std::string&)>& skip)
    {
        detail::reader r{ data, n };
        if (r.get<uint32_t>() != 0x16) return false;
        uint32_t dict_size = r.get<uint32_t>(); r.get<uint32_t>();
        size_t end = std::min(n, r.i + size_t(dict_size));
        while (r.ok && r.i + 12 <= end)
        {
            uint32_t type = r.get<uint32_t>(), size = r.get<uint32_t>(); r.get<uint32_t>();
            size_t body = r.i;
            if (size > end - body) break;
            if (type == 0x15)       // TextureNative: its first child is the struct
            {
                detail::reader c{ data + body, size };
                uint32_t ctype = c.get<uint32_t>(), csize = c.get<uint32_t>(); c.get<uint32_t>();
                if (c.ok && ctype == 1 && csize <= size - 12)
                {
                    texture t;
                    std::string why = detail::decode_native(data + body + 12, csize, t);
                    if (why.empty()) out(t); else skip(t.name, why);
                }
            }
            r.i = body + size;
        }
        return r.ok;
    }

    inline bool write_png(const std::string& path, const texture& t)
    {
        std::vector<uint8_t> raw;
        raw.reserve((size_t(t.width) * 4 + 1) * t.height);
        for (int y = 0; y < t.height; ++y)
        {
            raw.push_back(0);   // filter: none
            raw.insert(raw.end(), t.rgba.begin() + size_t(y) * t.width * 4, t.rgba.begin() + size_t(y + 1) * t.width * 4);
        }
        uLongf zlen = compressBound(uLong(raw.size()));
        std::vector<uint8_t> z(zlen);
        if (compress2(z.data(), &zlen, raw.data(), uLong(raw.size()), 6) != Z_OK) return false;
        z.resize(zlen);

        FILE* f = fopen(path.c_str(), "wb");
        if (!f) return false;
        auto be = [](uint8_t* o, uint32_t v) { o[0] = uint8_t(v >> 24); o[1] = uint8_t(v >> 16); o[2] = uint8_t(v >> 8); o[3] = uint8_t(v); };
        auto chunk = [&](const char* type, const uint8_t* d, size_t len)
        {
            uint8_t hdr[8]; be(hdr, uint32_t(len)); memcpy(hdr + 4, type, 4);
            uLong crc = crc32(0, hdr + 4, 4);
            if (len) crc = crc32(crc, d, uInt(len));     // crc32(crc, NULL, 0) would reset it
            uint8_t c[4]; be(c, uint32_t(crc));
            fwrite(hdr, 1, 8, f); if (len) fwrite(d, 1, len, f); fwrite(c, 1, 4, f);
        };
        static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
        fwrite(sig, 1, 8, f);
        uint8_t ihdr[13]; be(ihdr, uint32_t(t.width)); be(ihdr + 4, uint32_t(t.height));
        ihdr[8] = 8; ihdr[9] = 6; ihdr[10] = ihdr[11] = ihdr[12] = 0;   // 8-bit RGBA
        chunk("IHDR", ihdr, 13);
        chunk("IDAT", z.data(), z.size());
        chunk("IEND", nullptr, 0);
        return fclose(f) == 0;
    }
}
