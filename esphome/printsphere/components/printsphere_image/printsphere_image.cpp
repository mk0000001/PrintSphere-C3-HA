#include "printsphere_image.h"
#include "camera_delta.h"
#include "esphome/components/runtime_image/png_decoder.h"
#include "esphome/components/runtime_image/jpeg_decoder.h"
#include "esphome/core/log.h"
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <new>
#if defined(USE_ESP32) && defined(CONFIG_IDF_TARGET_ESP32C3)
#include <memory>
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"
#endif
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_timer.h"
#include <cerrno>
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#endif

namespace esphome::printsphere_image {
static constexpr const char *TAG = "printsphere.image";
static constexpr uint16_t MAX_SOURCE_DIMENSION = 2048;
static constexpr uint32_t DECODE_DEADLINE_MS = 15000;

bool EncodedImage::ensure_tail() {
  if (size_ >= CAPACITY) return false;
  auto &chunk = chunks_[size_ / CHUNK_SIZE];
  if (chunk == nullptr) {
    chunk = RAMAllocator<uint8_t>().allocate(CHUNK_SIZE);
    if (chunk == nullptr) return false;
    allocated_ += CHUNK_SIZE;
  }
  return true;
}
uint8_t *EncodedImage::tail() { return chunks_[size_ / CHUNK_SIZE] + size_ % CHUNK_SIZE; }
size_t EncodedImage::tail_capacity() const { return CHUNK_SIZE - size_ % CHUNK_SIZE; }
bool EncodedImage::copy(size_t position, uint8_t *out, size_t count) const {
  if (position > size_ || count > size_ - position) return false;
  while (count != 0) {
    const size_t index = position / CHUNK_SIZE, offset = position % CHUNK_SIZE;
    if (chunks_[index] == nullptr) return false;
    const size_t part = std::min(count, CHUNK_SIZE - offset);
    std::memcpy(out, chunks_[index] + offset, part);
    position += part; out += part; count -= part;
  }
  return true;
}
int32_t EncodedImage::read(uint8_t *out, uint32_t count) {
  const size_t amount = std::min(size_t(count), size_ - position_);
  if (!copy(position_, out, amount)) return -1;
  position_ += amount;
  return static_cast<int32_t>(amount);
}
bool EncodedImage::seek(uint32_t position) {
  if (position > size_) return false;
  if (position < size_ && chunks_[position / CHUNK_SIZE] == nullptr) return false;
  position_ = position;
  return true;
}
void EncodedImage::discard_before(size_t position) {
  const size_t end = std::min(position / CHUNK_SIZE, chunks_.size());
  for (size_t i = 0; i < end; ++i) {
    if (chunks_[i] != nullptr) {
      RAMAllocator<uint8_t>().deallocate(chunks_[i], CHUNK_SIZE);
      chunks_[i] = nullptr; allocated_ -= CHUNK_SIZE;
    }
  }
}
void EncodedImage::clear() {
  for (auto &chunk : chunks_) {
    if (chunk != nullptr) RAMAllocator<uint8_t>().deallocate(chunk, CHUNK_SIZE);
    chunk = nullptr;
  }
  size_ = position_ = allocated_ = 0;
}

// Byte count alone does not prove a PNG is complete. Use PNGLE's IEND/done
// callback as well, including for an HTTP body with an incorrect short length.
struct FailableDecoderAllocation {
  // ESPHome documents that global new(std::nothrow) can abort on ESP-IDF.
  // A class-local allocator makes the small decoder object genuinely failable
  // too. Its matching delete is used by RuntimeImage's virtual decoder dtor.
  static void *operator new(size_t bytes, const std::nothrow_t &) noexcept {
    return RAMAllocator<uint8_t>().allocate(bytes);
  }
  static void operator delete(void *pointer) noexcept { std::free(pointer); }
  static void operator delete(void *pointer, const std::nothrow_t &) noexcept { std::free(pointer); }
};
class CheckedPngDecoder final : public runtime_image::PngDecoder, public FailableDecoderAllocation {
 public:
  explicit CheckedPngDecoder(runtime_image::RuntimeImage *image) : PngDecoder(image) {}
  int prepare(size_t expected) override {
    done_ = false;
    const int result = PngDecoder::prepare(expected);
    if (result >= 0) pngle_set_done_callback(pngle_, [](pngle_t *png) {
      static_cast<CheckedPngDecoder *>(static_cast<runtime_image::PngDecoder *>(pngle_get_user_data(png)))->done_ = true;
    });
    return result;
  }
  bool is_finished() const override { return done_ && size_valid_; }
  bool knows_end() const override { return true; }
 private:
  bool done_{false};
};
class CheckedJpegDecoder final : public runtime_image::JpegDecoder, public FailableDecoderAllocation {
 public:
  explicit CheckedJpegDecoder(runtime_image::RuntimeImage *image) : JpegDecoder(image) {}
};

DecodedFrame::DecodedFrame(int resolution)
    : RuntimeImage(runtime_image::AUTO, image::IMAGE_TYPE_RGB565, image::TRANSPARENCY_OPAQUE,
                   nullptr, false, resolution, resolution) {}
bool DecodedFrame::begin_checked(size_t expected, runtime_image::ImageFormat format) {
  if (format == runtime_image::PNG) decoder_.reset(new (std::nothrow) CheckedPngDecoder(this));
  else if (format == runtime_image::JPEG) decoder_.reset(new (std::nothrow) CheckedJpegDecoder(this));
  else return false;
  if (!decoder_) return false;
  return begin_decode(expected, format);
}
void DecodedFrame::free_decoder() {
  if (decoder_) decoder_->reset();
  decoder_.reset();
}

StagedImage::StagedImage()
    : Image(nullptr, 0, 0, image::IMAGE_TYPE_RGB565, image::TRANSPARENCY_OPAQUE, false) {}
void StagedImage::close_idle_camera(){
#ifdef USE_ESP32
  if(warm_){
    esp_http_client_cleanup(static_cast<esp_http_client_handle_t>(warm_));
    warm_=nullptr;
    warm_key_.clear();
  }
#endif
}
StagedImage::~StagedImage() {
  close_idle_camera();
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  // Components normally live until power-off. If explicitly destroyed, never
  // free a worker's stack or request buffer while TLS is still using it.
  if (native_job_) {
    native_job_->cancel.store(true, std::memory_order_release);
    while (!native_job_->done.load(std::memory_order_acquire)) vTaskDelay(1);
    while (!native_task_.deallocate()) vTaskDelay(1);
    warm_=native_job_->connection;
    close_idle_camera();
    native_job_.reset();
  }
#endif
  close_http_();
  clear_frame_();
}
void StagedImage::setup() { disable_loop(); }
StagedImage::Heap StagedImage::heap_() const {
#ifdef USE_ESP32
  return {heap_caps_get_free_size(MALLOC_CAP_8BIT), heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)};
#else
  return {SIZE_MAX, SIZE_MAX};
#endif
}
bool StagedImage::memory_for_start_() const {
  const auto memory = heap_();
  return memory.free >= min_free_heap_ && memory.largest >= min_largest_block_;
}
bool StagedImage::can_start() const {
  if (busy()) return false;
  const auto memory = heap_();
  const size_t reclaimable = frame_ ? frame_->output_bytes() : native_allocated_;
  // request() drops the old image and repeats the actual allocator check. Do
  // not permanently prevent refresh because the current image owns 32 KiB.
  return memory.free >= min_free_heap_ - std::min(min_free_heap_, reclaimable) &&
         (memory.largest >= min_largest_block_ || reclaimable >= min_largest_block_);
}
bool StagedImage::can_start_native() const {
  if (busy()) return false;
  const auto memory = heap_();
  const size_t reclaimable = frame_ ? frame_->output_bytes() : native_allocated_;
  // This is admission for a LAN HTTP request. request_native() additionally
  // enforces the normal TLS handshake threshold when the URL is HTTPS.
  constexpr size_t floor = 32768, block = 8192;
  return memory.free >= floor - std::min(floor, reclaimable) &&
         (memory.largest >= block || reclaimable >= block);
}
void StagedImage::close_http_() {
  if (http_) http_->end();
  http_.reset();
}
void StagedImage::clear_frame_() {
  data_start_ = nullptr; width_ = height_ = 0;
  if (frame_) frame_->free_decoder();
  frame_.reset();
  if (native_pixels_ != nullptr) RAMAllocator<uint8_t>().deallocate(native_pixels_, native_allocated_);
  native_pixels_ = nullptr;
  native_allocated_ = 0;
}
void StagedImage::release() {
  ++generation_;
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  if (native_job_) {
    // Only the worker closes its socket. Cancellation never frees its output
    // or TLS memory while an I/O call still owns them.
    native_job_->cancel.store(true, std::memory_order_release);
    data_start_ = nullptr; width_ = height_ = 0;
    status_ = "Image cancelling network request";
    enable_loop();
    return;
  }
#endif
  phase_ = Phase::IDLE;
  close_http_();
  clear_frame_();
  encoded_.clear();
  expected_bytes_ = consumed_ = 0;
  chosen_resolution_ = 0;
  native_header_size_ = 0;
  native_received_ = native_payload_ = 0;
  native_crc_ = 0xFFFFFFFFU;
  native_width_ = native_height_ = 0;
  native_writer_ = NativePixelWriter{};
  native_ = false;
  status_ = "Image released";
  disable_loop();
}
void StagedImage::fail_(const char *reason) {
  release();
  status_ = reason;
  const auto memory = heap_();
  ESP_LOGW(TAG, "%s; free=%zu largest=%zu", reason, memory.free, memory.largest);
  error_.call();  // Last operation: callbacks may immediately request another image.
}
bool StagedImage::request(const std::string &url) { return request_(url, false); }
bool StagedImage::request_native(const std::string &url) { return request_(url, true); }
bool StagedImage::request_(const std::string &url, bool native) {
  if (busy()) return false;
  release();
  if (url.size() > 2048 || (url.compare(0, 7, "http://") != 0 && url.compare(0, 8, "https://") != 0)) {
    fail_("Invalid HA image URL"); return false;
  }
  secure_ = url.compare(0, 8, "https://") == 0;
  native_ = native;
#ifdef USE_ESP32
  if(warm_ && (!native || resolution_!=152 || url.substr(0,url.find("&after="))!=warm_key_))
    close_idle_camera();
  if(warm_ ? !can_start_native() : (native_ && !secure_) ? !can_start_native() : !memory_for_start_()) {
#else
  if ((native_ && !secure_) ? !can_start_native() : !memory_for_start_()) {
#endif
    fail_("Image waiting for live heap"); return false;
  }
  if (parent_ == nullptr) { fail_("Image HTTP client missing"); return false; }
  started_at_ = progressed_at_ = millis();
  active_generation_ = generation_;
  secure_ = url.compare(0, 8, "https://") == 0;
  status_ = "Image connecting";
  phase_ = Phase::CONNECT;
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  if (native_) return start_native_worker_(url);
#endif
  // Certificate verification and redirect policy belong to the configured
  // parent. Never retry with verification disabled or downgrade HTTPS here.
  http_ = parent_->begin(url.c_str(), "GET", std::string(),
                        {{"Accept", native_ ? "application/x-printsphere-rgb565" : "image/jpeg,image/png"}}, {"content-type"}, timeout_ms_);
  if (!http_) { fail_("Image connection failed"); return false; }
  enable_loop();
  return true;
}

static uint32_t be32(const uint8_t *p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
static uint16_t be16(const uint8_t *p) { return uint16_t(p[0]) << 8 | p[1]; }

bool StagedImage::inspect_png_() {
  uint8_t header[33];
  if (!encoded_.copy(0, header, sizeof(header)) || be32(header + 8) != 13 ||
      std::memcmp(header + 12, "IHDR", 4) != 0) return false;
  const uint32_t w = be32(header + 16), h = be32(header + 20);
  if (w == 0 || h == 0 || w > MAX_SOURCE_DIMENSION || h > MAX_SOURCE_DIMENSION) return false;
  source_width_ = w; source_height_ = h;
  const unsigned channels = header[25] == 6 ? 4 : header[25] == 2 ? 3 : header[25] == 4 ? 2 : 1;
  // Native scanline, palette/gamma and direct draw boundary tables, plus small
  // allocator objects. This is a bound for supported <= 2048px PNG inputs.
  decoder_extra_bytes_ = ((size_t(w) * channels * header[24] + 7) / 8) +
                         2 * (size_t(w) + h + 2) + 4096;
  bool idat = false;
  size_t offset = 8;
  while (offset <= encoded_.size() && encoded_.size() - offset >= 12) {
    uint8_t chunk[8];
    if (!encoded_.copy(offset, chunk, sizeof(chunk))) return false;
    const uint32_t length = be32(chunk);
    if (length > encoded_.size() - offset - 12) return false;
    if (std::memcmp(chunk + 4, "IDAT", 4) == 0) idat = true;
    offset += size_t(length) + 12;
    if (std::memcmp(chunk + 4, "IEND", 4) == 0) return idat && length == 0 && offset == encoded_.size();
  }
  return false;
}
bool StagedImage::inspect_jpeg_() {
  // Reject progressive/multiscan inputs: their full coefficient buffers are
  // not bounded by the output size on a C3. Baseline and SOF1 are accepted.
  size_t offset = 2;
  bool dimensions = false;
  uint8_t components = 0;
  while (offset + 4 <= encoded_.size()) {
    uint8_t marker[4];
    if (!encoded_.copy(offset, marker, 2) || marker[0] != 0xFF) return false;
    if (marker[1] == 0xFF) { ++offset; continue; }
    if (marker[1] == 0xDA) {
      uint8_t scan[3];
      if (!encoded_.copy(offset + 2, scan, sizeof(scan)) || !dimensions || scan[2] != components ||
          be16(scan) != 6U + 2U * components) {
        status_ = "Multiscan JPEG needs baseline JPEG";
        return false;
      }
      uint8_t end[2];
      return dimensions && encoded_.copy(encoded_.size() - 2, end, 2) && end[0] == 0xFF && end[1] == 0xD9;
    }
    if (marker[1] == 0xD9 || marker[1] == 0 || (marker[1] >= 0xD0 && marker[1] <= 0xD8)) return false;
    if (!encoded_.copy(offset + 2, marker + 2, 2)) return false;
    const size_t length = be16(marker + 2);
    if (length < 2 || length > encoded_.size() - offset - 2) return false;
    if (marker[1] >= 0xC0 && marker[1] <= 0xCF && marker[1] != 0xC4 && marker[1] != 0xC8 && marker[1] != 0xCC) {
      if (marker[1] != 0xC0 && marker[1] != 0xC1) { status_ = "Progressive JPEG needs baseline JPEG"; return false; }
      uint8_t sof[6];
      if (length < 8 || !encoded_.copy(offset + 4, sof, sizeof(sof)) || sof[0] != 8) return false;
      source_height_ = be16(sof + 1); source_width_ = be16(sof + 3);
      components = sof[5];
      if (components != 1 && components != 3) return false;
      if (!source_width_ || !source_height_ || source_width_ > MAX_SOURCE_DIMENSION || source_height_ > MAX_SOURCE_DIMENSION) return false;
      dimensions = true;
    }
    offset += length + 2;
  }
  return false;
}
bool StagedImage::inspect_image_() {
  uint8_t signature[8];
  if (!encoded_.copy(0, signature, sizeof(signature))) return false;
  constexpr uint8_t png_signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  decoder_extra_bytes_ = 4096;
  if (std::memcmp(signature, png_signature, 8) == 0) {
    format_ = runtime_image::PNG; return inspect_png_();
  }
  if (signature[0] == 0xFF && signature[1] == 0xD8) {
    format_ = runtime_image::JPEG; return inspect_jpeg_();
  }
  return false;
}
void StagedImage::download_complete_() {
  if (expected_bytes_ != 0 && expected_bytes_ != encoded_.size()) { fail_("Image HTTP body truncated"); return; }
  // The crucial lifetime boundary: both end() and shared_ptr reset happen
  // before any output/decoder allocation. A later loop prepares the image.
  close_http_();
  status_ = "Image checking format";
  if (!inspect_image_()) {
    const char *reason = std::strcmp(status_, "Progressive JPEG needs baseline JPEG") == 0 ||
                         std::strcmp(status_, "Multiscan JPEG needs baseline JPEG") == 0
                             ? status_ : "Image corrupt or unsupported";
    fail_(reason); return;
  }
  phase_ = Phase::PREPARE;
  progressed_at_ = millis();
}
bool StagedImage::prepare_frame_() {
  // Allocate output first, then verify there is still one large block for the
  // decoder. Downshift locally; never start another TLS request for this.
  const size_t engine_bytes = format_ == runtime_image::PNG ? PNGLE_T_SIZE : sizeof(JPEGDEC);
  // If the output consumes the only44KB block, reverse the order as a second
  // pass. Both allocations remain separated from TLS and retain the reserve.
  for (bool engine_first : {false, true}) {
    for (uint16_t target : {uint16_t(128), uint16_t(112), uint16_t(96), uint16_t(80), uint16_t(64), uint16_t(48)}) {
      if (target > resolution_) continue;
      clear_frame_();
      frame_ = RAMAllocator<DecodedFrame>().make_unique(target);
      if (!frame_) continue;
      if (engine_first) {
        const auto before = heap_();
        // Conservative square output bound, including non-square images.
        if (before.free < engine_bytes + size_t(target) * target * 2 + decoder_extra_bytes_ + reserve_bytes_ ||
            before.largest < engine_bytes + 128) continue;
        if (!frame_->begin_checked(encoded_.size(), format_)) continue;
        if (frame_->resize(source_width_, source_height_) <= 0) continue;
      } else {
        if (frame_->resize(source_width_, source_height_) <= 0) continue;
        const auto remaining = heap_();
        if (remaining.free < engine_bytes + decoder_extra_bytes_ + reserve_bytes_ || remaining.largest < engine_bytes + 128) continue;
        if (!frame_->begin_checked(encoded_.size(), format_)) continue;
      }
      if (heap_().free < decoder_extra_bytes_ + reserve_bytes_) continue;
      if (format_ == runtime_image::JPEG) {
        encoded_.seek(0);
        const int start = frame_->begin_source(&encoded_);
        if (start != 0) continue;
      }
      chosen_resolution_ = target;
      consumed_ = 0;
      phase_ = Phase::DECODE;
      progressed_at_ = millis();
      status_ = target == resolution_ ? "Image decoding" : "Image decoding at lower resolution";
      return true;
    }
  }
  fail_("Image memory unavailable at 48px");
  return false;
}
void StagedImage::finish_() {
  if (!frame_ || !frame_->is_decode_finished() || !frame_->end_decode()) {
    fail_("Image decode incomplete"); return;
  }
  frame_->free_decoder();
  encoded_.clear();
  data_start_ = frame_->get_data_start();
  width_ = frame_->get_width(); height_ = frame_->get_height();
  phase_ = Phase::IDLE;
  std::snprintf(status_text_.data(), status_text_.size(), "Image ready %dx%d%s", width_, height_,
                chosen_resolution_ == resolution_ ? "" : " / memory fallback");
  status_ = status_text_.data();
  disable_loop();
  ESP_LOGI(TAG, "Image ready %dx%d; decoder and network released", width_, height_);
  finished_.call();
}
static uint32_t le32(const uint8_t *p) {
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}
static uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | uint16_t(p[1]) << 8; }
uint32_t StagedImage::crc32_(uint32_t crc, const uint8_t *bytes, size_t count) {
  static constexpr auto table=[](){
    std::array<uint32_t,256> entries{};
    for(unsigned i=0;i<256;++i){
      uint32_t v=i;
      for(int k=0;k<8;++k)v=(v>>1)^((v&1)?0xedb88320U:0U);
      entries[i]=v;
    }
    return entries;
  }();
  while(count--)crc=(crc>>8)^table[(crc^*bytes++)&255];
  return crc;
}
bool StagedImage::prepare_native_() {
  if (std::memcmp(native_header_.data(), "PSR1", 4) != 0) { fail_("Native image header invalid"); return false; }
  source_width_ = le16(native_header_.data() + 4);
  source_height_ = le16(native_header_.data() + 6);
  native_payload_ = le32(native_header_.data() + 8);
  native_expected_crc_ = le32(native_header_.data() + 12);
  if (!source_width_ || !source_height_ || source_width_ > 128 || source_height_ > 128 ||
      native_payload_ != size_t(source_width_) * source_height_ * 2 ||
      native_payload_ + native_header_.size() > max_download_bytes_ ||
      (expected_bytes_ && expected_bytes_ != native_payload_ + native_header_.size())) {
    fail_("Native image dimensions or length invalid"); return false;
  }
  // Allocate only the final frame; bytes remain unpublished until CRC and
  // complete-body checks succeed. Downsample while receiving if needed.
  const uint16_t bound = std::min<uint16_t>(resolution_, std::max(source_width_, source_height_));
  const size_t network_reserve = secure_ ? 16384 : 0;
  for (uint16_t target : {bound, uint16_t(112), uint16_t(96), uint16_t(80), uint16_t(64), uint16_t(48)}) {
    if (!target || target > bound) continue;
    native_width_ = std::max<uint16_t>(1, uint32_t(source_width_) * target / std::max(source_width_, source_height_));
    native_height_ = std::max<uint16_t>(1, uint32_t(source_height_) * target / std::max(source_width_, source_height_));
    const size_t bytes = size_t(native_width_) * native_height_ * 2;
    const auto memory = heap_();
    if (memory.free < bytes + reserve_bytes_ + network_reserve || memory.largest < bytes) continue;
    native_pixels_ = RAMAllocator<uint8_t>().allocate(bytes);
    if (!native_pixels_) continue;
    native_allocated_ = bytes;
    if (!native_writer_.begin(native_pixels_, source_width_, source_height_, native_width_, native_height_)) {
      fail_("Native image pixel mapping invalid"); return false;
    }
    chosen_resolution_ = target;
    phase_ = Phase::NATIVE_PIXELS;
    status_ = "Image receiving native pixels";
    return true;
  }
  fail_("Native image memory unavailable at 48px"); return false;
}
void StagedImage::finish_native_() {
  if (native_received_ != native_payload_ || !native_writer_.complete() ||
      (native_crc_ ^ 0xFFFFFFFFU) != native_expected_crc_) {
    fail_("Native image truncated or CRC mismatch"); return;
  }
  close_http_();
  data_start_ = native_pixels_; width_ = native_width_; height_ = native_height_;
  phase_ = Phase::IDLE;
  std::snprintf(status_text_.data(), status_text_.size(), "Image ready %dx%d / native%s", width_, height_,
                chosen_resolution_ < std::min<uint16_t>(resolution_, std::max(source_width_, source_height_)) ? " / memory fallback" : "");
  status_ = status_text_.data();
  disable_loop();
  ESP_LOGI(TAG, "Native image ready %dx%d; no compressed-image decoder", width_, height_);
  finished_.call();
}
void StagedImage::native_loop_() {
  if (phase_ == Phase::NATIVE_HEADER) {
    const size_t requested = native_header_.size() - native_header_size_;
    const int count = http_->read_available(native_header_.data() + native_header_size_, requested);
    if (count < 0 || size_t(count) > requested) { fail_("Native image header read failed"); return; }
    if (count > 0) { native_header_size_ += count; progressed_at_ = millis(); }
    if (native_header_size_ == native_header_.size()) { prepare_native_(); return; }
    if (count == 0 && http_->is_read_complete()) fail_("Native image header truncated");
    return;
  }
  if (native_received_ == native_payload_) {
    if (expected_bytes_) { finish_native_(); return; }
    uint8_t extra;
    const int count = http_->read_available(&extra, 1);
    if (count > 0) fail_("Native image unexpected trailing data");
    else if (count < 0) fail_("Native image read failed");
    else if (http_->is_read_complete()) finish_native_();
    return;
  }
  const size_t requested = std::min(feed_.size(), native_payload_ - native_received_);
  const int count = http_->read_available(feed_.data(), requested);
  if (count < 0 || size_t(count) > requested) { fail_("Native image read failed"); return; }
  if (!count) {
    if (http_->is_read_complete()) fail_("Native image pixels truncated");
    return;
  }
  native_crc_ = crc32_(native_crc_, feed_.data(), count);
  if (!native_writer_.write(native_received_, feed_.data(), count)) {
    fail_("Native image pixel stream invalid"); return;
  }
  native_received_ += count;
  progressed_at_ = millis();
  if (expected_bytes_ && native_received_ == native_payload_) finish_native_();
}
bool StagedImage::drop_camera_pixels() {
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  if(native_job_ && native_job_->presented){
    data_start_=nullptr; width_=height_=0;
    native_job_->presented=false;
    native_job_->ready.store(false,std::memory_order_release);
    return true;
  }
#endif
  if(!busy() && native_pixels_)clear_frame_();
  return false;
}
bool StagedImage::network_idle() const {
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  return !http_ && !native_job_ && !native_task_.is_created();
#else
  return !http_;
#endif
}
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
bool StagedImage::start_native_worker_(const std::string &url) {
  native_job_ = RAMAllocator<NativeJob>().make_unique();
  if (!native_job_) { fail_("Native image worker memory unavailable"); return false; }
  native_job_->url = url;
  native_job_->allow_deflate=!raw_until_ || int32_t(millis()-raw_until_)>=0;
  native_job_->connection=warm_;
  warm_=nullptr;
  native_job_->timeout_ms = timeout_ms_;
  native_job_->resolution = resolution_;
  native_job_->reserve_bytes = reserve_bytes_;
  native_job_->max_download_bytes = max_download_bytes_;
  // Reserve a contiguous square before the worker stack and HTTP buffers
  // can fragment it. Keep stack, network and normal safety margins intact.
  const size_t height=resolution_==152 && url.find("&view=wide")!=std::string::npos?96U:resolution_;
  const size_t frame_bytes=size_t(resolution_)*height*2U;
  const auto memory=heap_();
  const size_t tls_guard=!secure_?0U:native_job_->connection?16384U:32768U;
  if((resolution_==152 || resolution_==128) && memory.largest>=frame_bytes &&
      memory.free>=frame_bytes+reserve_bytes_+8192+(native_job_->connection?2048:10240)+tls_guard){
    native_job_->pixels=RAMAllocator<uint8_t>().allocate(frame_bytes);
    if(native_job_->pixels){
      native_job_->allocated=frame_bytes;
      // Do not starve a TLS record or the worker stack to keep a large image.
      if(heap_().largest<(secure_&&!native_job_->connection?20480U:8192U)){
        RAMAllocator<uint8_t>().deallocate(native_job_->pixels,frame_bytes);
        native_job_->pixels=nullptr;
        native_job_->allocated=0;
      }
    }
  }
  // Crypto, DNS and TCP run outside the cooperative ESPHome display loop.
  // One worker exists only during a request; direct MQTT must stay paused
  // until network_idle(), including cancellation/cleanup.
  if (!native_task_.create(native_worker_, "ps_image", 8192, native_job_.get(), 1, false)) {
    warm_=native_job_->connection;close_idle_camera();
    native_job_.reset();
    fail_("Native image worker stack unavailable"); return false;
  }
  phase_ = Phase::NATIVE_WORKER;
  status_ = "Image connecting in background";
  enable_loop();
  return true;
}
void StagedImage::native_worker_(void *argument) {
  auto &job = *static_cast<NativeJob *>(argument);
  const auto cancelled = [&] { return job.cancel.load(std::memory_order_acquire); };
  esp_http_client_handle_t client = static_cast<esp_http_client_handle_t>(job.connection);
  const bool reused=client!=nullptr;
  job.connection=nullptr;
  const bool live=job.resolution==152 && job.url.find("&view=wide")!=std::string::npos;
  const auto work = [&]() -> const char * {
    const auto started_us=esp_timer_get_time();
    const bool secure = job.url.compare(0, 8, "https://") == 0;
    esp_http_client_config_t config{};
    config.url = job.url.c_str();
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = job.timeout_ms;
    config.buffer_size = 1024;
    config.buffer_size_tx = 512;
    config.disable_auto_redirect = true;
    config.keep_alive_enable = false;
    if (secure) {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
      config.crt_bundle_attach = esp_crt_bundle_attach;
#else
      return "Native image TLS trust bundle unavailable";
#endif
    }
#ifdef USE_ESP32
    if(client){
      if(esp_http_client_set_url(client,job.url.c_str())!=ESP_OK)return "Camera URL update failed";
      esp_http_client_set_timeout_ms(client,job.timeout_ms);
    }else
#endif
    client = esp_http_client_init(&config);
    if (!client) return "Native image HTTP memory unavailable";
#if defined(USE_ESP32) && defined(CONFIG_IDF_TARGET_ESP32C3)
    // Do not negotiate compression unless a complete output buffer and the
    // ROM decoder workspace both fit. No compressed-frame allocation.
    // ESP-IDF without exceptions can abort even on nothrow new[].
    // Both optional allocations must return nullptr on fragmented heaps.
    const auto release_scratch=[](void *p){heap_caps_free(p);};
    std::unique_ptr<tinfl_decompressor,decltype(release_scratch)> inflater(nullptr,release_scratch);
    // Recheck after the worker stack and client exist. At this point a
    // warm socket needs no handshake buffer and the output fits even on
    // heaps where there is no second 20 KiB contiguous allocation.
    constexpr size_t frame_size=152*96*2;
    const size_t guard=job.reserve_bytes+(secure?(reused?16384U:32768U):6144U);
    if (live && job.allow_deflate && (reused || !secure)) {
      if(!job.pixels && heap_caps_get_free_size(MALLOC_CAP_8BIT)>frame_size+guard+sizeof(tinfl_decompressor)){
        job.pixels=RAMAllocator<uint8_t>().allocate(frame_size);
        if(job.pixels)job.allocated=frame_size;
      }
      if(job.pixels && job.allocated==frame_size &&
         heap_caps_get_free_size(MALLOC_CAP_8BIT)>guard+sizeof(tinfl_decompressor))
        inflater.reset(static_cast<tinfl_decompressor *>(heap_caps_malloc(sizeof(tinfl_decompressor),MALLOC_CAP_8BIT)));
    }
    if(live)esp_http_client_set_header(client,"X-PrintSphere-Stream",inflater?"psd2":"off");
    job.path=(reused?10:0)+(inflater?3:job.pixels?2:1);
    if (live)esp_http_client_set_header(client,"X-PrintSphere-Encoding",inflater?"psz1":"identity");
#endif
    esp_http_client_set_header(client, "Accept", "application/x-printsphere-rgb565");
    esp_http_client_set_header(client, "Connection", live?"keep-alive":"close");
    if (cancelled()) return "Image cancelled";
    if (esp_http_client_open(client, 0) != ESP_OK) return "Native image TLS / connection failed";
    if (cancelled()) return "Image cancelled";
    const int64_t length = esp_http_client_fetch_headers(client);
    if (length < 0) return "Native image HTTP headers failed";
    const int code = esp_http_client_get_status_code(client);
    if (code == 401 || code == 403) return "Native image authorization expired";
    if (code == 404) return "Native image bridge or entity missing";
    if (code >= 300 && code < 400) return "Native image redirect rejected";
    if (code != 200) return "Native image HA source unavailable";
    if (length > 16 + 152 * 152 * 2 || length > int64_t(job.max_download_bytes)) return "Native image body exceeds limit";
    // Read timeouts are short so a page change can cancel bounded blocking
    // body reads. DNS/TCP/TLS may take the configured connection timeout.
    esp_http_client_set_timeout_ms(client, 1000);
    int64_t progress_at = esp_timer_get_time();
    const int64_t body_started = progress_at;
    job.wait_ms=(progress_at-started_us)/1000;
    const auto read = [&](uint8_t *out, size_t count) -> int {
      while (!cancelled()) {
        const int64_t now = esp_timer_get_time();
        if (now - progress_at >= int64_t(job.timeout_ms) * 1000 ||
            now - body_started >= int64_t(job.timeout_ms) * 3000) return -1;
        const int received = esp_http_client_read(client, reinterpret_cast<char *>(out), count);
        if (received > 0) {
          if (size_t(received) > count) return -1;
          progress_at = esp_timer_get_time(); return received;
        }
        if (!received && esp_http_client_is_complete_data_received(client)) return 0;
        if (received < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != ETIMEDOUT &&
            received != -ESP_ERR_HTTP_EAGAIN) return -1;
        vTaskDelay(1);
      }
      return -1;
    };
    uint8_t header[16];
    auto next_header = [&]() {
      size_t have=0;
      while(have<sizeof(header)){
        const int n=read(header+have,sizeof(header)-have);
        if(n<=0)return false;
        have+=n;
      }
      return true;
    };
    if(!next_header())return "Native image header truncated";
#if defined(USE_ESP32) && defined(CONFIG_IDF_TARGET_ESP32C3)
    const bool keyed=!std::memcmp(header,"PSK1",4);
    if(keyed || !std::memcmp(header,"PSS1",4)){
      if(!inflater || !live || length!=0 || !job.pixels || job.allocated!=frame_size)
        return "Stream negotiation failed";
      // A keyed burst uses DEFLATE only for its first frame. Transfer
      // that allocation directly to read-ahead without reallocating a
      // smaller contiguous block on the fragmented TLS heap.
      std::unique_ptr<uint8_t,decltype(release_scratch)> prefix(nullptr,release_scratch);
      size_t capacity=0;
      bool trimmed=false;
      uint8_t block[1024];
      job.path+=keyed?200:100;
      for(unsigned index=0;index<20;++index){
        const int64_t begin=esp_timer_get_time();
        if(index && !next_header())return "Stream header truncated";
        const bool delta=keyed&&index&&(!std::memcmp(header,"PSD1",4)||!std::memcmp(header,"PSE1",4));
        const bool more=keyed?(!index||!std::memcmp(header,"PSD1",4)):!std::memcmp(header,"PSS1",4);
        const bool raw=!std::memcmp(header,"PSR1",4);
        const size_t size=le32(header+8);
        if((keyed && index && !delta && !raw) ||
           (!delta && !more && !raw && std::memcmp(header,"PSZ1",4)) ||
           le16(header+4)!=152 || le16(header+6)!=96 ||
           (raw?size!=frame_size:(!size || size>=frame_size)) ||
           size+16>job.max_download_bytes || (more && index==19))
          return "Invalid stream frame";
        size_t ahead=0,overlap=0;
        // While SPI is reading job.pixels, write only to private scratch.
        auto *pending=prefix?prefix.get():block;
        const size_t limit=std::min(size,capacity?capacity:sizeof(block));
        while(!cancelled() && job.ready.load(std::memory_order_acquire)){
          if(ahead<limit){
            int got=read(pending+ahead,std::min(limit-ahead,sizeof(block)));
            if(got<=0)return "Stream prefix truncated";
            ahead+=got;
            if(job.ready.load(std::memory_order_acquire))overlap=ahead;
          }else vTaskDelay(1);
        }
        if(cancelled())return "Image cancelled";
        job.ahead=overlap;
        job.wait_ms=(esp_timer_get_time()-begin)/1000;
        job.frame_crc=le32(header+12);
        job.wire_bytes=size+16;
        job.inflate_us=0;
        printsphere_wire::Delta changes;
        job.changes={};
        if(delta){job.changes.valid=true;changes.changes=&job.changes;}
        if(inflater)tinfl_init(inflater.get());
        size_t received=0, written=0;
        const int64_t decoding=esp_timer_get_time();
        while(received<size){
          const uint8_t *src=pending;
          size_t chunk=ahead;
          if(received || !ahead){
            int got=read(block,std::min(size-received,sizeof(block)));
            if(got<=0)return "Stream body truncated";
            src=block;chunk=got;
          }
          received+=chunk;
          if(raw){std::memcpy(job.pixels+written,src,chunk);written+=chunk;continue;}
          if(delta){
            const auto t0=esp_timer_get_time();
            if(!changes.feed(job.pixels,src,chunk))return "Invalid stream delta";
            job.inflate_us+=esp_timer_get_time()-t0;
            continue;
          }
          if(!inflater)return "Missing stream decoder";
          size_t used=chunk, produced=frame_size-written;
          const int64_t t=esp_timer_get_time();
          auto state=tinfl_decompress(inflater.get(),src,&used,job.pixels,job.pixels+written,
              &produced,TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF|(received<size?TINFL_FLAG_HAS_MORE_INPUT:0));
          job.inflate_us+=esp_timer_get_time()-t;
          if(used!=chunk || produced>frame_size-written ||
             state!=(received<size?TINFL_STATUS_NEEDS_MORE_INPUT:TINFL_STATUS_DONE))
            return "Stream inflate failed";
          written+=produced;
        }
        if(delta && changes.complete())written=frame_size;
        if(written!=frame_size || (crc32_(0xFFFFFFFFU,job.pixels,frame_size)^0xFFFFFFFFU)!=job.frame_crc)
          return "Stream CRC failed";
        job.width=job.source_bound=job.chosen=152;job.height=96;
        job.rx_ms=(esp_timer_get_time()-decoding)/1000;
        if(!more){
          uint8_t extra;
          if(read(&extra,1)!=0)return "Stream trailing data";
          return cancelled()?"Image cancelled":nullptr;
        }
        // Deltas need no inflater. Reuse its memory for read-ahead.
        if(keyed && !index){
          prefix.reset(reinterpret_cast<uint8_t *>(inflater.release()));
          capacity=std::min<size_t>(8192,sizeof(tinfl_decompressor));
        }
        // Do not pin the DEFLATE workspace across multiple TLS records
        // when the remaining heap cannot hold another full record.
        if(prefix && !trimmed && secure && (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)<17408 ||
                                heap_caps_get_free_size(MALLOC_CAP_8BIT)<guard+6144)){
          trimmed=true;
          prefix.reset();
          capacity=0;
          for(size_t n:{6144U,4096U,2048U}){
            if(heap_caps_get_free_size(MALLOC_CAP_8BIT)<guard+n+4096)continue;
            prefix.reset(static_cast<uint8_t *>(heap_caps_malloc(n,MALLOC_CAP_8BIT)));
            if(!prefix)continue;
            if(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT)>=17408){
              capacity=n;break;
            }
            prefix.reset();
          }
        }
        job.ready.store(true,std::memory_order_release);
      }
      return "Stream overrun";
    }
#endif
    const uint16_t sw = le16(header + 4), sh = le16(header + 6);
    const size_t payload = le32(header + 8);
    const uint32_t expected_crc = le32(header + 12);
    job.frame_crc=expected_crc;
    job.wire_bytes=payload+16;
#if defined(USE_ESP32) && defined(CONFIG_IDF_TARGET_ESP32C3)
    if (!std::memcmp(header,"PSZ1",4)) {
      constexpr size_t bytes=152*96*2;
      if(!inflater || !job.pixels || job.allocated!=bytes || sw!=152 || sh!=96 ||
         !payload || payload>=bytes || (length>0 && length!=int64_t(payload+16)))
        return "Invalid compressed camera frame";
      tinfl_init(inflater.get());
      uint8_t input[1024];
      size_t left=payload, written=0;
      tinfl_status status=TINFL_STATUS_NEEDS_MORE_INPUT;
      while(left && status==TINFL_STATUS_NEEDS_MORE_INPUT){
        const int got=read(input,std::min(left,sizeof(input)));
        if(got<=0)return "Truncated camera stream";
        left-=got;
        size_t consumed=got, produced=bytes-written;
        const int64_t t=esp_timer_get_time();
        status=tinfl_decompress(inflater.get(),input,&consumed,job.pixels,job.pixels+written,
          &produced,TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF|(left?TINFL_FLAG_HAS_MORE_INPUT:0));
        job.inflate_us+=esp_timer_get_time()-t;
        if(consumed!=size_t(got) || produced>bytes-written)return "Invalid camera stream";
        written+=produced;
      }
      if(status!=TINFL_STATUS_DONE || left || written!=bytes ||
         (crc32_(0xFFFFFFFFU,job.pixels,bytes)^0xFFFFFFFFU)!=expected_crc)
        return "Camera inflate or CRC failed";
      if(!length){uint8_t extra;if(read(&extra,1)!=0)return "Extra camera data";}
      job.width=sw;job.height=sh;job.source_bound=job.chosen=sw;
      job.rx_ms=(esp_timer_get_time()-body_started)/1000;
      return cancelled()?"Image cancelled":nullptr;
    }
    inflater.reset();
#endif
    if (std::memcmp(header, "PSR1", 4)) return "Native image header invalid";
    if (!sw || !sh || sw > 152 || sh > 152 || payload != size_t(sw) * sh * 2 ||
        payload + sizeof(header) > job.max_download_bytes ||
        (length > 0 && size_t(length) != payload + sizeof(header))) return "Native image dimensions or length invalid";
    job.source_bound = std::min<uint16_t>(job.resolution, std::max(sw, sh));
    const size_t network_reserve = secure ? 16384 : 0;
    if(job.pixels){
      if(sw!=job.resolution || (sh!=sw && !(sw==152 && sh==96)) || payload!=job.allocated ||
         heap_caps_get_free_size(MALLOC_CAP_8BIT)<job.reserve_bytes+network_reserve){
        RAMAllocator<uint8_t>().deallocate(job.pixels,job.allocated);
        job.pixels=nullptr;job.allocated=0;
      }else{
        job.width=sw;job.height=sh;job.chosen=job.source_bound;
      }
    }
    for (uint16_t target : {job.source_bound, uint16_t(144), uint16_t(136), uint16_t(128), uint16_t(112), uint16_t(96), uint16_t(80), uint16_t(64), uint16_t(48)}) {
      if(job.pixels) break;
      if (!target || target > job.source_bound) continue;
      const uint16_t w = std::max<uint16_t>(1, uint32_t(sw) * target / std::max(sw, sh));
      const uint16_t h = std::max<uint16_t>(1, uint32_t(sh) * target / std::max(sw, sh));
      const size_t bytes = size_t(w) * h * 2;
      if (heap_caps_get_free_size(MALLOC_CAP_8BIT) < bytes + job.reserve_bytes + network_reserve ||
          heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < bytes) continue;
      job.pixels = RAMAllocator<uint8_t>().allocate(bytes);
      if (!job.pixels) continue;
      job.allocated = bytes; job.width = w; job.height = h; job.chosen = target;
      break;
    }
    if (!job.pixels) return "Native image memory unavailable at 48px";
    NativePixelWriter writer;
    if (!writer.begin(job.pixels, sw, sh, job.width, job.height)) return "Native image pixel mapping invalid";
    const bool identity=sw==job.width&&sh==job.height;
    uint8_t scratch[512];
    size_t received_bytes = 0;
    uint32_t crc = 0xFFFFFFFFU;
    while (received_bytes < payload) {
      auto *dst=identity?job.pixels+received_bytes:scratch;
      const size_t block=identity?2048:sizeof(scratch);
      const int received=read(dst,std::min(block,payload-received_bytes));
      if(received<=0)return "Native image pixels truncated";
      crc=crc32_(crc,dst,received);
      if(!identity&&!writer.write(received_bytes,dst,received))return "Native image pixel stream invalid";
      received_bytes+=received;
    }
    job.rx_ms=(esp_timer_get_time()-body_started)/1000;
    if (!length) {
      uint8_t extra;
      if (read(&extra, 1) != 0) return "Native image unexpected trailing data";
    }
    if ((!identity&&!writer.complete()) || (crc ^ 0xFFFFFFFFU) != expected_crc) return "Native image CRC mismatch";
    return cancelled() ? "Image cancelled" : nullptr;
  };
  job.error = work();
