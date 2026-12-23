#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "esphome/components/display/display.h"
#include "esphome/components/font/font.h"
#include "esphome/components/unicode/unicode.h"

namespace printsphere {

// A 240x240 logical drawing surface backed by one small, packed rectangle.
// It is deliberately NOT registered with App: the owner schedules begin(),
// draws a scene through the ordinary ESPHome Display API, then transmits pixels()
// with physical_display.draw_pixels_at(..., COLOR_BITNESS_565, true).
// Screen rotation belongs to that physical display, never to this canvas.
class StripCanvas final : public esphome::display::Display {
 public:
  static constexpr int SCREEN_WIDTH = 240;
  static constexpr int SCREEN_HEIGHT = 240;
  static constexpr int MAX_ROWS = 32;
  static constexpr std::size_t MAX_PIXELS = SCREEN_WIDTH * MAX_ROWS;

  StripCanvas() {
    // Display's clipping API uses a vector. Reserve its tiny stack once, not
    // during repeated frames. Pixel storage below is embedded and never grows.
    this->clipping_rectangle_.reserve(4);
    this->auto_clear_enabled_ = false;
  }

  StripCanvas(const StripCanvas &) = delete;
  StripCanvas &operator=(const StripCanvas &) = delete;

  void setup() override {}
  void update() override {}
  int get_width() override { return SCREEN_WIDTH; }
  int get_height() override { return SCREEN_HEIGHT; }
  esphome::display::DisplayType get_display_type() override {
    return esphome::display::DISPLAY_TYPE_COLOR;
  }
  void set_rotation(esphome::display::DisplayRotation) override {
    this->rotation_ = esphome::display::DISPLAY_ROTATION_0_DEGREES;
  }
  bool pixel_axes_swapped() const override { return false; }

  // Select a screen-space rectangle and clear it to background. Rectangles may
  // be taller than MAX_ROWS if narrow enough, but may never exceed MAX_PIXELS.
  // Off-screen parts are clipped. An empty/oversized rectangle is rejected;
  // callers MUST skip their render/transfer when false is returned.
  bool begin(int x, int y, int width, int height,
             esphome::Color background = esphome::Color(0, 8, 16)) {
    this->clear_clipping_();
    this->x_ = this->y_ = this->width_ = this->height_ = 0;
    if (width <= 0 || height <= 0) {
      this->start_clipping(esphome::display::Rect(0, 0, 0, 0));
      return false;
    }
    // Widen addition before clipping so malformed coordinates cannot overflow.
    const int left = static_cast<int>(std::clamp<int64_t>(x, 0, SCREEN_WIDTH));
    const int top = static_cast<int>(std::clamp<int64_t>(y, 0, SCREEN_HEIGHT));
    const int right = static_cast<int>(std::clamp<int64_t>(
        static_cast<int64_t>(x) + width, 0, SCREEN_WIDTH));
    const int bottom = static_cast<int>(std::clamp<int64_t>(
        static_cast<int64_t>(y) + height, 0, SCREEN_HEIGHT));
    const int clipped_width = right - left;
    const int clipped_height = bottom - top;
    if (clipped_width <= 0 || clipped_height <= 0 ||
        static_cast<std::size_t>(clipped_width) * clipped_height > MAX_PIXELS) {
      this->start_clipping(esphome::display::Rect(0, 0, 0, 0));
      return false;
    }
    this->x_ = left;
    this->y_ = top;
    this->width_ = clipped_width;
    this->height_ = clipped_height;
    this->start_clipping(esphome::display::Rect(
        this->x_, this->y_, this->width_, this->height_));
    std::fill_n(this->storage_, this->pixel_count(), pack_color(background));
    return true;
  }

  int x() const { return this->x_; }
  int y() const { return this->y_; }
  int width() const { return this->width_; }
  int height() const { return this->height_; }
  std::size_t pixel_count() const {
    return static_cast<std::size_t>(this->width_) * this->height_;
  }
  std::size_t byte_count() const { return this->pixel_count() * 2U; }
  uint8_t *pixels() { return reinterpret_cast<uint8_t *>(this->storage_); }
  const uint8_t *pixels() const {
    return reinterpret_cast<const uint8_t *>(this->storage_);
  }
  // Values here are memory-ready big-endian words, not native numeric RGB565.
  uint16_t *data565() { return this->storage_; }
  const uint16_t *data565() const { return this->storage_; }

