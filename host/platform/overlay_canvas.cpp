// CPU-side software rasteriser and CJK text renderer for the launcher overlay.
//
// This file is deliberately GPU-free, Wayland-free and thread-free: it owns one
// premultiplied RGBA8 pixel buffer and a stb_truetype font, and that is all.
// The Vulkan side uploads pixels() as a texture and draws a single quad, which
// means the whole menu can be exercised -- and eyeballed -- on a machine with no
// compositor by dumping a PPM (see DumpPpm at the bottom).
//
// Colour convention, everywhere in this file:
//   * Rgba values handed in by callers are 0xRRGGBBAA and NOT premultiplied.
//   * pixels_ stores premultiplied RGBA8, byte order R,G,B,A, no row padding.
//   * "over" blending is therefore always  dst = src_pm + dst * (1 - src_a),
//     with the source premultiplied on the way in (BlendPixel does that).
#include "overlay_canvas.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <new>
#include <unordered_map>
#include <utility>
#include <vector>

#define STB_TRUETYPE_IMPLEMENTATION
#include <stb/stb_truetype.h>

namespace phx {
namespace platform {
namespace {

// Canvas sizes are clamped to this so a bogus size cannot start a huge alloc.
constexpr int kMaxDimension = 8192;
// Font sizes are clamped to this range by EnsureFont (see the header contract).
constexpr int kMinFontPx = 4;
constexpr int kMaxFontPx = 256;
// Upper bound on cached glyph bitmaps.  A menu uses far fewer distinct
// (size, codepoint) pairs than this; past the cap a glyph is still rasterised
// for the frame but not stored, so a pathological string cannot grow the cache
// without limit.
constexpr size_t kMaxCachedGlyphs = 4096;

inline int ClampInt(int v, int lo, int hi) {
  return v < lo ? lo : (v > hi ? hi : v);
}
inline int ClampPx(int px) { return ClampInt(px, kMinFontPx, kMaxFontPx); }

// (a*b + 127) / 255 with both factors in [0,255]: the rounded 8-bit multiply.
inline uint8_t Mul8(int a, int b) {
  return static_cast<uint8_t>((a * b + 127) / 255);
}

inline uint8_t Channel(Rgba c, int shift) {
  return static_cast<uint8_t>((c >> shift) & 0xFFu);
}

// ---------------------------------------------------------------------------
// Font face selection.
//
// stb_truetype has no way to store the chosen face offset in stbtt_fontinfo, and
// the header's FontEntry only carries an opaque face pointer, so the offset is
// recomputed from the magic bytes whenever a face is (re-)initialised.  It is
// two byte loads, and it keeps the header contract untouched.
// ---------------------------------------------------------------------------
bool IsCollection(const std::vector<uint8_t>& file) {
  return file.size() >= 4 && file[0] == 't' && file[1] == 't' && file[2] == 'c' &&
         file[3] == 'f';
}

// stb_truetype does NOT bounds-check anything: stbtt_GetFontOffsetForIndex reads
// the face count at data+8 and stbtt__find_table walks the table directory
// (16 bytes per entry, count read at fontstart+4) with no validation at all.
// Feeding it a truncated file or arbitrary bytes segfaults, and the contract
// says a bad font must degrade to "no text", so the header is validated here
// before stb is ever allowed to touch it.
bool IsArithmeticBigEndian(const std::vector<uint8_t>& f, size_t at, size_t n) {
  return at <= f.size() && n <= f.size() - at;
}

uint32_t ReadBe32(const std::vector<uint8_t>& f, size_t at) {
  return (static_cast<uint32_t>(f[at]) << 24) | (static_cast<uint32_t>(f[at + 1]) << 16) |
         (static_cast<uint32_t>(f[at + 2]) << 8) | static_cast<uint32_t>(f[at + 3]);
}

uint16_t ReadBe16(const std::vector<uint8_t>& f, size_t at) {
  return static_cast<uint16_t>((static_cast<uint32_t>(f[at]) << 8) |
                               static_cast<uint32_t>(f[at + 1]));
}

// True when [offset, offset+12+16*numTables) is inside the file and every table
// record's (offset,length) lies inside the file too.
bool SfntFaceInBounds(const std::vector<uint8_t>& f, size_t offset) {
  if (!IsArithmeticBigEndian(f, offset, 12)) return false;
  const uint16_t num_tables = ReadBe16(f, offset + 4);
  if (num_tables == 0 || num_tables > 512) return false;
  const size_t dir = offset + 12;
  if (!IsArithmeticBigEndian(f, dir, static_cast<size_t>(num_tables) * 16u)) return false;
  for (uint16_t i = 0; i < num_tables; ++i) {
    const size_t rec = dir + static_cast<size_t>(i) * 16u;
    const uint32_t table_off = ReadBe32(f, rec + 8);
    const uint32_t table_len = ReadBe32(f, rec + 12);
    if (table_off > f.size()) return false;
    if (table_len > f.size() - table_off) return false;
  }
  return true;
}

// True when the SFNT face at `offset` has a Windows Unicode name record naming
// Simplified Chinese ("CJK SC", excluding "Mono").  All offsets/lengths are
// bounds-checked before reading.
bool FacePrefersSc(const std::vector<uint8_t>& f, size_t offset) {
  if (!IsArithmeticBigEndian(f, offset, 12)) return false;
  const uint16_t num_tables = ReadBe16(f, offset + 4);
  if (num_tables == 0 || num_tables > 512) return false;
  const size_t dir = offset + 12;
  if (!IsArithmeticBigEndian(f, dir, static_cast<size_t>(num_tables) * 16u)) return false;

  size_t name_off = 0, name_len = 0;
  for (uint16_t i = 0; i < num_tables; ++i) {
    const size_t rec = dir + static_cast<size_t>(i) * 16u;
    if (f[rec] == 'n' && f[rec + 1] == 'a' && f[rec + 2] == 'm' && f[rec + 3] == 'e') {
      name_off = ReadBe32(f, rec + 8);
      name_len = ReadBe32(f, rec + 12);
      break;
    }
  }
  if (name_len < 6 || !IsArithmeticBigEndian(f, name_off, name_len)) return false;

  const uint16_t count = ReadBe16(f, name_off + 2);
  const uint16_t str_rel = ReadBe16(f, name_off + 4);
  if (str_rel > name_len) return false;
  const size_t str_base = name_off + str_rel;
  const size_t records = name_off + 6;
  if (!IsArithmeticBigEndian(f, records, static_cast<size_t>(count) * 12u)) return false;

  for (uint16_t i = 0; i < count; ++i) {
    const size_t r = records + static_cast<size_t>(i) * 12u;
    const uint16_t pid = ReadBe16(f, r);
    const uint16_t nid = ReadBe16(f, r + 6);
    const uint16_t len = ReadBe16(f, r + 8);
    const uint16_t off = ReadBe16(f, r + 10);
    if (pid != 3 || (nid != 1 && nid != 4) || len < 2 || (len & 1u) != 0) continue;
    if (!IsArithmeticBigEndian(f, str_base, static_cast<size_t>(off) + len)) continue;
    std::string ascii;
    ascii.reserve(len / 2);
    for (uint16_t j = 0; j < len; j += 2) {
      if (f[str_base + off + j] == 0) {
        const uint8_t ch = f[str_base + off + j + 1];
        ascii.push_back((ch >= 0x20 && ch < 0x7f) ? static_cast<char>(ch) : ' ');
      }
    }
    if (ascii.find("CJK SC") != std::string::npos &&
        ascii.find("Mono") == std::string::npos) {
      return true;
    }
  }
  return false;
}

// 0 = a face at offset 0, >0 = the face offset inside a collection, -1 = reject.
int FaceOffset(const std::vector<uint8_t>& file) {
  if (file.size() < 12) return -1;
  if (IsCollection(file)) {
    // ttcf: version at 4, numFonts at 8, then numFonts 32-bit offsets at 12.
    if (!IsArithmeticBigEndian(file, 0, 16)) return -1;
    const uint32_t num_fonts = ReadBe32(file, 8);
    if (num_fonts == 0 || num_fonts > 1024) return -1;
    if (!IsArithmeticBigEndian(file, 12, static_cast<size_t>(num_fonts) * 4u)) return -1;
    int first_valid = -1;
    for (uint32_t i = 0; i < num_fonts; ++i) {
      const int off = stbtt_GetFontOffsetForIndex(file.data(), static_cast<int>(i));
      if (off <= 0 || static_cast<size_t>(off) >= file.size()) continue;
      if (!SfntFaceInBounds(file, static_cast<size_t>(off))) continue;
      if (first_valid < 0) first_valid = off;
      if (FacePrefersSc(file, static_cast<size_t>(off))) return off;
    }
    return first_valid;
  }
  // Single face: 0x00010000, 'true', 'typ1' or 'OTTO'.
  const uint32_t magic = ReadBe32(file, 0);
  if (magic != 0x00010000u && magic != 0x74727565u /*true*/ &&
      magic != 0x74797031u /*typ1*/ && magic != 0x4F54544Fu /*OTTO*/) {
    return -1;
  }
  return SfntFaceInBounds(file, 0) ? 0 : -1;
}

// ---------------------------------------------------------------------------
// Per-size vertical metrics, computed without touching Canvas state so the
// const query methods (MeasureText/LineHeight/Ascent) can serve a size that has
// never been drawn at.
// ---------------------------------------------------------------------------
struct FontMetrics {
  int px = kMinFontPx;
  float scale = 0.0f;
  int ascent = 0;
  int descent = 0;   // negative
  int line_gap = 0;
};

bool ComputeMetrics(const std::vector<uint8_t>& file, stbtt_fontinfo* fi, int size_px,
                    FontMetrics* out) {
  if (file.empty() || fi == nullptr || out == nullptr) return false;
  const int offset = FaceOffset(file);
  if (offset < 0) return false;
  if (!stbtt_InitFont(fi, file.data(), offset)) return false;

  int ascent = 0, descent = 0, line_gap = 0;
  stbtt_GetFontVMetrics(fi, &ascent, &descent, &line_gap);
  const float scale = stbtt_ScaleForPixelHeight(fi, static_cast<float>(size_px));
  if (!(scale > 0.0f)) return false;

  out->px = size_px;
  out->scale = scale;
  out->ascent = static_cast<int>(std::lround(ascent * scale));
  out->descent = static_cast<int>(std::lround(descent * scale));  // negative
  out->line_gap = static_cast<int>(std::lround(line_gap * scale));
  return true;
}

// ---------------------------------------------------------------------------
// Glyph atlas.
//
// The header's Canvas has no member for the glyph cache and the header is the
// contract, so the cache lives at namespace scope.  It is keyed by the face
// pointer (each FontEntry owns a unique heap stbtt_fontinfo) so two Canvas
// instances never share glyphs, and Canvas::Shutdown() erases every entry that
// belongs to its own faces -- which also means a heap address recycled by a new
// Canvas can never resurrect a stale bitmap from a different font.
// ---------------------------------------------------------------------------
struct GlyphKey {
  const void* face;
  int size_px;
  uint32_t codepoint;
};

inline bool operator==(const GlyphKey& a, const GlyphKey& b) {
  return a.face == b.face && a.size_px == b.size_px && a.codepoint == b.codepoint;
}

struct GlyphKeyHash {
  size_t operator()(const GlyphKey& k) const {
    const auto mix = [](size_t h, size_t v) {
      return v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    };
    size_t h = std::hash<const void*>()(k.face);
    h = mix(h, std::hash<int>()(k.size_px));
    h = mix(h, std::hash<uint32_t>()(k.codepoint));
    return h;
  }
};

struct GlyphBitmap {
  int w = 0;                     // coverage bitmap width in pixels
  int h = 0;                     // coverage bitmap height in pixels
  int xoff = 0;                  // bitmap left edge relative to the pen origin
  int yoff = 0;                  // bitmap top edge relative to baseline (y down)
  float advance = 0.0f;          // horizontal advance in pixels, unrounded
  std::vector<uint8_t> coverage; // w*h, 0..255
};

// Intentionally leaked: a function-local static with a destructor would be a
// destruction-order hazard if a Canvas outlives it (e.g. any static Canvas in
// the game), and the process is short-lived anyway.
using GlyphMap = std::unordered_map<GlyphKey, GlyphBitmap, GlyphKeyHash>;

GlyphMap& GlyphCache() {
  static GlyphMap* cache = new GlyphMap();
  return *cache;
}

// Fetches (or rasterises and caches) the glyph for `cp` at one font size.
// Returns nullptr on allocation failure.  `scratch` receives one-off glyphs when
// the atlas is full, so the caller always gets a bitmap it may read.
const GlyphBitmap* GetGlyph(const void* face, int size_px, float scale, uint32_t cp,
                            GlyphBitmap* scratch) {
  if (face == nullptr || !(scale > 0.0f)) return nullptr;
  GlyphMap& cache = GlyphCache();
  const GlyphKey key{face, size_px, cp};
  const auto found = cache.find(key);
  if (found != cache.end()) return &found->second;

  const stbtt_fontinfo* fi = static_cast<const stbtt_fontinfo*>(face);
  int advance_units = 0, lsb = 0;
  const int glyph = stbtt_FindGlyphIndex(fi, static_cast<int>(cp));
  stbtt_GetGlyphHMetrics(fi, glyph, &advance_units, &lsb);

  GlyphBitmap g;
  g.advance = static_cast<float>(advance_units) * scale;

  int w = 0, h = 0, xoff = 0, yoff = 0;
  unsigned char* box = stbtt_GetGlyphBitmapSubpixel(fi, scale, scale, 0.0f, 0.0f, glyph,
                                                   &w, &h, &xoff, &yoff);
  if (box != nullptr) {
    if (w > 0 && h > 0) {
      g.w = w;
      g.h = h;
      g.xoff = xoff;
      g.yoff = yoff;
      try {
        g.coverage.assign(box, box + static_cast<size_t>(w) * static_cast<size_t>(h));
      } catch (const std::bad_alloc&) {
        stbtt_FreeBitmap(box, nullptr);
        return nullptr;
      }
    }
    stbtt_FreeBitmap(box, nullptr);  // NULL is accepted by stb_truetype
  }

  if (cache.size() < kMaxCachedGlyphs) {
    try {
      const auto ins = cache.emplace(key, std::move(g));
      if (ins.second) return &ins.first->second;
    } catch (const std::bad_alloc&) {
      // Fall through to the scratch copy; the glyph still draws this frame.
    }
  }
  if (scratch == nullptr) return nullptr;
  *scratch = std::move(g);
  return scratch;
}

// Advance for a codepoint that may be missing from the atlas; identical maths to
// GetGlyph().advance so MeasureText and DrawText can never disagree.
float GlyphAdvance(const stbtt_fontinfo* fi, float scale, uint32_t cp) {
  int advance_units = 0, lsb = 0;
  stbtt_GetGlyphHMetrics(fi, stbtt_FindGlyphIndex(fi, static_cast<int>(cp)),
                         &advance_units, &lsb);
  return static_cast<float>(advance_units) * scale;
}

// ---------------------------------------------------------------------------
// UTF-8.
//
// A strict decoder: overlong forms, surrogates and out-of-range scalars are
// rejected.  Every invalid byte becomes U+FFFD and is consumed on its own, so
// the caller always advances and can never read past the terminator.
// ---------------------------------------------------------------------------
size_t DecodeUtf8(const uint8_t* s, size_t avail, uint32_t* out) {
  if (s == nullptr || avail == 0) {
    if (out != nullptr) *out = 0xFFFDu;
    return 0;
  }
  const uint8_t b0 = s[0];
  if (b0 < 0x80) {
    *out = b0;
    return 1;
  }
  const auto is_cont = [](uint8_t b) { return (b & 0xC0u) == 0x80u; };

  if (b0 >= 0xC2 && b0 <= 0xDF) {  // 2 bytes; 0xC0/0xC1 would be overlong
    if (avail >= 2 && is_cont(s[1])) {
      *out = (static_cast<uint32_t>(b0 & 0x1Fu) << 6) |
             static_cast<uint32_t>(s[1] & 0x3Fu);
      return 2;
    }
  } else if (b0 >= 0xE0 && b0 <= 0xEF) {  // 3 bytes
    if (avail >= 3 && is_cont(s[1]) && is_cont(s[2])) {
      const uint32_t cp = (static_cast<uint32_t>(b0 & 0x0Fu) << 12) |
                          (static_cast<uint32_t>(s[1] & 0x3Fu) << 6) |
                          static_cast<uint32_t>(s[2] & 0x3Fu);
      if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {  // no overlong/surrogates
        *out = cp;
        return 3;
      }
    }
  } else if (b0 >= 0xF0 && b0 <= 0xF4) {  // 4 bytes; > 0xF4 can never be valid
    if (avail >= 4 && is_cont(s[1]) && is_cont(s[2]) && is_cont(s[3])) {
      const uint32_t cp = (static_cast<uint32_t>(b0 & 0x07u) << 18) |
                          (static_cast<uint32_t>(s[1] & 0x3Fu) << 12) |
                          (static_cast<uint32_t>(s[2] & 0x3Fu) << 6) |
                          static_cast<uint32_t>(s[3] & 0x3Fu);
      if (cp >= 0x10000u && cp <= 0x10FFFFu) {
        *out = cp;
        return 4;
      }
    }
  }
  *out = 0xFFFDu;
  return 1;  // consume exactly one byte, so we cannot loop forever
}

// Control characters (and DEL) advance nothing and rasterise nothing: the menu
// strings are single-line labels, so a stray "\n" must not shift the pen.
inline bool IsControl(uint32_t cp) { return cp < 0x20u || cp == 0x7Fu; }

}  // namespace

// ---------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------
Canvas::~Canvas() { Shutdown(); }

void Canvas::Shutdown() {
  // Drop this canvas' glyphs before the faces they point at go away.
  GlyphMap& cache = GlyphCache();
  for (auto it = cache.begin(); it != cache.end();) {
    bool ours = false;
    for (const FontEntry& f : fonts_) {
      if (f.face == it->first.face) {
        ours = true;
        break;
      }
    }
    if (!ours) {
      for (const FontEntry& f : display_fonts_) {
        if (f.face == it->first.face) {
          ours = true;
          break;
        }
      }
    }
    if (ours) {
      it = cache.erase(it);
    } else {
      ++it;
    }
  }
  for (FontEntry& f : fonts_) {
    delete static_cast<stbtt_fontinfo*>(f.face);
    f.face = nullptr;
  }
  for (FontEntry& f : display_fonts_) {
    delete static_cast<stbtt_fontinfo*>(f.face);
    f.face = nullptr;
  }
  fonts_.clear();
  std::vector<FontEntry>().swap(fonts_);
  std::vector<uint8_t>().swap(font_file_);
  display_fonts_.clear();
  std::vector<FontEntry>().swap(display_fonts_);
  std::vector<uint8_t>().swap(display_font_file_);
  font_ready_ = false;
  display_font_ready_ = false;
  face_count_ = 0;
  std::vector<uint8_t>().swap(pixels_);
  w_ = 0;
  h_ = 0;
}

bool Canvas::Init(const char* font_path, std::string* why) {
  return LoadFontFile(font_path, &font_file_, &fonts_, &font_ready_, &face_count_, why);
}

bool Canvas::InitDisplayFont(const char* font_path, std::string* why) {
  int face_count = 0;
  return LoadFontFile(font_path, &display_font_file_, &display_fonts_,
                      &display_font_ready_, &face_count, why);
}

bool Canvas::LoadFontFile(const char* font_path, std::vector<uint8_t>* file,
                          std::vector<FontEntry>* fonts, bool* ready, int* face_count,
                          std::string* why) {
  // Idempotent: drop any previous font state without touching the pixels.
  for (FontEntry& f : *fonts) delete static_cast<stbtt_fontinfo*>(f.face);
  fonts->clear();
  file->clear();
  *ready = false;
  if (face_count) *face_count = 0;

  const auto fail = [why](const char* msg) {
    if (why) *why = msg;
    return false;
  };

  if (font_path == nullptr || *font_path == '\0') return fail("font path is empty");

  try {
    std::ifstream in(font_path, std::ios::binary | std::ios::ate);
    if (!in) return fail("cannot open font file");
    const std::streamoff size = in.tellg();
    if (size <= 0) return fail("font file is empty or unreadable");
    if (static_cast<unsigned long long>(size) > (256ull << 20)) {
      return fail("font file is implausibly large");
    }
    file->resize(static_cast<size_t>(size));
    in.seekg(0, std::ios::beg);
    in.read(reinterpret_cast<char*>(file->data()), size);
    if (!in) {
      std::vector<uint8_t>().swap(*file);
      return fail("short read while loading font");
    }
  } catch (const std::bad_alloc&) {
    std::vector<uint8_t>().swap(*file);
    return fail("out of memory loading font");
  }

  // A .ttc must resolve to a real face; a single .ttf/.otf sits at offset 0.
  const int offset = FaceOffset(*file);
  if (offset < 0) {
    std::vector<uint8_t>().swap(*file);
    return fail("not a readable TrueType/OpenType face (bad, empty or truncated header)");
  }
  if (face_count && IsCollection(*file)) {
    const int n = stbtt_GetNumberOfFonts(file->data());
    *face_count = n > 0 ? n : 0;
  } else {
    if (face_count) *face_count = 1;
  }

  // Verify the face parses before promising text; text calls stay no-ops until
  // this succeeds.
  stbtt_fontinfo probe;
  if (!stbtt_InitFont(&probe, file->data(), offset)) {
    std::vector<uint8_t>().swap(*file);
    if (face_count) *face_count = 0;
    return fail("stbtt_InitFont rejected the face (not a TrueType/OpenType font?)");
  }

  *ready = true;
  if (why) why->clear();
  return true;
}

// ---------------------------------------------------------------------------
// Fonts
// ---------------------------------------------------------------------------
Canvas::FontEntry* Canvas::EnsureFont(int size_px) {
  return EnsureFontIn(false, size_px);
}

Canvas::FontEntry* Canvas::EnsureFontIn(bool display, int size_px) {
  const bool ready = display ? display_font_ready_ : font_ready_;
  const std::vector<uint8_t>& font_file = display ? display_font_file_ : font_file_;
  std::vector<FontEntry>& fonts = display ? display_fonts_ : fonts_;
  if (!ready || font_file.empty()) return nullptr;
  const int px = ClampPx(size_px);
  for (FontEntry& f : fonts) {
    if (f.size_px == px) return &f;
  }
  // Reserve before allocating the face so a throwing push_back cannot leak it.
  try {
    fonts.reserve(fonts.size() + 1);
  } catch (const std::bad_alloc&) {
    return nullptr;
  }
  stbtt_fontinfo* fi = new (std::nothrow) stbtt_fontinfo();
  if (fi == nullptr) return nullptr;

  FontMetrics m;
  if (!ComputeMetrics(font_file, fi, px, &m)) {
    delete fi;
    return nullptr;
  }
  FontEntry entry;
  entry.face = fi;
  entry.size_px = m.px;
  entry.scale = m.scale;
  entry.ascent = m.ascent;
  entry.descent = m.descent;
  entry.line_gap = m.line_gap;
  try {
    fonts.push_back(entry);
  } catch (const std::bad_alloc&) {
    delete fi;
    return nullptr;
  }
  return &fonts.back();
}

const Canvas::FontEntry* Canvas::Font(int size_px) const {
  return FontIn(false, size_px);
}

const Canvas::FontEntry* Canvas::FontIn(bool display, int size_px) const {
  const std::vector<FontEntry>& fonts = display ? display_fonts_ : fonts_;
  const int px = ClampPx(size_px);
  for (const FontEntry& f : fonts) {
    if (f.size_px == px) return &f;
  }
  return nullptr;
}

int Canvas::LineHeight(int size_px) const {
  return LineHeightIn(false, size_px);
}

int Canvas::LineHeightIn(bool display, int size_px) const {
  // Font() cannot create an entry, so measure a scratch copy when the size has
  // never been drawn (the member function is const; casting it away would be UB
  // on a genuinely const Canvas).
  stbtt_fontinfo fi;
  FontMetrics m;
  int ascent = 0, descent = 0, line_gap = 0;
  const FontEntry* fe = FontIn(display, size_px);
  const std::vector<uint8_t>& font_file = display ? display_font_file_ : font_file_;
  if (fe != nullptr) {
    ascent = fe->ascent;
    descent = fe->descent;
    line_gap = fe->line_gap;
  } else if (ComputeMetrics(font_file, &fi, ClampPx(size_px), &m)) {
    ascent = m.ascent;
    descent = m.descent;
    line_gap = m.line_gap;
  } else {
    return 0;
  }
  const int lh = ascent - descent + line_gap;
  return lh > 0 ? lh : 1;
}

int Canvas::Ascent(int size_px) const {
  return AscentIn(false, size_px);
}

int Canvas::AscentIn(bool display, int size_px) const {
  stbtt_fontinfo fi;
  FontMetrics m;
  const FontEntry* fe = FontIn(display, size_px);
  const std::vector<uint8_t>& font_file = display ? display_font_file_ : font_file_;
  if (fe != nullptr) return fe->ascent;
  if (ComputeMetrics(font_file, &fi, ClampPx(size_px), &m)) return m.ascent;
  return 0;
}

int Canvas::DisplayLineHeight(int size_px) const {
  if (!display_font_ready_ || display_font_file_.empty()) return LineHeight(size_px);
  return LineHeightIn(true, size_px);
}

int Canvas::DisplayAscent(int size_px) const {
  if (!display_font_ready_ || display_font_file_.empty()) return Ascent(size_px);
  return AscentIn(true, size_px);
}

// ---------------------------------------------------------------------------
// Pixels
// ---------------------------------------------------------------------------
void Canvas::Resize(int w, int h) {
  w = ClampInt(w, 0, kMaxDimension);
  h = ClampInt(h, 0, kMaxDimension);
  if (w == w_ && h == h_ &&
      pixels_.size() == static_cast<size_t>(w) * static_cast<size_t>(h) * 4u) {
    return;  // same size: keep the contents, that is the whole point
  }
  w_ = w;
  h_ = h;
  if (w == 0 || h == 0) {
    std::vector<uint8_t>().swap(pixels_);
    return;
  }
  try {
    pixels_.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4u, 0u);
  } catch (const std::bad_alloc&) {
    std::vector<uint8_t>().swap(pixels_);
    w_ = 0;
    h_ = 0;
  }
}

void Canvas::BlendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
  if (x < 0 || y < 0 || x >= w_ || y >= h_ || a == 0) return;
  const size_t i = (static_cast<size_t>(y) * static_cast<size_t>(w_) +
                    static_cast<size_t>(x)) * 4u;
  if (i + 3 >= pixels_.size()) return;  // defensive: buffer must match w_/h_
  uint8_t* p = &pixels_[i];
  if (a == 255) {
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = 255;
    return;
  }
  // Premultiplied source over premultiplied destination, scaled by (1 - a).
  const int inv = 255 - a;
  p[0] = static_cast<uint8_t>(std::min<int>(255, Mul8(r, a) + Mul8(p[0], inv)));
  p[1] = static_cast<uint8_t>(std::min<int>(255, Mul8(g, a) + Mul8(p[1], inv)));
  p[2] = static_cast<uint8_t>(std::min<int>(255, Mul8(b, a) + Mul8(p[2], inv)));
  p[3] = static_cast<uint8_t>(std::min<int>(255, a + Mul8(p[3], inv)));
}

