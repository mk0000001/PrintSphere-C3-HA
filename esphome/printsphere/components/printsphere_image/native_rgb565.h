#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace esphome::printsphere_image {

// Copy a bounded, sequential RGB565 LE stream into its final frame. The usual
// HA-sized transfer is a memcpy, including odd byte fragments. Heap fallback
// selects floor(x * source / target) samples using integer accumulators, not
// a division for every received pixel. CRC remains the transport's job and
// must cover every source byte, including pixels omitted by downsampling.
class NativePixelWriter {
 public:
  bool begin(uint8_t *target, uint16_t source_width, uint16_t source_height,
             uint16_t target_width, uint16_t target_height) {
    *this = NativePixelWriter{};
    if (target == nullptr || source_width == 0 || source_height == 0 ||
        source_width > 152 || source_height > 152 || target_width == 0 ||
        target_height == 0 || target_width > source_width || target_height > source_height)
      return false;
    target_ = target;
    source_width_ = source_width;
    width_ = target_width;
    height_ = target_height;
    source_bytes_ = size_t(source_width) * source_height * 2;
    target_bytes_ = size_t(target_width) * target_height * 2;
    identity_ = source_width == target_width && source_height == target_height;
    step_x_ = source_width / target_width;
    step_y_ = source_height / target_height;
    fraction_x_ = source_width % target_width;
    fraction_y_ = source_height % target_height;
    return true;
  }

  bool write(size_t offset, const uint8_t *bytes, size_t count) {
    if (target_ == nullptr || offset != consumed_ || offset > source_bytes_ ||
        count > source_bytes_ - offset || (count != 0 && bytes == nullptr))
      return false;
    if (count == 0) return true;
    const size_t end = offset + count;
    if (identity_) {
      std::memcpy(target_ + offset, bytes, count);
      written_ += count;
    } else {
      while (written_ < target_bytes_ && next_byte_ < end) {
        target_[written_++] = bytes[next_byte_ - offset];
        ++next_byte_;
        if (written_ & 1U) continue;  // A selected pixel can span two chunks.
        if (++output_x_ == width_) {
          output_x_ = source_x_ = remainder_x_ = 0;
          source_y_ += step_y_;
          remainder_y_ += fraction_y_;
          if (remainder_y_ >= height_) {
            ++source_y_;
            remainder_y_ -= height_;
          }
        } else {
          source_x_ += step_x_;
          remainder_x_ += fraction_x_;
          if (remainder_x_ >= width_) {
            ++source_x_;
            remainder_x_ -= width_;
          }
        }
        next_byte_ = (size_t(source_y_) * source_width_ + source_x_) * 2;
      }
    }
    consumed_ = end;
    return true;
  }

  bool complete() const { return target_ != nullptr && consumed_ == source_bytes_ && written_ == target_bytes_; }
  bool direct_copy() const { return identity_; }

 private:
  uint8_t *target_{nullptr};
  size_t source_bytes_{0}, target_bytes_{0}, consumed_{0}, written_{0}, next_byte_{0};
  uint16_t source_width_{0}, width_{0}, height_{0};
  uint16_t step_x_{0}, step_y_{0}, fraction_x_{0}, fraction_y_{0};
  uint16_t output_x_{0}, source_x_{0}, source_y_{0}, remainder_x_{0}, remainder_y_{0};
  bool identity_{false};
};

}  // namespace esphome::printsphere_image