  // Useful for rejecting whole labels/shapes before their rasterization.
  bool intersects(int x, int y, int width, int height) const {
    return this->width_ > 0 && this->height_ > 0 && width > 0 && height > 0 &&
           static_cast<int64_t>(x) + width > this->x_ &&
           static_cast<int64_t>(y) + height > this->y_ &&
           x < this->x_ + this->width_ && y < this->y_ + this->height_;
  }

  using esphome::display::Display::draw_pixel_at;
  using esphome::display::Display::draw_pixels_at;
  using esphome::display::Display::print;

  void draw_pixel_at(int x, int y, esphome::Color color) override {
    const int local_x = x - this->x_;
    const int local_y = y - this->y_;
    if (static_cast<unsigned>(local_x) >= static_cast<unsigned>(this->width_) ||
        static_cast<unsigned>(local_y) >= static_cast<unsigned>(this->height_) ||
        this->is_point_clipped(x, y)) {
      return;
    }
    this->storage_[static_cast<std::size_t>(local_y) * this->width_ + local_x] =
        pack_color(color);
  }

  // Fill honors additional nested clipping without allocating or feeding the
  // watchdog per pixel. The scheduler bounds each complete strip's work.
  void fill(esphome::Color color) override {
    int left, top, right, bottom;
    if (!this->effective_rect_(left, top, right, bottom))
      return;
    const uint16_t packed = pack_color(color);
    for (int y = top; y < bottom; ++y) {
      std::fill_n(this->storage_ + (y - this->y_) * this->width_ + left - this->x_,
                  right - left, packed);
    }
  }

  // Display's default shapes enumerate every pixel of the complete shape,
  // even when almost all of it falls outside this strip. Clip BEFORE filling
  // spans so a scene costs the same amount of pixel work at every strip size.
  void filled_rectangle(int x, int y, int width, int height,
                        esphome::Color color) {
    if (width <= 0 || height <= 0)
      return;
    int left, top, right, bottom;
    if (!this->effective_rect_(left, top, right, bottom))
      return;
    left = std::max(left, x);
    top = std::max(top, y);
    right = static_cast<int>(std::min<int64_t>(right, static_cast<int64_t>(x) + width));
    bottom = static_cast<int>(std::min<int64_t>(bottom, static_cast<int64_t>(y) + height));
    if (left >= right || top >= bottom)
      return;
    const uint16_t packed = pack_color(color);
    for (int row = top; row < bottom; ++row)
      std::fill_n(this->storage_ + (row - this->y_) * this->width_ + left - this->x_,
                  right - left, packed);
  }

  void filled_circle(int center_x, int center_y, int radius,
                     esphome::Color color) {
    if (radius < 0)
      return;
    int left, top, right, bottom;
    if (!this->effective_rect_(left, top, right, bottom) ||
        static_cast<int64_t>(center_x) + radius < left ||
        static_cast<int64_t>(center_x) - radius >= right ||
        static_cast<int64_t>(center_y) + radius < top ||
        static_cast<int64_t>(center_y) - radius >= bottom)
      return;
    const uint16_t packed = pack_color(color);
    // This is ESPHome Display::filled_circle's integer midpoint recurrence.
    // The explicit corner writes in Display are already covered by its two
    // spans; removing those duplicate writes does not change the raster.
    int dx = -radius;
    int dy = 0;
    int err = 2 - 2 * radius;
    do {
      const int span_left = std::max(left, center_x + dx);
      const int span_right = std::min(right, center_x - dx + 1);
      const int lower = center_y + dy;
      const int upper = center_y - dy;
      if (span_left < span_right) {
        if (lower >= top && lower < bottom)
          std::fill_n(this->storage_ + (lower - this->y_) * this->width_ + span_left - this->x_,
                      span_right - span_left, packed);
        if (upper != lower && upper >= top && upper < bottom)
          std::fill_n(this->storage_ + (upper - this->y_) * this->width_ + span_left - this->x_,
                      span_right - span_left, packed);
      }
      int e2 = err;
      if (e2 < dy) {
        err += ++dy * 2 + 1;
        if (-dx == dy && e2 <= dx)
          e2 = 0;
      }
      if (e2 > dx)
        err += ++dx * 2 + 1;
    } while (dx <= 0);
  }