void Canvas::Clear(Rgba color) {
  if (pixels_.empty() || w_ <= 0 || h_ <= 0) return;
  const int a = Channel(color, 0);
  if (a == 0) {
    std::memset(pixels_.data(), 0, pixels_.size());
    return;
  }
  // Clear overwrites rather than blends, so store the premultiplied colour.
  const uint8_t r = Mul8(Channel(color, 24), a);
  const uint8_t g = Mul8(Channel(color, 16), a);
  const uint8_t b = Mul8(Channel(color, 8), a);
  const uint32_t packed = static_cast<uint32_t>(r) |
                          (static_cast<uint32_t>(g) << 8) |
                          (static_cast<uint32_t>(b) << 16) |
                          (static_cast<uint32_t>(a) << 24);
  uint32_t* dst = reinterpret_cast<uint32_t*>(pixels_.data());
  const size_t count = pixels_.size() / 4u;
  std::fill(dst, dst + count, packed);
}

void Canvas::ClearRect(int x, int y, int w, int h) {
  if (w <= 0 || h <= 0 || pixels_.empty() || w_ <= 0 || h_ <= 0) return;
  int64_t x0 = std::max<int64_t>(x, 0);
  int64_t y0 = std::max<int64_t>(y, 0);
  int64_t x1 = std::min<int64_t>(static_cast<int64_t>(x) + w, w_);
  int64_t y1 = std::min<int64_t>(static_cast<int64_t>(y) + h, h_);
  if (x0 >= x1 || y0 >= y1) return;
  const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4u;
  for (int64_t yy = y0; yy < y1; ++yy) {
    std::memset(&pixels_[(static_cast<size_t>(yy) * static_cast<size_t>(w_) +
                          static_cast<size_t>(x0)) *
                         4u],
                0, row_bytes);
  }
}

