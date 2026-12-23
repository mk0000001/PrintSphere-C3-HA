#include "printsphere_bambu.h"
#ifdef USE_ESP32
#include "bambu_ca.h"
#include "esphome/core/log.h"
#include "esphome/components/network/util.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include <algorithm>
#include <cstdlib>
#include <ctime>
#include <new>

namespace esphome { namespace printsphere_bambu {
static const char *const TAG = "printsphere_bambu";
static constexpr uint32_t CONNECT_TIMEOUT_MS = 5000;
static constexpr uint32_t RX_RESERVE_BYTES = 16384;
static constexpr char PUSH_ALL[] = "{\"pushing\":{\"sequence_id\":\"0\",\"command\":\"pushall\"}}";

// A configured host is a single IPv4 address or DNS name, never a URL/port.
// The peer's certificate is independently checked against the printer serial.
static bool valid_host(const std::string &host) {
  if (host.empty() || host.size() > 63) return false;
  in_addr address{};
  if (inet_pton(AF_INET, host.c_str(), &address) == 1) {
    const uint32_t ip = ntohl(address.s_addr);
    return ip != 0 && ip != UINT32_MAX && (ip >> 24) != 127 && (ip >> 28) != 14;
  }
  bool all_numeric = true;
  size_t label_length = 0;
  char previous = 0;
  for (const unsigned char c : host) {
    all_numeric = all_numeric && ((c >= '0' && c <= '9') || c == '.');
    if (c == '.') {
      if (!label_length || previous == '-') return false;
      label_length = 0;
    } else {
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
            (c >= 'A' && c <= 'Z') || c == '-') || (!label_length && c == '-') || ++label_length > 63) return false;
    }
    previous = char(c);
  }
  return !all_numeric && label_length != 0 && previous != '-';
}

bool PrintSphereBambu::configure_slot(uint8_t slot, bool enabled, const std::string &host,
                                     const std::string &serial, const std::string &access_code, bool dual) {
  if (slot >= MAX_SLOTS) return false;
  Config next{};
  next.enabled = enabled; next.dual = dual;
  bool valid = true;
  if (enabled) {
    valid = valid_host(host);
    valid = valid && !serial.empty() && serial.size() < sizeof(next.serial) &&
      !access_code.empty() && access_code.size() < sizeof(next.code);
    for (const char c : serial) valid = valid && ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '-');
    for (const unsigned char c : access_code) valid = valid && c >= 33 && c <= 126;
    if (!valid) next.enabled = false;
    else { std::strcpy(next.host, host.c_str()); std::strcpy(next.serial, serial.c_str()); std::strcpy(next.code, access_code.c_str()); }
  }
  if (config_lock_) xSemaphoreTake(config_lock_, portMAX_DELAY);
  const Config &old = configs_[slot];
  const bool same = old.enabled == next.enabled && old.dual == next.dual &&
    std::strcmp(old.host, next.host) == 0 && std::strcmp(old.serial, next.serial) == 0 && std::strcmp(old.code, next.code) == 0;
  if (same) { if (config_lock_) xSemaphoreGive(config_lock_); return valid; }
  next.generation = old.generation + 1;
  if (!next.generation) ++next.generation;
  configs_[slot] = next;
  if (next.enabled) enabled_mask_.fetch_or(1U << slot);
  else enabled_mask_.fetch_and(~(1U << slot));
  generations_[slot].store(next.generation);
  if (config_lock_) xSemaphoreGive(config_lock_);
  states_[slot].store(uint8_t(valid ? enabled ? State::WAITING : State::DISABLED : State::CONFIG));
  reset_mask_.fetch_or(1U << slot);
  return valid;
}

PrintSphereBambu::Config PrintSphereBambu::config_(uint8_t slot) {
  if (config_lock_) xSemaphoreTake(config_lock_, portMAX_DELAY);
  const Config value = configs_[slot];
  if (config_lock_) xSemaphoreGive(config_lock_);
  return value;
}

void PrintSphereBambu::setup() {
  config_lock_ = xSemaphoreCreateMutex();
  frames_ = xQueueCreate(1, sizeof(Frame));
  if (!config_lock_ || !frames_) { this->mark_failed(); ESP_LOGE(TAG, "Cannot allocate transport queue"); return; }
  // Lower than ESPHome's loop task (priority 1), well below the Wi-Fi task.
  if (xTaskCreate(worker_entry_, "ps_bambu", 4096, this, tskIDLE_PRIORITY, &worker_task_) != pdPASS) {
    this->mark_failed(); ESP_LOGE(TAG, "Cannot start transport worker");
  }
}

