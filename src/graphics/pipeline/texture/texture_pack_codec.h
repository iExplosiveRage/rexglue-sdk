/**
 * @file        graphics/pipeline/texture/texture_pack_codec.h
 *
 * @brief       Lossless RGBA8 image coding for the texture pack cache
 *              (texture_pack_cache.cpp): a QOI-style byte code (written for
 *              this project from the public QOI format description - index
 *              of recently seen colours, small deltas, runs), coded in
 *              independent bands of rows so a big image decodes on several
 *              threads at once. Decodes several times faster than PNG
 *              (no inflate, no filters) and gives back exactly the same
 *              texels.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace rex::graphics::texture_pack_codec {

namespace detail {
constexpr uint8_t kOpIndex = 0x00;  // 00iiiiii
constexpr uint8_t kOpDiff = 0x40;   // 01rrggbb (-2..1 each)
constexpr uint8_t kOpLuma = 0x80;   // 10gggggg rrrrbbbb (green -32..31, r/b vs green -8..7)
constexpr uint8_t kOpRun = 0xC0;    // 11rrrrrr (1..62)
constexpr uint8_t kOpRgb = 0xFE;
constexpr uint8_t kOpRgba = 0xFF;
constexpr uint8_t kMask2 = 0xC0;

inline uint32_t Slot(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  return (uint32_t(r) * 3 + uint32_t(g) * 5 + uint32_t(b) * 7 + uint32_t(a) * 11) & 63;
}
}  // namespace detail

// Worst case of EncodeBand's output for `pixels` texels.
inline size_t MaxBandBytes(size_t pixels) {
  return pixels * 5;
}

// Codes `pixels` RGBA8 texels (an independent band: the state starts fresh).
// Appends to `out`.
inline void EncodeBand(const uint8_t* rgba, size_t pixels, std::vector<uint8_t>& out) {
  using namespace detail;
  const size_t start = out.size();
  out.resize(start + MaxBandBytes(pixels));
  uint8_t* o = out.data() + start;
  uint8_t index[64][4] = {};
  uint8_t pr = 0, pg = 0, pb = 0, pa = 255;
  uint32_t run = 0;
  for (size_t i = 0; i < pixels; ++i) {
    const uint8_t r = rgba[i * 4], g = rgba[i * 4 + 1], b = rgba[i * 4 + 2], a = rgba[i * 4 + 3];
    if (r == pr && g == pg && b == pb && a == pa) {
      ++run;
      if (run == 62 || i + 1 == pixels) {
        *o++ = uint8_t(kOpRun | (run - 1));
        run = 0;
      }
      continue;
    }
    if (run) {
      *o++ = uint8_t(kOpRun | (run - 1));
      run = 0;
    }
    const uint32_t slot = Slot(r, g, b, a);
    uint8_t* entry = index[slot];
    if (entry[0] == r && entry[1] == g && entry[2] == b && entry[3] == a) {
      *o++ = uint8_t(kOpIndex | slot);
    } else {
      entry[0] = r;
      entry[1] = g;
      entry[2] = b;
      entry[3] = a;
      if (a == pa) {
        const int dr = int8_t(uint8_t(r - pr));
        const int dg = int8_t(uint8_t(g - pg));
        const int db = int8_t(uint8_t(b - pb));
        const int dr_g = dr - dg, db_g = db - dg;
        if (dr >= -2 && dr <= 1 && dg >= -2 && dg <= 1 && db >= -2 && db <= 1) {
          *o++ = uint8_t(kOpDiff | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2));
        } else if (dg >= -32 && dg <= 31 && dr_g >= -8 && dr_g <= 7 && db_g >= -8 && db_g <= 7) {
          *o++ = uint8_t(kOpLuma | (dg + 32));
          *o++ = uint8_t(((dr_g + 8) << 4) | (db_g + 8));
        } else {
          *o++ = kOpRgb;
          *o++ = r;
          *o++ = g;
          *o++ = b;
        }
      } else {
        *o++ = kOpRgba;
        *o++ = r;
        *o++ = g;
        *o++ = b;
        *o++ = a;
      }
    }
    pr = r;
    pg = g;
    pb = b;
    pa = a;
  }
  out.resize(size_t(o - out.data()));
}

// Decodes a band made by EncodeBand into `pixels` texels. False if the data
// is short or malformed.
inline bool DecodeBand(const uint8_t* data, size_t size, uint8_t* rgba, size_t pixels) {
  using namespace detail;
  uint8_t index[64][4] = {};
  uint8_t r = 0, g = 0, b = 0, a = 255;
  const uint8_t* p = data;
  const uint8_t* end = data + size;
  size_t i = 0;
  while (i < pixels) {
    if (p >= end) {
      return false;
    }
    const uint8_t op = *p++;
    if (op == kOpRgb) {
      if (end - p < 3) return false;
      r = p[0];
      g = p[1];
      b = p[2];
      p += 3;
    } else if (op == kOpRgba) {
      if (end - p < 4) return false;
      r = p[0];
      g = p[1];
      b = p[2];
      a = p[3];
      p += 4;
    } else {
      switch (op & kMask2) {
        case kOpIndex: {
          const uint8_t* entry = index[op];
          r = entry[0];
          g = entry[1];
          b = entry[2];
          a = entry[3];
          uint8_t* out = rgba + i * 4;
          out[0] = r;
          out[1] = g;
          out[2] = b;
          out[3] = a;
          ++i;
          continue;  // (already in the index)
        }
        case kOpDiff:
          r = uint8_t(r + ((op >> 4) & 3) - 2);
          g = uint8_t(g + ((op >> 2) & 3) - 2);
          b = uint8_t(b + (op & 3) - 2);
          break;
        case kOpLuma: {
          if (p >= end) return false;
          const uint8_t second = *p++;
          const int dg = int(op & 0x3F) - 32;
          r = uint8_t(r + dg - 8 + ((second >> 4) & 0x0F));
          g = uint8_t(g + dg);
          b = uint8_t(b + dg - 8 + (second & 0x0F));
          break;
        }
        default: {  // run
          const size_t run = std::min(size_t(op & 0x3F) + 1, pixels - i);
          uint8_t* out = rgba + i * 4;
          for (size_t k = 0; k < run; ++k) {
            out[k * 4] = r;
            out[k * 4 + 1] = g;
            out[k * 4 + 2] = b;
            out[k * 4 + 3] = a;
          }
          i += run;
          continue;
        }
      }
    }
    uint8_t* entry = index[Slot(r, g, b, a)];
    entry[0] = r;
    entry[1] = g;
    entry[2] = b;
    entry[3] = a;
    uint8_t* out = rgba + i * 4;
    out[0] = r;
    out[1] = g;
    out[2] = b;
    out[3] = a;
    ++i;
  }
  return true;
}

}  // namespace rex::graphics::texture_pack_codec