// ---------------------------------------------------------------------------
// Rectangles & Shapes
// ---------------------------------------------------------------------------
void Canvas::FillRect(int x, int y, int w, int h, Rgba color) {
  if (w <= 0 || h <= 0 || Channel(color, 0) == 0) return;
  if (pixels_.empty() || w_ <= 0 || h_ <= 0) return;
  // 64-bit so `x + w` cannot wrap when a caller passes INT_MAX extents.
  int64_t x0 = x, y0 = y;
  int64_t x1 = static_cast<int64_t>(x) + static_cast<int64_t>(w);
  int64_t y1 = static_cast<int64_t>(y) + static_cast<int64_t>(h);
  x0 = std::max<int64_t>(x0, 0);
  y0 = std::max<int64_t>(y0, 0);
  x1 = std::min<int64_t>(x1, w_);
  y1 = std::min<int64_t>(y1, h_);
  if (x0 >= x1 || y0 >= y1) return;  // entirely outside, or clipped to nothing

  const uint8_t r = Channel(color, 24);
  const uint8_t g = Channel(color, 16);
  const uint8_t b = Channel(color, 8);
  const uint8_t a = Channel(color, 0);
  const size_t count = static_cast<size_t>(x1 - x0);

  if (a == 255) {
    // Opaque fast path: the premultiplied form equals the plain colour bytes.
    const uint32_t packed = static_cast<uint32_t>(r) |
                            (static_cast<uint32_t>(g) << 8) |
                            (static_cast<uint32_t>(b) << 16) |
                            (static_cast<uint32_t>(255u) << 24);
    for (int64_t yy = y0; yy < y1; ++yy) {
      uint32_t* row = reinterpret_cast<uint32_t*>(
          &pixels_[(static_cast<size_t>(yy) * static_cast<size_t>(w_) +
                    static_cast<size_t>(x0)) * 4u]);
      std::fill(row, row + count, packed);
    }
    return;
  }

  // Translucent fast path: premultiply source once outside the pixel loop.
  const int sr = Mul8(r, a);
  const int sg = Mul8(g, a);
  const int sb = Mul8(b, a);
  const int inv = 255 - a;
  for (int64_t yy = y0; yy < y1; ++yy) {
    uint8_t* p = &pixels_[(static_cast<size_t>(yy) * static_cast<size_t>(w_) +
                           static_cast<size_t>(x0)) * 4u];
    for (size_t xx = 0; xx < count; ++xx, p += 4) {
      p[0] = static_cast<uint8_t>(std::min<int>(255, sr + Mul8(p[0], inv)));
      p[1] = static_cast<uint8_t>(std::min<int>(255, sg + Mul8(p[1], inv)));
      p[2] = static_cast<uint8_t>(std::min<int>(255, sb + Mul8(p[2], inv)));
      p[3] = static_cast<uint8_t>(std::min<int>(255, a + Mul8(p[3], inv)));
    }
  }
}