  // All bundled fonts are 4bpp. ESPHome's Font::print decodes and float-blends
  // a whole glyph before draw_pixel_at can reject clipped pixels. Seek directly
  // to visible nibbles and build its EXACT RGB565 blend palette once per label.
  // This retains all 16 antialiasing levels without per-pixel floating point.
  void print(int x, int y, esphome::font::Font *font, esphome::Color color,
             esphome::display::TextAlign align, const char *text,
             esphome::Color background = esphome::Color::BLACK) {
    if (font == nullptr || text == nullptr || *text == '\0')
      return;
    if (font->get_bpp() != 4) {
      esphome::display::Display::print(x, y, font, color, align, text, background);
      return;
    }
    int left, top, right, bottom;
    if (!this->effective_rect_(left, top, right, bottom))
      return;
    int x_at, y_start, width, height;
    this->get_text_bounds(x, y, text, font, align, &x_at, &y_start, &width, &height);
    // The same white/muted/accent labels recur in animation ROIs. Reuse their
    // exact ESPHome-compatible blend tables instead of repeating 42 soft-float
    // channel blends on the C3 for every label in every frame.
    const uint16_t *palette = this->font_palette_(color, background);
    for (;;) {
      size_t length;
      const auto codepoint = esphome::unicode::extract_unicode_codepoint(text, &length);
      if (length == 0)
        break;
      text += length;
      const auto *glyph = font->find_glyph(codepoint);
      if (glyph == nullptr) {
        // Match Font's placeholder and advance for unsupported characters.
        const auto &glyphs = font->get_glyphs();
        if (!glyphs.empty()) {
          this->rectangle(x_at, y_start, glyphs[0].advance, font->get_height(), color);
          x_at += glyphs[0].advance;
        }
        continue;
      }
      const int glyph_left = x_at + glyph->offset_x;
      const int glyph_top = y_start + glyph->offset_y;
      const int x0 = std::max(left, glyph_left);
      const int y0 = std::max(top, glyph_top);
      const int x1 = std::min(right, glyph_left + glyph->width);
      const int y1 = std::min(bottom, glyph_top + glyph->height);
      if (x0 < x1 && y0 < y1) {
        for (int row = y0; row < y1; ++row) {
          size_t pixel = static_cast<size_t>(row - glyph_top) * glyph->width + x0 - glyph_left;
          uint16_t *dest = this->storage_ + (row - this->y_) * this->width_ + x0 - this->x_;
          for (int col = x0; col < x1; ++col, ++pixel, ++dest) {
            const uint8_t data = esphome::progmem_read_byte(glyph->data + (pixel >> 1));
            const unsigned value = (pixel & 1U) ? data & 15U : data >> 4;
            if (value != 0)
              *dest = palette[value];
          }
        }
      }
      x_at += glyph->advance;
    }
  }

  static uint16_t pack_color(esphome::Color color) {
    const uint16_t value = static_cast<uint16_t>(
        ((color.r & 0xF8U) << 8U) | ((color.g & 0xFCU) << 3U) | (color.b >> 3U));
    const uint8_t bytes[2] = {static_cast<uint8_t>(value >> 8U),
                              static_cast<uint8_t>(value)};
    uint16_t packed;
    std::memcpy(&packed, bytes, sizeof(packed));
    return packed;
  }

 protected:
  int get_width_internal() override { return SCREEN_WIDTH; }
  int get_height_internal() override { return SCREEN_HEIGHT; }