#ifdef USE_ESP32
  if(client && live && !job.error && !cancelled() && esp_http_client_is_complete_data_received(client)){
    job.connection=client;
    client=nullptr;
  }
#endif
  if (client) { esp_http_client_close(client); esp_http_client_cleanup(client); }
  // The parked worker relinquishes exclusive ownership. The main task is now
  // permitted to delete this parked task and reclaim its temporary stack.
  job.done.store(true, std::memory_order_release);
  for (;;) vTaskSuspend(nullptr);
}
void StagedImage::consume_native_worker_() {
  auto &job=*native_job_;
  // Observe done first: the producer may fail reading the next packet
  // while the LCD still owns the preceding one.
  const bool done=job.done.load(std::memory_order_acquire);
  if(!job.cancel.load(std::memory_order_acquire) && job.ready.load(std::memory_order_acquire)){
    if(job.presented)return;
    job.presented=true;
    active_generation_=++generation_;
    changes_=job.changes;
    ahead_=job.ahead;path_=job.path;wire_bytes_=job.wire_bytes;inflate_us_=job.inflate_us;
    wait_ms_=job.wait_ms;rx_ms_=job.rx_ms;frame_crc_=job.frame_crc;
    data_start_=job.pixels;width_=chosen_resolution_=152;height_=96;
    status_="Streaming 152x96";
    finished_.call();
    return;
  }
  if(!done)return;
  if (!native_task_.deallocate()) return;
  const bool cancelled = native_job_->cancel.load(std::memory_order_acquire) || active_generation_ != generation_;
  const char *error = native_job_->error;
  // A closed socket is not a decoder error. Downgrade only malformed
  // compressed payloads, never every subsequent request after a TLS retry.
  if(error && !cancelled && native_job_->resolution==152 &&
     (std::strstr(error,"inflate") || std::strstr(error,"CRC") ||
      std::strstr(error,"Invalid stream") || std::strstr(error,"Invalid compressed")))
    raw_until_=millis()+3000U;
  warm_=native_job_->connection;
  if(warm_){
    if(cancelled||error)close_idle_camera();
    else warm_key_=native_job_->url.substr(0,native_job_->url.find("&after="));
  }
  if (!cancelled && !error) {
    if(native_job_->path>=100)active_generation_=++generation_;
    changes_=native_job_->changes;
    ahead_=native_job_->ahead;
    path_=native_job_->path;wire_bytes_=native_job_->wire_bytes;inflate_us_=native_job_->inflate_us;
    wait_ms_=native_job_->wait_ms;rx_ms_=native_job_->rx_ms;
    frame_crc_=native_job_->frame_crc;
    native_pixels_ = native_job_->pixels;
    native_allocated_ = native_job_->allocated;
    native_width_ = native_job_->width; native_height_ = native_job_->height;
    chosen_resolution_ = native_job_->chosen;
    const bool fallback = native_job_->chosen < native_job_->source_bound;
    native_job_->pixels = nullptr;
    native_job_.reset();
    data_start_ = native_pixels_; width_ = native_width_; height_ = native_height_;
    phase_ = Phase::IDLE;
    std::snprintf(status_text_.data(), status_text_.size(), "Image ready %dx%d / native%s", width_, height_, fallback ? " / memory fallback" : "");
    status_ = status_text_.data();
    disable_loop();
    ESP_LOGI(TAG, "Native image ready %dx%d; background HTTP and decoder-free", width_, height_);
    finished_.call();
    return;
  }
  native_job_.reset();
  if (cancelled) { release(); return; }
  fail_(error ? error : "Native image failed");
}
#endif
void StagedImage::loop() {
#if defined(USE_ESP32) || defined(PRINTSPHERE_NATIVE_WORKER_TEST)
  if (native_job_) { consume_native_worker_(); return; }
#endif
  if (!busy()) { disable_loop(); return; }
  if (active_generation_ != generation_) { release(); return; }
  const uint32_t now = millis();
  if ((phase_ == Phase::CONNECT || phase_ == Phase::DOWNLOAD || phase_ == Phase::NATIVE_HEADER || phase_ == Phase::NATIVE_PIXELS) &&
      (now - progressed_at_ >= timeout_ms_ || now - started_at_ >= timeout_ms_ * 3U)) {
    fail_("Image network timeout"); return;
  }
  if ((phase_ == Phase::PREPARE || phase_ == Phase::DECODE) && now - progressed_at_ >= DECODE_DEADLINE_MS) {
    fail_("Image decode timeout"); return;
  }
  if (phase_ == Phase::CONNECT) {
    const auto progress = http_->poll();
    if (progress == http_request::HttpRequestProgress::HTTP_REQUEST_PROGRESS_PENDING) return;
    if (progress == http_request::HttpRequestProgress::HTTP_REQUEST_PROGRESS_FAILED) {
      fail_("Image TLS / network connection failed"); return;
    }
    if (http_->status_code != 200) {
      const int code = http_->status_code;
      const char *detail = code == 401 || code == 403 ? "authorization" : code == 404 ? "entity not found" :
                           code >= 500 ? "HA / proxy server" : code >= 300 && code < 400 ? "redirect rejected" : "request failed";
      std::snprintf(status_text_.data(), status_text_.size(), "Image HTTP %d / %s", code, detail);
      fail_(status_text_.data()); return;
    }
    expected_bytes_ = http_->content_length;
    if (expected_bytes_ > max_download_bytes_) { fail_("Image exceeds 48KiB limit"); return; }
    progressed_at_ = now;
    phase_ = native_ ? Phase::NATIVE_HEADER : Phase::DOWNLOAD;
    status_ = "Image downloading";
    return;
  }
  if (phase_ == Phase::NATIVE_HEADER || phase_ == Phase::NATIVE_PIXELS) { native_loop_(); return; }
  if (phase_ == Phase::DOWNLOAD) {
    if (expected_bytes_ != 0 && encoded_.size() == expected_bytes_) { download_complete_(); return; }
    if (encoded_.size() == max_download_bytes_) {
      uint8_t overflow;
      const int count = http_->read_available(&overflow, 1);
      if (count > 0) fail_("Image exceeds 48KiB limit");
      else if (count < 0) fail_("Image read failed");
      else if (http_->is_read_complete()) download_complete_();
      return;
    }
    // Dynamic TLS RX buffers may have been freed between records. Leave room
    // for the next full16KiB record as well as the application reserve.
    const size_t network_reserve = secure_ ? 16384 : 0;
    if (heap_().free < reserve_bytes_ + network_reserve + EncodedImage::CHUNK_SIZE || !encoded_.ensure_tail()) {
      fail_("Image download memory unavailable"); return;
    }
    const size_t available = std::min(encoded_.tail_capacity(), max_download_bytes_ - encoded_.size());
    const int count = http_->read_available(encoded_.tail(), available);
    if (count < 0) { fail_("Image read failed"); return; }
    if (size_t(count) > available) { fail_("Image read size invalid"); return; }
    if (count > 0) { encoded_.commit(count); progressed_at_ = now; }
    // ESP-IDF's complete flag can become true while its internal receive
    // buffer still holds unread body bytes. Unknown-length bodies are only
    // complete after a zero-byte read drains that buffer. A positive read is
    // never enough evidence, even when is_read_complete() is already true.
    if ((expected_bytes_ != 0 && encoded_.size() >= expected_bytes_) ||
        (count == 0 && http_->is_read_complete())) download_complete_();
    return;
  }
  if (phase_ == Phase::PREPARE) { prepare_frame_(); return; }
  if (format_ == runtime_image::JPEG) {
    // One MCU row per pass; never call feed_data()'s blocking full JPEG path.
    const int result = frame_->decode_step();
    if (result == runtime_image::DECODE_STEP_DONE) finish_();
    else if (result != runtime_image::DECODE_STEP_MORE) fail_("Image JPEG decode failed");
    return;
  }
  const size_t available = std::min(feed_.size(), encoded_.size() - consumed_);
  if (!available || !encoded_.copy(consumed_, feed_.data(), available)) { fail_("Image PNG decode incomplete"); return; }
  const int count = frame_->feed_data(feed_.data(), available);
  if (count <= 0 || size_t(count) > available) { fail_("Image PNG decode failed"); return; }
  consumed_ += count;
  encoded_.discard_before(consumed_);
  if (consumed_ == encoded_.size()) finish_();
}
}  // namespace esphome::printsphere_image