void Canvas::FillRectHGradient(int x, int y, int w, int h, Rgba left_color, Rgba right_color) {
  if (w <= 0 || h <= 0 || pixels_.empty() || w_ <= 0 || h_ <= 0) return;
  if (w == 1) {
    FillRect(x, y, w, h, left_color);
    return;
  }
  int64_t x0 = std::max<int64_t>(x, 0);
  int64_t y0 = std::max<int64_t>(y, 0);
  int64_t x1 = std::min<int64_t>(static_cast<int64_t>(x) + w, w_);
  int64_t y1 = std::min<int64_t>(static_cast<int64_t>(y) + h, h_);
  if (x0 >= x1 || y0 >= y1) return;

  const int lr = Channel(left_color, 24), lg = Channel(left_color, 16),
            lb = Channel(left_color, 8), la = Channel(left_color, 0);
  const int rr = Channel(right_color, 24), rg = Channel(right_color, 16),
            rb = Channel(right_color, 8), ra = Channel(right_color, 0);
  const float denom = static_cast<float>(w - 1);

  for (int64_t xx = x0; xx < x1; ++xx) {
    const float t = static_cast<float>(xx - x) / denom;
    const uint8_t cr = static_cast<uint8_t>(std::lround(lr + (rr - lr) * t));
    const uint8_t cg = static_cast<uint8_t>(std::lround(lg + (rg - lg) * t));
    const uint8_t cb = static_cast<uint8_t>(std::lround(lb + (rb - lb) * t));
    const uint8_t ca = static_cast<uint8_t>(std::lround(la + (ra - la) * t));
    if (ca == 0) continue;
    if (ca == 255) {
      for (int64_t yy = y0; yy < y1; ++yy) {
        uint8_t* p = &pixels_[(static_cast<size_t>(yy) * static_cast<size_t>(w_) +
                               static_cast<size_t>(xx)) * 4u];
        p[0] = cr;
        p[1] = cg;
        p[2] = cb;
        p[3] = 255;
      }
    } else {
      const int sr = Mul8(cr, ca), sg = Mul8(cg, ca), sb = Mul8(cb, ca);
      const int inv = 255 - ca;
      for (int64_t yy = y0; yy < y1; ++yy) {
        uint8_t* p = &pixels_[(static_cast<size_t>(yy) * static_cast<size_t>(w_) +
                               static_cast<size_t>(xx)) * 4u];
        p[0] = static_cast<uint8_t>(std::min<int>(255, sr + Mul8(p[0], inv)));
        p[1] = static_cast<uint8_t>(std::min<int>(255, sg + Mul8(p[1], inv)));
        p[2] = static_cast<uint8_t>(std::min<int>(255, sb + Mul8(p[2], inv)));
        p[3] = static_cast<uint8_t>(std::min<int>(255, ca + Mul8(p[3], inv)));
      }
    }
  }
}

