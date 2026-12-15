// CPU-side drawing surface for the launcher overlay.
//
// The overlay is drawn with Vulkan, but almost none of that complexity belongs
// in the renderer: everything is rasterised here into one premultiplied RGBA8
// canvas with a tiny software rasteriser, and the Vulkan side only uploads the
// canvas as a texture and draws a single quad.  That keeps the Vulkan code to
// one pipeline and one dynamic vertex buffer, and -- more importantly -- it
// means the whole menu can be tested without a GPU, a swapchain, or a
// compositor: dump the canvas to a PPM and look at it.
//
// Text is drawn with stb_truetype from a CJK font, because the menu has to
// render Chinese labels and the system fonts on a typical Linux install are
// Latin-only.
#ifndef PHX_PLATFORM_OVERLAY_CANVAS_H
#define PHX_PLATFORM_OVERLAY_CANVAS_H

#include <cstdint>
#include <string>
#include <vector>

namespace phx {
namespace platform {

// 0xRRGGBBAA, non-premultiplied on input; the canvas stores premultiplied.
using Rgba = uint32_t;

inline constexpr Rgba kRgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
  return (uint32_t(r) << 24) | (uint32_t(g) << 16) | (uint32_t(b) << 8) | a;
}

class Canvas {
 public:
  Canvas() = default;
  ~Canvas();
  Canvas(const Canvas&) = delete;
  Canvas& operator=(const Canvas&) = delete;

  // Opens the font.  `font_path` may point at a .ttc collection (the shipped
  // Noto Sans CJK is one) or a single .ttf/.otf.  Returns false with *why filled
  // in when the file is missing or unusable -- the caller then renders the menu
  // without text rather than failing to start the game.
  bool Init(const char* font_path, std::string* why);

  // Optional second face for short display strings (the accuracy readout).
  // Failure is non-fatal: the display methods fall back to the primary font.
  bool InitDisplayFont(const char* font_path, std::string* why);

  // Frees the font and the pixel buffer.
  void Shutdown();

  bool ready() const { return font_ready_; }

  // Resizes to w*h pixels, zero-filled and fully transparent.  Cheap to call
  // every frame with the same size: it only reallocates when the size changes.
  void Resize(int w, int h);

  // Fills the whole canvas.  Opaque black here is what "discard the game
  // frames" looks like: the overlay covers the game's surface while the window
  // is being dragged.
  void Clear(Rgba color);

  // Clears a rectangle directly to transparent zero (for fast partial HUD updates).
  void ClearRect(int x, int y, int w, int h);

  // Filled rectangle, clipped to the canvas.
  void FillRect(int x, int y, int w, int h, Rgba color);

  // Horizontal linear gradient rectangle, clipped to the canvas.
  void FillRectHGradient(int x, int y, int w, int h, Rgba left_color, Rgba right_color);

  // Anti-aliased rounded rectangle fill and outline.
  void FillRoundedRect(int x, int y, int w, int h, int radius, Rgba color);
  void StrokeRoundedRect(int x, int y, int w, int h, int radius, int thickness, Rgba color);

  // Anti-aliased filled circle.
  void FillCircle(int cx, int cy, int radius, Rgba color);

  // Rectangle outline drawn *inside* the given rect.
  void StrokeRect(int x, int y, int w, int h, int thickness, Rgba color);

  // A 1px horizontal line; used for the game's slanted separators.
  void HLine(int x, int y, int w, Rgba color);

  // Draws UTF-8 text with its baseline at `y`.  Glyphs are cached in an atlas
  // sized for the canvas, so repeated draws of the same string are cheap.
  // Returns the pen x after the last glyph.
  int DrawText(int x, int y, const char* utf8, Rgba color, int size_px);

  // Advance width of `utf8` at `size_px`, in pixels.
  int MeasureText(const char* utf8, int size_px) const;

  // Distance between baselines for `size_px`.
  int LineHeight(int size_px) const;

  // Ascent above the baseline for `size_px`, in pixels (positive).
  int Ascent(int size_px) const;

  // Same text API using the optional display face, falling back to the
  // primary face when it was not loaded.
  int DrawDisplayText(int x, int y, const char* utf8, Rgba color, int size_px);
  int MeasureDisplayText(const char* utf8, int size_px) const;
  int DisplayLineHeight(int size_px) const;
  int DisplayAscent(int size_px) const;

  int width() const { return w_; }
  int height() const { return h_; }

  // Premultiplied RGBA8, row-major, `width()*4` bytes per row, no padding.
  const uint8_t* pixels() const { return pixels_.empty() ? nullptr : pixels_.data(); }

  // Writes a binary PPM (P6) of the canvas composited over `background`, for
  // eyeballing the menu without a compositor.  Returns false if it cannot write.
  bool DumpPpm(const char* path, Rgba background) const;

 private:
  struct FontEntry {
    void* face = nullptr;   // stbtt_fontinfo*
    int size_px = 0;
    float scale = 0.0f;
    int ascent = 0;
    int descent = 0;
    int line_gap = 0;
  };
  const FontEntry* Font(int size_px) const;
  FontEntry* EnsureFont(int size_px);
  const FontEntry* FontIn(bool display, int size_px) const;
  FontEntry* EnsureFontIn(bool display, int size_px);
  bool LoadFontFile(const char* font_path, std::vector<uint8_t>* file,
                    std::vector<FontEntry>* fonts, bool* ready, int* face_count,
                    std::string* why);
  int MeasureTextIn(bool display, const char* utf8, int size_px) const;
  int DrawTextIn(bool display, int x, int y, const char* utf8, Rgba color, int size_px);
  int LineHeightIn(bool display, int size_px) const;
  int AscentIn(bool display, int size_px) const;
  void BlendPixel(int x, int y, uint8_t r, uint8_t g, uint8_t b, uint8_t a);

  std::vector<uint8_t> pixels_;
  int w_ = 0;
  int h_ = 0;
  bool font_ready_ = false;
  std::vector<uint8_t> font_file_;
  int face_count_ = 0;
  std::vector<FontEntry> fonts_;
  bool display_font_ready_ = false;
  std::vector<uint8_t> display_font_file_;
  std::vector<FontEntry> display_fonts_;
};

}  // namespace platform
}  // namespace phx

#endif  // PHX_PLATFORM_OVERLAY_CANVAS_H