void PrintSphereBambu::dump_config() {
  ESP_LOGCONFIG(TAG, "Bambu LAN: up to %u profiles, one verified TLS session", unsigned(MAX_SLOTS));
  ESP_LOGCONFIG(TAG, "  Dwell: %u ms; stale after: %u ms; receive limit: %u bytes", unsigned(dwell_ms_), unsigned(stale_ms_), unsigned(::printsphere::bambu::MAX_FRAME_BYTES));
}

bool PrintSphereBambu::network_idle() const {
  return transport_gate_.acknowledged_idle() && !rx_busy_.load() && !processing_.load() &&
    (!frames_ || uxQueueMessagesWaiting(frames_) == 0);
}

uint32_t PrintSphereBambu::age_ms(uint8_t slot) const {
  return slot < MAX_SLOTS && linked_[slot] ? millis() - last_seen_[slot] : UINT32_MAX;
}

const char *PrintSphereBambu::status(uint8_t slot) const {
  if (slot >= MAX_SLOTS) return "Invalid profile";
  const uint32_t generation = generations_[slot].load();
  const bool rejected = generation != 0 && generation == rejected_generations_[slot].load();
  switch (static_cast<State>(rejected ? rejected_states_[slot].load() : states_[slot].load())) {
    case State::DISABLED: return "HA / disabled";
    case State::WAITING: return "Waiting for turn";
    case State::CONNECTING: return "Connecting";
    case State::LIVE: return "LAN telemetry received";
    case State::BACKOFF: return "Offline; retry scheduled";
    case State::CLOCK: return "Waiting for clock";
    case State::MEMORY: return "Waiting for free heap";
    case State::AUTH: return "Access denied; check settings";
    case State::TLS: return "Certificate verification failed";
    case State::PAYLOAD: return "Invalid or oversized telemetry";
    case State::CONFIG: return "Invalid host / serial / access code";
    case State::STALE: return "Telemetry expired";
  }
  return "Unknown";
}

void PrintSphereBambu::set_link_(uint8_t slot, bool value) {
  if (linked_[slot] == value) return;
  linked_[slot] = value;
  link_callbacks_.call(slot, value);
}

void PrintSphereBambu::loop() {
  network_available_.store(network::is_connected());
  const uint32_t now = millis();
  const uint32_t resets = reset_mask_.exchange(0);
  const uint32_t fatal = fatal_mask_.exchange(0);
  for (size_t slot = 0; slot < MAX_SLOTS; ++slot) {
    if (resets & (1U << slot)) {
      set_link_(slot, false);
      decoders_[slot].reset();
      decoder_connections_[slot] = decoder_losses_[slot] = last_seen_[slot] = 0;
    }
    if (fatal & (1U << slot)) set_link_(slot, false);
    if (linked_[slot] && uint32_t(now - last_seen_[slot]) > stale_ms_) {
      set_link_(slot, false);
      states_[slot].store(uint8_t(State::STALE));
      if (decoders_[slot]) decoders_[slot]->begin_connection();
    }
  }
  if (!frames_ || uint32_t(now - last_parse_) < 50) return;
  Frame frame;
  if (xQueueReceive(frames_, &frame, 0) != pdTRUE) return;
  processing_.store(true); last_parse_ = now;
  const uint8_t slot = frame.slot;
  if (slot < MAX_SLOTS && frame.generation == generations_[slot].load() &&
      frame.generation != rejected_generations_[slot].load()) {
    const Config config = config_(slot);
    if (config.enabled) {
      if (!decoders_[slot]) decoders_[slot].reset(new (std::nothrow) ::printsphere::bambu::Decoder(config.dual, esp_random()));
      if (decoders_[slot]) {
        if (decoder_connections_[slot] != frame.connection || decoder_losses_[slot] != frame.losses) decoders_[slot]->begin_connection();
        decoder_connections_[slot] = frame.connection; decoder_losses_[slot] = frame.losses;
        const auto result = decoders_[slot]->ingest(frame.data, frame.size);
        if (result == ::printsphere::bambu::DecodeResult::ACCEPTED &&
            frame.generation != rejected_generations_[slot].load()) {
          last_seen_[slot] = frame.received_at;
          valid_connections_[slot].store(frame.connection);
          states_[slot].store(uint8_t(State::LIVE));
          set_link_(slot, true);
          snapshot_callbacks_.call(slot, decoders_[slot]->snapshot());
        } else if (result == ::printsphere::bambu::DecodeResult::INVALID || result == ::printsphere::bambu::DecodeResult::NEED_BASELINE) {
          decoders_[slot]->lost_frame();
          if (active_slot_.load() == slot) refresh_requested_.store(true);
        }
      } else states_[slot].store(uint8_t(State::MEMORY));
    }
  }
  std::free(frame.data);
  processing_.store(false);
  rx_busy_.store(false);
}