void Canvas::FillRoundedRect(int x, int y, int w, int h, int radius, Rgba color) {
  if (w <= 0 || h <= 0 || Channel(color, 0) == 0 || pixels_.empty()) return;
  const int rad = std::min({std::max(0, radius), w / 2, h / 2});
  if (rad <= 0) {
    FillRect(x, y, w, h, color);
    return;
  }

  // Fill the non-corner regions with the fast FillRect path.
  FillRect(x, y + rad, w, h - 2 * rad, color);
  if (w > 2 * rad) {
    FillRect(x + rad, y, w - 2 * rad, rad, color);
    FillRect(x + rad, y + h - rad, w - 2 * rad, rad, color);
  }

  const uint8_t r = Channel(color, 24);
  const uint8_t g = Channel(color, 16);
  const uint8_t b = Channel(color, 8);
  const uint8_t a = Channel(color, 0);
  const float fr = static_cast<float>(rad);

  auto draw_corner = [&](int bx, int by, float cx, float cy) {
    for (int dy = 0; dy < rad; ++dy) {
      const int py = by + dy;
      if (py < 0 || py >= h_) continue;
      for (int dx = 0; dx < rad; ++dx) {
        const int px = bx + dx;
        if (px < 0 || px >= w_) continue;
        const float dist = std::hypot((px + 0.5f) - cx, (py + 0.5f) - cy);
        const float cov = std::clamp(fr - dist + 0.5f, 0.0f, 1.0f);
        const int aa = static_cast<int>(std::lround(a * cov));
        if (aa > 0) BlendPixel(px, py, r, g, b, static_cast<uint8_t>(aa));
      }
    }
  };

  draw_corner(x, y, static_cast<float>(x + rad), static_cast<float>(y + rad));
  draw_corner(x + w - rad, y, static_cast<float>(x + w - rad), static_cast<float>(y + rad));
  draw_corner(x, y + h - rad, static_cast<float>(x + rad), static_cast<float>(y + h - rad));
  draw_corner(x + w - rad, y + h - rad, static_cast<float>(x + w - rad),
              static_cast<float>(y + h - rad));
}

