#pragma once

#include "esphome/core/component.h"
#include "esphome/core/helpers.h"
#include "bambu_protocol.h"
#include "transport_policy.h"

#ifdef USE_ESP32
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mqtt_client.h"

namespace esphome { namespace printsphere_bambu {

using Telemetry = ::printsphere::bambu::Telemetry;

class PrintSphereBambu : public Component {
 public:
  static constexpr size_t MAX_SLOTS = ::printsphere::bambu::MAX_PROFILES;
  using SnapshotCallback = std::function<void(uint8_t, const Telemetry &)>;
  using LinkCallback = std::function<void(uint8_t, bool)>;

  bool configure_slot(uint8_t slot, bool enabled, const std::string &host,
                      const std::string &serial, const std::string &access_code,
                      bool dual_nozzle = false);
  void set_selected(int slot) { selected_.store(slot >= 0 && slot < int(MAX_SLOTS) ? slot : -1); }
  void set_paused(bool paused) { transport_gate_.set_paused(paused); }
  void set_dwell_ms(uint32_t value) { dwell_ms_ = value; }
  void set_stale_ms(uint32_t value) { stale_ms_ = value; }
  void set_min_free_heap(uint32_t value) { min_free_heap_ = value; }
  void set_min_largest_block(uint32_t value) { min_largest_block_ = value; }
  void add_on_snapshot_callback(SnapshotCallback callback) { snapshot_callbacks_.add(std::move(callback)); }
  void add_on_link_callback(LinkCallback callback) { link_callbacks_.add(std::move(callback)); }
  // True only after TLS, MQTT task and receive buffers have been released.
  // A media loader must request pause and wait for this before allocating.
  bool network_idle() const;
  int active_slot() const { return active_slot_.load(); }
  bool linked(uint8_t slot) const { return slot < MAX_SLOTS && linked_[slot]; }
  uint32_t age_ms(uint8_t slot) const;
  const char *status(uint8_t slot) const;

  void setup() override;
  void loop() override;
  void dump_config() override;
  void on_shutdown() override { shutting_down_.store(true); transport_gate_.set_paused(true); }
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }

 protected:
  enum class State : uint8_t { DISABLED, WAITING, CONNECTING, LIVE, BACKOFF, CLOCK, MEMORY, AUTH, TLS, PAYLOAD, CONFIG, STALE };
  struct Config {
    char host[64]{};
    char serial[33]{};
    char code[33]{};
    uint32_t generation{0};
    bool enabled{false};
    bool dual{false};
  };
  struct Frame {
    char *data{nullptr};
    uint32_t size{0}, received_at{0}, generation{0}, connection{0}, losses{0};
    uint8_t slot{0};
  };
  static void worker_entry_(void *arg);
  static void mqtt_event_(void *arg, esp_event_base_t base, int32_t id, void *data);
  void worker_();
  void receive_(esp_mqtt_event_handle_t event);
  void clean_client_();
  Config config_(uint8_t slot);
  int next_slot_(uint32_t now);
  void mark_loss_();
  void set_link_(uint8_t slot, bool value);
  bool connect_(uint8_t slot, uint32_t now);

  std::array<Config, MAX_SLOTS> configs_{};
  std::array<std::unique_ptr<::printsphere::bambu::Decoder>, MAX_SLOTS> decoders_{};
  std::array<std::atomic<uint32_t>, MAX_SLOTS> generations_{};
  std::array<std::atomic<uint32_t>, MAX_SLOTS> valid_connections_{};
  std::array<std::atomic<uint32_t>, MAX_SLOTS> rejected_generations_{};
  std::array<std::atomic<uint8_t>, MAX_SLOTS> rejected_states_{};
  std::array<std::atomic<uint8_t>, MAX_SLOTS> states_{};
  std::array<uint32_t, MAX_SLOTS> last_seen_{};
  std::array<uint32_t, MAX_SLOTS> decoder_connections_{};
  std::array<uint32_t, MAX_SLOTS> decoder_losses_{};
  std::array<bool, MAX_SLOTS> linked_{};
  // Worker-only retry state. A config generation change clears a fatal latch.
  std::array<uint32_t, MAX_SLOTS> retry_at_{};
  std::array<uint32_t, MAX_SLOTS> retry_generation_{};
  std::array<uint8_t, MAX_SLOTS> failures_{};
  std::array<bool, MAX_SLOTS> fatal_{};

  std::atomic<int> selected_{0}, active_slot_{-1};
  ::printsphere::bambu::TransportGate transport_gate_;
  ::printsphere::bambu::RoundRobin<MAX_SLOTS> rotation_;
  std::atomic<bool> shutting_down_{false}, network_available_{false}, rx_busy_{false};
  std::atomic<bool> connected_{false}, subscribed_{false}, ended_{false}, refresh_requested_{false}, processing_{false};
  std::atomic<uint32_t> connected_at_{0}, loss_count_{0}, fatal_mask_{0}, reset_mask_{0}, enabled_mask_{0};
  QueueHandle_t frames_{nullptr};
  SemaphoreHandle_t config_lock_{nullptr};
  TaskHandle_t worker_task_{nullptr};
  esp_mqtt_client_handle_t client_{nullptr};
  Config active_config_{};
  uint32_t connection_counter_{0}, active_connection_{0}, started_at_{0}, last_refresh_{0};
  char report_topic_[80]{}, request_topic_[80]{};
  char *assembly_{nullptr};
  size_t assembly_size_{0}, assembly_used_{0};
  bool drop_frame_{false}, client_started_{false};
  uint32_t last_parse_{0};
  uint32_t dwell_ms_{5000}, stale_ms_{180000};
  uint32_t min_free_heap_{98304}, min_largest_block_{32768};
  CallbackManager<void(uint8_t, const Telemetry &)> snapshot_callbacks_;
  CallbackManager<void(uint8_t, bool)> link_callbacks_;
};

}}  // namespace esphome::printsphere_bambu
#endif