void PrintSphereBambu::worker_entry_(void *arg) { static_cast<PrintSphereBambu *>(arg)->worker_(); }

int PrintSphereBambu::next_slot_(uint32_t now) {
  const int preferred = selected_.load();
  auto eligible = [&](int slot) {
    const Config c = config_(slot);
    if (retry_generation_[slot] != c.generation) {
      retry_generation_[slot] = c.generation; retry_at_[slot] = 0; failures_[slot] = 0; fatal_[slot] = false;
    }
    return c.enabled && !fatal_[slot] && c.generation != rejected_generations_[slot].load() &&
      (retry_at_[slot] == 0 || int32_t(now - retry_at_[slot]) >= 0);
  };
  return rotation_.next(preferred, eligible);
}

bool PrintSphereBambu::connect_(uint8_t slot, uint32_t now) {
  active_config_ = config_(slot);
  if (!active_config_.enabled || transport_gate_.paused()) return false;
  active_slot_.store(slot);
  connected_.store(false); subscribed_.store(false); ended_.store(false);
  refresh_requested_.store(false); connected_at_.store(0); loss_count_.store(0);
  active_connection_ = ++connection_counter_; if (!active_connection_) active_connection_ = ++connection_counter_;
  std::snprintf(report_topic_, sizeof(report_topic_), "device/%s/report", active_config_.serial);
  std::snprintf(request_topic_, sizeof(request_topic_), "device/%s/request", active_config_.serial);
  char client_id[48]; std::snprintf(client_id, sizeof(client_id), "printsphere-%08x-%u", unsigned(esp_random()), unsigned(slot));

  esp_mqtt_client_config_t config{};
  config.broker.address.hostname = active_config_.host;
  config.broker.address.port = 8883;
  config.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
  // Native ESP-MQTT owns its TLS transport through every allocation failure.
  // Trust and expected identity are independent of the IP/DNS connect host.
  config.broker.verification.certificate = BAMBU_CA_PEM;
  config.broker.verification.certificate_len = 0;  // NUL-terminated PEM; native MQTT selects PEM parsing.
  config.broker.verification.common_name = active_config_.serial;
  config.broker.verification.skip_cert_common_name_check = false;
  config.network.timeout_ms = CONNECT_TIMEOUT_MS;
  config.network.disable_auto_reconnect = true;
  config.credentials.username = "bblp";
  config.credentials.authentication.password = active_config_.code;
  config.credentials.client_id = client_id;
  config.session.protocol_ver = MQTT_PROTOCOL_V_3_1_1;
  config.session.keepalive = 30;
  config.buffer.size = 1024; config.buffer.out_size = 256;
  config.outbox.limit = 1024;
  config.task.stack_size = 6144;
  config.task.priority = 1; // Lowered to idle priority before TLS work begins.
  client_ = esp_mqtt_client_init(&config);
  if (!client_) return false;
  if (esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, mqtt_event_, this) != ESP_OK) { clean_client_(); return false; }
  started_at_ = now; last_refresh_ = 0;
  states_[slot].store(uint8_t(State::CONNECTING));
  if (esp_mqtt_client_start(client_) != ESP_OK) { clean_client_(); return false; }
  client_started_ = true;
  return true;
}

void PrintSphereBambu::clean_client_() {
  if (client_) {
    if (client_started_) esp_mqtt_client_stop(client_);
    esp_mqtt_client_destroy(client_);
    client_ = nullptr; client_started_ = false;
  }
  // Callback thread has stopped before its assembly buffer is freed.
  if (assembly_) { std::free(assembly_); assembly_ = nullptr; rx_busy_.store(false); }
  assembly_size_ = assembly_used_ = 0;
  connected_.store(false); subscribed_.store(false);
  active_slot_.store(-1);
  // Avoid retaining a second credential copy after the connection is gone.
  volatile char *code = active_config_.code;
  for (size_t i = 0; i < sizeof(active_config_.code); ++i) code[i] = 0;
  transport_gate_.release();
}