void Canvas::StrokeRoundedRect(int x, int y, int w, int h, int radius, int thickness,
                               Rgba color) {
  if (w <= 0 || h <= 0 || thickness <= 0 || Channel(color, 0) == 0 || pixels_.empty()) {
    return;
  }
  const int rad = std::min({std::max(0, radius), w / 2, h / 2});
  if (rad <= 0) {
    StrokeRect(x, y, w, h, thickness, color);
    return;
  }
  const int ti = std::min(thickness, std::min(w, h) / 2);
  if (ti <= 0) return;

  // Straight edges between the corner quadrants.
  if (w > 2 * rad) {
    FillRect(x + rad, y, w - 2 * rad, ti, color);
    FillRect(x + rad, y + h - ti, w - 2 * rad, ti, color);
  }
  if (h > 2 * rad) {
    FillRect(x, y + rad, ti, h - 2 * rad, color);
    FillRect(x + w - ti, y + rad, ti, h - 2 * rad, color);
  }

  const uint8_t r = Channel(color, 24);
  const uint8_t g = Channel(color, 16);
  const uint8_t b = Channel(color, 8);
  const uint8_t a = Channel(color, 0);
  const float fr_out = static_cast<float>(rad);
  const float fr_in = std::max(0.0f, static_cast<float>(rad - ti));

  auto draw_corner = [&](int bx, int by, float cx, float cy) {
    for (int dy = 0; dy < rad; ++dy) {
      const int py = by + dy;
      if (py < 0 || py >= h_) continue;
      for (int dx = 0; dx < rad; ++dx) {
        const int px = bx + dx;
        if (px < 0 || px >= w_) continue;
        const float dist = std::hypot((px + 0.5f) - cx, (py + 0.5f) - cy);
        const float cov_out = std::clamp(fr_out - dist + 0.5f, 0.0f, 1.0f);
        const float cov_in = fr_in > 0.0f ? std::clamp(fr_in - dist + 0.5f, 0.0f, 1.0f) : 0.0f;
        const float cov = std::max(0.0f, cov_out - cov_in);
        const int aa = static_cast<int>(std::lround(a * cov));
        if (aa > 0) BlendPixel(px, py, r, g, b, static_cast<uint8_t>(aa));
      }
    }
  };

  draw_corner(x, y, static_cast<float>(x + rad), static_cast<float>(y + rad));
  draw_corner(x + w - rad, y, static_cast<float>(x + w - rad), static_cast<float>(y + rad));
  draw_corner(x, y + h - rad, static_cast<float>(x + rad), static_cast<float>(y + h - rad));
  draw_corner(x + w - rad, y + h - rad, static_cast<float>(x + w - rad),
              static_cast<float>(y + h - rad));
}