  // New ESPHome 2026.11 block API: override this, not the deprecated ColorOrder
  // draw_pixels_at overload. RGB565 is clipped and copied as a packed block;
  // foreign formats fall back through Display's own correct color conversion.
  void draw_pixels_internal(int x_start, int y_start, int w, int h,
                            const uint8_t *ptr,
                            esphome::display::ColorBitness bitness,
                            bool big_endian, int x_offset, int y_offset,
                            int x_pad) override {
    if (ptr == nullptr || w <= 0 || h <= 0 || x_offset < 0 || y_offset < 0 ||
        x_pad < 0)
      return;
    int left, top, right, bottom;
    if (!this->effective_rect_(left, top, right, bottom))
      return;
    left = std::max(left, x_start);
    top = std::max(top, y_start);
    right = static_cast<int>(std::min<int64_t>(right, static_cast<int64_t>(x_start) + w));
    bottom = static_cast<int>(std::min<int64_t>(bottom, static_cast<int64_t>(y_start) + h));
    if (left >= right || top >= bottom)
      return;

    const std::size_t stride = static_cast<std::size_t>(x_offset) + w + x_pad;
    const int skip_x = left - x_start;
    const int skip_y = top - y_start;
    const int draw_width = right - left;
    const int draw_height = bottom - top;
    if (bitness == esphome::display::COLOR_BITNESS_565) {
      for (int row = 0; row < draw_height; ++row) {
        const uint8_t *source = ptr +
            ((static_cast<std::size_t>(y_offset) + skip_y + row) * stride +
             x_offset + skip_x) * 2U;
        uint8_t *target = this->pixels() +
            (static_cast<std::size_t>(top + row - this->y_) * this->width_ +
             left - this->x_) * 2U;
        if (big_endian) {
          std::memcpy(target, source, static_cast<std::size_t>(draw_width) * 2U);
        } else {
          // Online images can be little-endian. Swap bytes directly rather
          // than unpacking each color to 8 bits and quantizing it again.
          for (int col = 0; col < draw_width; ++col) {
            target[2 * col] = source[2 * col + 1];
            target[2 * col + 1] = source[2 * col];
          }
        }
      }
      return;
    }

    // Preserve the original source stride after clipping. This bounds the
    // slower conversion path to the active rectangle, rather than the image.
    const int source_left = x_offset + skip_x;
    const int source_pad = static_cast<int>(stride) - source_left - draw_width;
    esphome::display::Display::draw_pixels_internal(
        left, top, draw_width, draw_height, ptr, bitness, big_endian,
        source_left, y_offset + skip_y, source_pad);
  }

 private:
  struct FontPalette {
    uint32_t foreground{0}, background{0};
    uint16_t pixels[16]{};
    bool valid{false};
  };
  const uint16_t *font_palette_(esphome::Color color, esphome::Color background) {
    const uint32_t fg=(uint32_t(color.r)<<16)|(uint32_t(color.g)<<8)|color.b;
    const uint32_t bg=(uint32_t(background.r)<<16)|(uint32_t(background.g)<<8)|background.b;
    for (const auto &entry : font_palettes_)
      if (entry.valid && entry.foreground==fg && entry.background==bg)
        return entry.pixels;
    auto &entry=font_palettes_[next_font_palette_];
    next_font_palette_=(next_font_palette_+1U)%4U;
    entry.foreground=fg;entry.background=bg;entry.valid=true;
    entry.pixels[0]=pack_color(background); // Zero coverage is not written.
    entry.pixels[15]=pack_color(color);
    const float dr=float(color.r)-float(background.r);
    const float dg=float(color.g)-float(background.g);
    const float db=float(color.b)-float(background.b);
    for (unsigned value=1;value<15;++value) {
      const float on=float(value)/15.0f;
      entry.pixels[value]=pack_color(esphome::Color(
          static_cast<uint8_t>(dr*on+float(background.r)),
          static_cast<uint8_t>(dg*on+float(background.g)),
          static_cast<uint8_t>(db*on+float(background.b))));
    }
    return entry.pixels;
  }

  bool effective_rect_(int &left, int &top, int &right, int &bottom) const {
    left = this->x_;
    top = this->y_;
    right = left + this->width_;
    bottom = top + this->height_;
    if (this->is_clipping()) {
      const auto &clip = this->clipping_rectangle_.back();
      if (clip.is_set()) {
        left = std::max(left, static_cast<int>(clip.x));
        top = std::max(top, static_cast<int>(clip.y));
        right = std::min(right, static_cast<int>(clip.x2()));
        bottom = std::min(bottom, static_cast<int>(clip.y2()));
      }
    }
    return left < right && top < bottom;
  }

  alignas(4) uint16_t storage_[MAX_PIXELS]{};
  int x_{0};
  int y_{0};
  int width_{0};
  int height_{0};
  FontPalette font_palettes_[4]{};
  unsigned next_font_palette_{0};
};

}  // namespace printsphere