void PrintSphereBambu::worker_() {
  while (!shutting_down_.load()) {
    const uint32_t now = millis();
    if (transport_gate_.paused() || !network_available_.load()) {
      if (client_ || active_slot_.load() >= 0) clean_client_();
      transport_gate_.acknowledge_pause();
      vTaskDelay(pdMS_TO_TICKS(100)); continue;
    }
    int slot = active_slot_.load();
    if (slot < 0) {
      slot = next_slot_(now);
      if (slot < 0) { vTaskDelay(pdMS_TO_TICKS(100)); continue; }
      // Certificates are date-checked. Never substitute an insecure context
      // while waiting for the configured time source to initialize.
      if (std::time(nullptr) < 1704067200) { states_[slot].store(uint8_t(State::CLOCK)); vTaskDelay(pdMS_TO_TICKS(250)); continue; }
      if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < min_free_heap_ ||
          heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < min_largest_block_) {
        states_[slot].store(uint8_t(State::MEMORY)); vTaskDelay(pdMS_TO_TICKS(250)); continue;
      }
      // Atomically claim the session. This fails if a pause was requested even
      // after the earlier check, so media cannot overlap a late TLS startup.
      if (!transport_gate_.try_acquire()) { vTaskDelay(pdMS_TO_TICKS(50)); continue; }
      if (!connect_(slot, now)) {
        clean_client_(); retry_at_[slot] = now + 10000; states_[slot].store(uint8_t(State::MEMORY));
      }
      vTaskDelay(pdMS_TO_TICKS(50)); continue;
    }
    const bool changed_config = generations_[slot].load() != active_config_.generation;
    const bool timed_out = !connected_.load() && uint32_t(now - started_at_) >= CONNECT_TIMEOUT_MS;
    const bool ready = connected_.load() && subscribed_.load();
    if (ready && (refresh_requested_.load() || !last_refresh_ || uint32_t(now - last_refresh_) > 60000) &&
        (!last_refresh_ || uint32_t(now - last_refresh_) >= 1000)) {
      refresh_requested_.store(false);
      // This is the only publish site and only supported outgoing message.
      esp_mqtt_client_publish(client_, request_topic_, PUSH_ALL, sizeof(PUSH_ALL) - 1, 0, false);
      last_refresh_ = now;
    }
    // This hot poll only needs to know whether rotation is possible. Avoid
    // ten mutex acquisitions and copies of host/access-code buffers per tick.
    const uint32_t enabled = enabled_mask_.load();
    const bool multiple_profiles = (enabled & (enabled - 1U)) != 0;
    const bool dwell_done = ready && multiple_profiles && uint32_t(now - connected_at_.load()) >= dwell_ms_;
    // A broker which accepts MQTT but never reports a usable full status must
    // not permanently monopolize the one connection, even with one profile.
    const bool no_data = ready && uint32_t(now - connected_at_.load()) >= CONNECT_TIMEOUT_MS && valid_connections_[slot].load() != active_connection_;
    if (changed_config || timed_out || ended_.load() || dwell_done || no_data) {
      const bool succeeded = valid_connections_[slot].load() == active_connection_;
      const State state = static_cast<State>(states_[slot].load());
      const bool rejected = rejected_generations_[slot].load() == active_config_.generation;
      if (!changed_config && rejected) { fatal_[slot] = true; fatal_mask_.fetch_or(1U << slot); }
      else if (!changed_config && !succeeded) {
        failures_[slot] = std::min<uint8_t>(failures_[slot] + 1, 5);
        retry_at_[slot] = now + std::min<uint32_t>(10000U << (failures_[slot] - 1), 120000U);
        if (state != State::PAYLOAD) states_[slot].store(uint8_t(State::BACKOFF));
      } else if (succeeded) { failures_[slot] = 0; retry_at_[slot] = 0; }
      clean_client_();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  clean_client_();
  worker_task_ = nullptr;
  vTaskDelete(nullptr);
}

void PrintSphereBambu::mark_loss_() {
  loss_count_.fetch_add(1);
  refresh_requested_.store(true);
}

void PrintSphereBambu::mqtt_event_(void *arg, esp_event_base_t, int32_t id, void *data) {
  auto *self = static_cast<PrintSphereBambu *>(arg);
  auto *event = static_cast<esp_mqtt_event_t *>(data);
  const int slot = self->active_slot_.load();
  switch (static_cast<esp_mqtt_event_id_t>(id)) {
    case MQTT_EVENT_BEFORE_CONNECT:
      vTaskPrioritySet(nullptr, tskIDLE_PRIORITY);
      break;
    case MQTT_EVENT_CONNECTED:
      self->connected_.store(true); self->connected_at_.store(millis());
      esp_mqtt_client_subscribe(event->client, self->report_topic_, 0);
      break;
    case MQTT_EVENT_SUBSCRIBED:
      self->subscribed_.store(true); self->refresh_requested_.store(true);
      break;
    case MQTT_EVENT_DISCONNECTED:
      self->connected_.store(false); self->subscribed_.store(false); self->ended_.store(true);
      break;
    case MQTT_EVENT_DATA:
      self->receive_(event);
      break;
    case MQTT_EVENT_ERROR:
      if (slot >= 0 && event->error_handle) {
        const auto *error = event->error_handle;
        State rejection = State::DISABLED;
        if (error->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED &&
            (error->connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME || error->connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED)) rejection = State::AUTH;
        else if (error->esp_tls_cert_verify_flags != 0) rejection = State::TLS;
        if (rejection != State::DISABLED) {
          self->rejected_states_[slot].store(uint8_t(rejection));
          self->rejected_generations_[slot].store(self->active_config_.generation);
          self->states_[slot].store(uint8_t(rejection));
          self->fatal_mask_.fetch_or(1U << slot);
        }
      }
      self->ended_.store(true);
      break;
    default: break;
  }
}

void PrintSphereBambu::receive_(esp_mqtt_event_handle_t event) {
  const int slot = active_slot_.load();
  if (slot < 0 || !event) return;
  if (event->current_data_offset < 0 || event->data_len < 0 || event->total_data_len <= 0 ||
      (event->data_len > 0 && !event->data)) {
    if (assembly_) { std::free(assembly_); assembly_ = nullptr; rx_busy_.store(false); }
    assembly_size_ = assembly_used_ = 0; drop_frame_ = true; mark_loss_(); return;
  }
  const size_t offset = size_t(event->current_data_offset), length = size_t(event->data_len), total = size_t(event->total_data_len);
  if (offset == 0) {
    if (assembly_) { std::free(assembly_); assembly_ = nullptr; rx_busy_.store(false); mark_loss_(); }
    assembly_size_ = assembly_used_ = 0;
    drop_frame_ = false;
    const size_t topic_length = std::strlen(report_topic_);
    if (!event->topic || event->topic_len != int(topic_length) || std::memcmp(event->topic, report_topic_, topic_length) != 0) { drop_frame_ = true; return; }
    if (total > ::printsphere::bambu::MAX_FRAME_BYTES || length > total) {
      drop_frame_ = true; mark_loss_(); states_[slot].store(uint8_t(State::PAYLOAD)); return;
    }
    // A queue overflow cannot silently discard a delta: require a new baseline.
    // One ownership token covers assembly, the queue AND main-loop parsing.
    // A queued frame cannot overlap a second large receive allocation.
    if (transport_gate_.paused() ||
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < total + RX_RESERVE_BYTES) {
      drop_frame_ = true; mark_loss_(); return;
    }
    bool expected = false;
    if (!rx_busy_.compare_exchange_strong(expected, true)) { drop_frame_ = true; mark_loss_(); return; }
    assembly_ = static_cast<char *>(heap_caps_malloc(total + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (!assembly_) { rx_busy_.store(false); drop_frame_ = true; mark_loss_(); return; }
    assembly_size_ = total;
  }
  if (drop_frame_) return;
  if (!assembly_ || total != assembly_size_ || offset != assembly_used_ || offset > total || length > total - offset) {
    if (assembly_) { std::free(assembly_); assembly_ = nullptr; rx_busy_.store(false); }
    assembly_size_ = assembly_used_ = 0; drop_frame_ = true; mark_loss_(); return;
  }
  if (length) std::memcpy(assembly_ + offset, event->data, length);
  assembly_used_ += length;
  if (assembly_used_ != assembly_size_) return;
  assembly_[assembly_size_] = 0;
  Frame frame{assembly_, uint32_t(assembly_size_), millis(), active_config_.generation, active_connection_, loss_count_.load(), uint8_t(slot)};
  if (xQueueSend(frames_, &frame, 0) != pdTRUE) { std::free(assembly_); rx_busy_.store(false); mark_loss_(); }
  assembly_ = nullptr; assembly_size_ = assembly_used_ = 0;
}

}}  // namespace esphome::printsphere_bambu
#endif