void Canvas::FillCircle(int cx, int cy, int radius, Rgba color) {
  if (radius <= 0 || Channel(color, 0) == 0 || pixels_.empty()) return;
  const int64_t x0 = std::max<int64_t>(cx - radius - 1, 0);
  const int64_t y0 = std::max<int64_t>(cy - radius - 1, 0);
  const int64_t x1 = std::min<int64_t>(cx + radius + 2, w_);
  const int64_t y1 = std::min<int64_t>(cy + radius + 2, h_);
  if (x0 >= x1 || y0 >= y1) return;

  const uint8_t r = Channel(color, 24);
  const uint8_t g = Channel(color, 16);
  const uint8_t b = Channel(color, 8);
  const uint8_t a = Channel(color, 0);
  const float fr = static_cast<float>(radius);
  const float fcx = static_cast<float>(cx) + 0.5f;
  const float fcy = static_cast<float>(cy) + 0.5f;

  for (int64_t py = y0; py < y1; ++py) {
    for (int64_t px = x0; px < x1; ++px) {
      const float dist = std::hypot((px + 0.5f) - fcx, (py + 0.5f) - fcy);
      const float cov = std::clamp(fr - dist + 0.5f, 0.0f, 1.0f);
      const int aa = static_cast<int>(std::lround(a * cov));
      if (aa > 0) BlendPixel(static_cast<int>(px), static_cast<int>(py), r, g, b, static_cast<uint8_t>(aa));
    }
  }
}

void Canvas::StrokeRect(int x, int y, int w, int h, int thickness, Rgba color) {
  if (w <= 0 || h <= 0 || thickness <= 0 || pixels_.empty()) return;
  // Bands at least as thick as the box degenerate to a filled rect; doing that
  // explicitly avoids computing negative inner spans.
  const int64_t t = thickness;
  if (t * 2 >= static_cast<int64_t>(w) || t * 2 >= static_cast<int64_t>(h)) {
    FillRect(x, y, w, h, color);
    return;
  }
  const int ti = thickness;
  FillRect(x, y, w, ti, color);                             // top
  FillRect(x, y + h - ti, w, ti, color);                    // bottom
  FillRect(x, y + ti, ti, h - 2 * ti, color);               // left
  FillRect(x + (w - ti), y + ti, ti, h - 2 * ti, color);    // right
}

void Canvas::HLine(int x, int y, int w, Rgba color) {
  FillRect(x, y, w, 1, color);  // clipping and the w<=0 case live in FillRect
}

// ---------------------------------------------------------------------------
// Text
// ---------------------------------------------------------------------------
int Canvas::DrawText(int x, int y, const char* utf8, Rgba color, int size_px) {
  return DrawTextIn(false, x, y, utf8, color, size_px);
}

int Canvas::DrawDisplayText(int x, int y, const char* utf8, Rgba color, int size_px) {
  if (!display_font_ready_ || display_font_file_.empty()) {
    return DrawText(x, y, utf8, color, size_px);
  }
  return DrawTextIn(true, x, y, utf8, color, size_px);
}

