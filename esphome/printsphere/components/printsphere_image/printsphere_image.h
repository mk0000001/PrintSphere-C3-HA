#pragma once

#include "esphome/components/http_request/http_request.h"
#include "esphome/components/image/image.h"
#include "esphome/components/runtime_image/runtime_image.h"
#include "esphome/core/component.h"
#include "native_rgb565.h"
#include "camera_delta.h"
#include <array>
#include <memory>
#include <string>
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
#include "esphome/core/static_task.h"
#include <atomic>
#endif

namespace esphome::printsphere_image {

// Small separately allocated chunks leave large free blocks available for TLS,
// the 43,896-byte PNG engine and the final RGB565 image. Never concatenate them.
class EncodedImage final : public runtime_image::DecodeSource {
 public:
  static constexpr size_t CHUNK_SIZE = 1024;
  static constexpr size_t CAPACITY = 48 * CHUNK_SIZE;
  ~EncodedImage() override { clear(); }
  bool ensure_tail();
  uint8_t *tail();
  size_t tail_capacity() const;
  void commit(size_t count) { size_ += count; }
  size_t size() const { return size_; }
  size_t allocated() const { return allocated_; }
  bool copy(size_t position, uint8_t *out, size_t count) const;
  int32_t read(uint8_t *out, uint32_t count) override;
  bool seek(uint32_t position) override;
  void discard_before(size_t position);
  void clear();
 protected:
  std::array<uint8_t *, CAPACITY / CHUNK_SIZE> chunks_{};
  size_t size_{0}, position_{0}, allocated_{0};
};

// RuntimeImage's fixed dimensions are immutable. Owning one frame per chosen
// resolution lets a failed 128px allocation fall back without const_cast or a
// second full-size pixel copy. The decoder is deliberately not kept warm.
class DecodedFrame final : public runtime_image::RuntimeImage {
 public:
  explicit DecodedFrame(int resolution);
  bool begin_checked(size_t expected, runtime_image::ImageFormat format);
  void free_decoder();
  size_t output_bytes() const { return size_t(get_buffer_width()) * get_buffer_height() * 2; }
};

class StagedImage : public Component,
                    public image::Image,
                    public Parented<http_request::HttpRequestComponent> {
 public:
  StagedImage();
  ~StagedImage();
  void setup() override;
  void loop() override;
  bool request(const std::string &url);
  // HA bridge emits already-sized RGB565. No PNG/JPEG engine or compressed
  // image copy is allocated; transport writes into one unpublished frame.
  bool request_native(const std::string &url);
  void release();
  // The LCD retains the committed center. Return its RAM to TLS while the
  // HUD updates independently, preserving generation until the next request.
  bool drop_camera_pixels();
  bool busy() const { return phase_ != Phase::IDLE; }
  bool is_loaded() const { return data_start_ != nullptr; }
  bool can_start() const;
  bool can_start_native() const;
  bool network_idle() const;
  const char *status() const { return status_; }
  void close_idle_camera();
  uint32_t wait_ms() const {return wait_ms_;}
  const printsphere_wire::Changes &changes() const {return changes_;}
  uint32_t prefetched() const {return ahead_;}
  uint32_t stream_path() const {return path_;}
  uint32_t wire_bytes() const {return wire_bytes_;}
  uint32_t inflate_us() const {return inflate_us_;}
  uint32_t rx_ms() const {return rx_ms_;}
  uint32_t frame_crc() const { return frame_crc_; }
  uint32_t generation() const { return generation_; }
  uint16_t decoded_resolution() const { return chosen_resolution_; }
  size_t encoded_bytes() const { return encoded_.size(); }

  void set_resolution(uint16_t value) { resolution_ = value; }
  void set_max_download_bytes(size_t value) { max_download_bytes_ = value; }
  void set_min_free_heap(size_t value) { min_free_heap_ = value; }
  void set_min_largest_block(size_t value) { min_largest_block_ = value; }
  void set_reserve_bytes(size_t value) { reserve_bytes_ = value; }
  void set_timeout(uint32_t value) { timeout_ms_ = value; }
  template<typename F> void add_on_finished_callback(F &&f) { finished_.add(std::forward<F>(f)); }
  template<typename F> void add_on_error_callback(F &&f) { error_.add(std::forward<F>(f)); }

 protected:
  enum class Phase : uint8_t { IDLE, CONNECT, DOWNLOAD, PREPARE, DECODE, NATIVE_HEADER, NATIVE_PIXELS, NATIVE_WORKER };
  struct Heap { size_t free, largest; };
  // A test subclass can impose an explicit heap ceiling; production always
  // reads the allocator, never a 15-second-old diagnostic sensor value.
  virtual Heap heap_() const;
  bool memory_for_start_() const;
  bool request_(const std::string &url, bool native);
  bool prepare_native_();
  void native_loop_();
  void finish_native_();
  static uint32_t crc32_(uint32_t crc, const uint8_t *bytes, size_t count);
  void close_http_();
  void clear_frame_();
  void fail_(const char *reason);
  void finish_();
  void download_complete_();
  bool inspect_image_();
  bool inspect_png_();
  bool inspect_jpeg_();
  bool prepare_frame_();

#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  void *warm_{nullptr};
  std::string warm_key_;
  struct NativeJob {
    void *connection{nullptr};
    uint32_t path{0},wire_bytes{0},inflate_us{0};
    bool allow_deflate{true};
    uint32_t frame_crc{0},wait_ms{0},rx_ms{0};
    std::string url;
    uint32_t timeout_ms{8000};
    uint16_t resolution{128};
    size_t reserve_bytes{12288}, max_download_bytes{49152};
    std::atomic<bool> cancel{false}, done{false};
    // Worker publishes pixels with release. The main loop returns ownership
    // only after the last SPI strip. The worker may read ahead in between.
    std::atomic<bool> ready{false};
    bool presented{false};  // main loop only
    printsphere_wire::Changes changes;
    uint32_t ahead{0};
    uint8_t *pixels{nullptr};
    size_t allocated{0};
    uint16_t width{0}, height{0}, source_bound{0}, chosen{0};
    const char *error{nullptr};
    ~NativeJob() { if (pixels) RAMAllocator<uint8_t>().deallocate(pixels, allocated); }
  };
  static void native_worker_(void *argument);
  bool start_native_worker_(const std::string &url);
  void consume_native_worker_();
  StaticTask native_task_;
  RAMUniquePtr<NativeJob> native_job_;
#endif
  Phase phase_{Phase::IDLE};
  const char *status_{"Select image page"};
  std::shared_ptr<http_request::HttpContainer> http_;
  EncodedImage encoded_;
  RAMUniquePtr<DecodedFrame> frame_;
  CallbackManager<void()> finished_, error_;
  std::array<uint8_t, 512> feed_{};
  printsphere_wire::Changes changes_;
  uint32_t ahead_{0},path_{0},wire_bytes_{0},inflate_us_{0},raw_until_{0};
  uint32_t frame_crc_{0},wait_ms_{0},rx_ms_{0};
  std::array<char, 64> status_text_{};
  size_t expected_bytes_{0}, consumed_{0};
  size_t max_download_bytes_{49152}, min_free_heap_{65536}, min_largest_block_{24576}, reserve_bytes_{12288};
  size_t decoder_extra_bytes_{0};
  uint16_t source_width_{0}, source_height_{0}, resolution_{128}, chosen_resolution_{0};
  runtime_image::ImageFormat format_{runtime_image::AUTO};
  // PSR1: 4-byte magic, LE uint16 width/height, LE uint32 payload bytes/CRC32.
  std::array<uint8_t, 16> native_header_{};
  uint8_t *native_pixels_{nullptr};
  size_t native_allocated_{0}, native_received_{0}, native_payload_{0};
  uint32_t native_crc_{0xFFFFFFFFU}, native_expected_crc_{0};
  uint16_t native_width_{0}, native_height_{0};
  NativePixelWriter native_writer_;
  uint8_t native_header_size_{0};
  bool native_{false}, secure_{false};
  uint32_t timeout_ms_{8000}, started_at_{0}, progressed_at_{0}, generation_{0}, active_generation_{0};
};

}  // namespace esphome::printsphere_image