int Canvas::DrawTextIn(bool display, int x, int y, const char* utf8, Rgba color,
                       int size_px) {
  const bool ready = display ? display_font_ready_ : font_ready_;
  // No font, no text: the caller renders the menu without labels instead.
  if (!ready || utf8 == nullptr || *utf8 == '\0') return x;
  // A zero-size canvas has nowhere to put pixels, so a draw is a no-op and the
  // pen does not advance; MeasureText returns 0 to match (see below).
  if (w_ <= 0 || h_ <= 0) return x;
  FontEntry* fe = EnsureFontIn(display, size_px);
  if (fe == nullptr || fe->face == nullptr) return x;

  const uint8_t r = Channel(color, 24);
  const uint8_t g = Channel(color, 16);
  const uint8_t b = Channel(color, 8);
  const int ca = Channel(color, 0);

  const uint8_t* s = reinterpret_cast<const uint8_t*>(utf8);
  const size_t len = std::strlen(utf8);
  size_t i = 0;
  float pen = 0.0f;
  GlyphBitmap scratch;

  while (i < len) {
    uint32_t cp = 0;
    const size_t used = DecodeUtf8(s + i, len - i, &cp);
    if (used == 0) break;
    i += used;
    if (IsControl(cp)) continue;

    const GlyphBitmap* gl = GetGlyph(fe->face, fe->size_px, fe->scale, cp, &scratch);
    if (gl == nullptr) continue;

    // The glyph is drawn at the pen position it started from, rounded once, so
    // the drawn run ends exactly where MeasureText says it does.
    const int origin = x + static_cast<int>(std::lround(pen));
    pen += gl->advance;
    if (gl->w <= 0 || gl->h <= 0 || gl->coverage.empty() || ca == 0) continue;

    const int gx = origin + gl->xoff;
    const int gy = y + gl->yoff;
    const int row0 = std::max(0, -gy);
    const int row1 = std::min(gl->h, h_ - gy);
    const int col0 = std::max(0, -gx);
    const int col1 = std::min(gl->w, w_ - gx);
    if (row0 >= row1 || col0 >= col1) continue;

    for (int row = row0; row < row1; ++row) {
      const int py = gy + row;
      const uint8_t* src = &gl->coverage[static_cast<size_t>(row) * gl->w];
      uint8_t* dst = &pixels_[(static_cast<size_t>(py) * static_cast<size_t>(w_) +
                               static_cast<size_t>(gx + col0)) * 4u];
      for (int col = col0; col < col1; ++col, dst += 4) {
        const int cov = src[col];
        if (cov == 0) continue;
        const int a = ca >= 255 ? cov : (cov * ca + 127) / 255;
        if (a == 0) continue;
        if (a >= 255) {
          dst[0] = r;
          dst[1] = g;
          dst[2] = b;
          dst[3] = 255;
        } else {
          const int inv = 255 - a;
          dst[0] = static_cast<uint8_t>(std::min<int>(255, Mul8(r, a) + Mul8(dst[0], inv)));
          dst[1] = static_cast<uint8_t>(std::min<int>(255, Mul8(g, a) + Mul8(dst[1], inv)));
          dst[2] = static_cast<uint8_t>(std::min<int>(255, Mul8(b, a) + Mul8(dst[2], inv)));
          dst[3] = static_cast<uint8_t>(std::min<int>(255, a + Mul8(dst[3], inv)));
        }
      }
    }
  }
  return x + static_cast<int>(std::lround(pen));
}

int Canvas::MeasureText(const char* utf8, int size_px) const {
  return MeasureTextIn(false, utf8, size_px);
}

int Canvas::MeasureDisplayText(const char* utf8, int size_px) const {
  if (!display_font_ready_ || display_font_file_.empty()) {
    return MeasureText(utf8, size_px);
  }
  return MeasureTextIn(true, utf8, size_px);
}

int Canvas::MeasureTextIn(bool display, const char* utf8, int size_px) const {
  const bool ready = display ? display_font_ready_ : font_ready_;
  const std::vector<uint8_t>& font_file = display ? display_font_file_ : font_file_;
  if (!ready || utf8 == nullptr || *utf8 == '\0') return 0;
  // Matches DrawText's zero-size no-op, so "draw advances exactly MeasureText"
  // stays true on a degenerate canvas as well.
  if (w_ <= 0 || h_ <= 0) return 0;

  stbtt_fontinfo fi;
  FontMetrics m;
  const FontEntry* fe = FontIn(display, size_px);
  const void* face = nullptr;
  float scale = 0.0f;
  int px = 0;
  if (fe != nullptr) {
    face = fe->face;
    scale = fe->scale;
    px = fe->size_px;
  } else {
    px = ClampPx(size_px);
    if (!ComputeMetrics(font_file, &fi, px, &m)) return 0;
    face = &fi;
    scale = m.scale;
  }
  const stbtt_fontinfo* info = static_cast<const stbtt_fontinfo*>(face);
  if (info == nullptr) return 0;

  // Const: read the atlas if it has the glyph, otherwise use raw metrics (same
  // advance maths either way, so the result matches a later DrawText).
  GlyphMap& cache = GlyphCache();
  const uint8_t* s = reinterpret_cast<const uint8_t*>(utf8);
  const size_t len = std::strlen(utf8);
  size_t i = 0;
  float pen = 0.0f;

  while (i < len) {
    uint32_t cp = 0;
    const size_t used = DecodeUtf8(s + i, len - i, &cp);
    if (used == 0) break;
    i += used;
    if (IsControl(cp)) continue;

    const auto found = cache.find(GlyphKey{face, px, cp});
    if (found != cache.end()) {
      pen += found->second.advance;
    } else {
      pen += GlyphAdvance(info, scale, cp);
    }
  }
  return static_cast<int>(std::lround(pen));
}

// ---------------------------------------------------------------------------
// PPM dump
// ---------------------------------------------------------------------------
bool Canvas::DumpPpm(const char* path, Rgba background) const {
  if (path == nullptr || w_ <= 0 || h_ <= 0 ||
      pixels_.size() < static_cast<size_t>(w_) * static_cast<size_t>(h_) * 4u) {
    return false;
  }
  // `background` is non-premultiplied; premultiply it once and composite the
  // canvas over it (the canvas is a flat backdrop, so alpha is uniform there).
  const int ba = Channel(background, 0);
  const int br = Mul8(Channel(background, 24), ba);
  const int bg = Mul8(Channel(background, 16), ba);
  const int bb = Mul8(Channel(background, 8), ba);

  try {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out << "P6\n" << w_ << " " << h_ << "\n255\n";
    if (!out) return false;

    std::vector<uint8_t> row(static_cast<size_t>(w_) * 3u);
    for (int y = 0; y < h_; ++y) {
      const uint8_t* src = &pixels_[static_cast<size_t>(y) * static_cast<size_t>(w_) * 4u];
      for (int x = 0; x < w_; ++x) {
        const int a = src[x * 4 + 3];
        const int inv = 255 - a;
        // dst = src_pm + background_pm * (1 - src_a)
        const int rr = src[x * 4 + 0] + Mul8(br, inv);
        const int gg = src[x * 4 + 1] + Mul8(bg, inv);
        const int cc = src[x * 4 + 2] + Mul8(bb, inv);
        row[static_cast<size_t>(x) * 3u + 0] = static_cast<uint8_t>(std::min(255, rr));
        row[static_cast<size_t>(x) * 3u + 1] = static_cast<uint8_t>(std::min(255, gg));
        row[static_cast<size_t>(x) * 3u + 2] = static_cast<uint8_t>(std::min(255, cc));
      }
      out.write(reinterpret_cast<const char*>(row.data()),
                static_cast<std::streamsize>(row.size()));
      if (!out) return false;
    }
    out.flush();
    if (!out) return false;
    out.close();
    return out.good() || out.eof();
  } catch (const std::bad_alloc&) {
    return false;
  }
}

}  // namespace platform
}  // namespace phx
