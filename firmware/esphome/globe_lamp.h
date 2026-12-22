#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include "driver/usb_serial_jtag.h"
#include "esp_system.h"
#include "esphome/components/light/addressable_light.h"
#include "esphome/components/light/light_state.h"
#include "esphome/core/preferences.h"

class GlobeLamp {
 public:
  using Light = esphome::light::LightState;
  using Lights = std::array<Light *, 10>;
  static constexpr float MIN_BUDGET_MA = 100.0f;
  static constexpr float MAX_BUDGET_MA = 1600.0f;
  static constexpr float USB_BUDGET_MA = 400.0f;
  static constexpr float TRIP_MARGIN_MA = 200.0f;
  static constexpr float SCALE_MIN = 0.05f;
  static constexpr int OVERCURRENT_SAMPLES = 3;

  void setup(Lights lights, Light *warm) {
    lights_ = lights;
    warm_ = warm;
    storage_ = esphome::global_preferences->make_preference<Palette>(
        esphome::fnv1_hash("solar-controller.planet-colours.v1"), true);
    warm_storage_ = esphome::global_preferences->make_preference<WarmSetting>(
        esphome::fnv1_hash("solar-controller.warm-white.v2"), true);
    if (!warm_storage_.load(&warm_setting_)) {
      // The first version stored only RGBW. Start with the previous mean level.
      auto legacy = esphome::global_preferences->make_preference<RGBW>(
          esphome::fnv1_hash("solar-controller.warm-white.v1"), true);
      legacy.load(&warm_setting_.colour);
      float total = 0;
      for (auto *light : lights_)
        total += light->remote_values.get_brightness();
      warm_setting_.level = std::max(1L, std::lround(255 * total / lights_.size()));
      warm_storage_.save(&warm_setting_);
    }
    storage_.load(&colours_);
    for (size_t i = 0; i < lights_.size(); ++i)
      paint(lights_[i], colours_[i], false);
    paint(warm_, warm_setting_.colour, false, warm_setting_.level);
    ESP_LOGI("globe_lamp", "Ready (reset_reason=%d)", static_cast<int>(esp_reset_reason()));
  }

  bool warm_active() const { return warm_ && warm_->remote_values.is_on(); }
  bool usb_host_connected() const { return usb_host_; }
  float active_budget_ma() const { return active_budget_ma_; }
  float scale_percent() const { return std::round(scale_byte_ * 100.0f / 255.0f); }

  // Regulate LED output using measured TPS259531 current. Returns true on hard overcurrent trip.
  bool regulate(float measured_ma, bool led_power_on, float psu_budget_ma) {
    usb_host_ = usb_serial_jtag_is_connected();
    const float psu_ma =
        std::isfinite(psu_budget_ma) ? std::clamp(psu_budget_ma, MIN_BUDGET_MA, MAX_BUDGET_MA) : MAX_BUDGET_MA;
    active_budget_ma_ = usb_host_ ? std::min(psu_ma, USB_BUDGET_MA) : psu_ma;

    if (!warm_)
      return false;

    if (!led_power_on || (!warm_active() && !lit())) {
      overcurrent_count_ = 0;
      set_scale(1.0f, false);
      return false;
    }

    if (!std::isfinite(measured_ma))
      return ++overcurrent_count_ >= OVERCURRENT_SAMPLES;

    if (measured_ma >= active_budget_ma_ + TRIP_MARGIN_MA) {
      if (++overcurrent_count_ >= OVERCURRENT_SAMPLES)
        return true;
    } else {
      overcurrent_count_ = 0;
    }

    if (measured_ma > active_budget_ma_) {
      // Drop proportionally toward 95% of budget in one step to avoid hunting or tripping.
      const float target = std::min(scale_ * (active_budget_ma_ * 0.95f) / measured_ma, scale_ - 0.02f);
      set_scale(std::clamp(target, SCALE_MIN, 1.0f), true);
    } else if (scale_ < 1.0f && measured_ma < active_budget_ma_ * 0.88f) {
      // Smoothly recover once well below the [88%, 100%] deadband.
      const float headroom = (active_budget_ma_ * 0.92f - measured_ma) / active_budget_ma_;
      const float step = std::clamp(headroom * 0.25f, 0.01f, 0.05f);
      set_scale(std::min(1.0f, scale_ + step), true);
    }
    return false;
  }

  void save_colours() {
    if (warm_active())
      return;
    Palette next;
    for (size_t i = 0; i < lights_.size(); ++i)
      next[i] = current_colour(lights_[i]);
    if (!storage_.save(&next) || !esphome::global_preferences->sync()) {
      ESP_LOGE("globe_lamp", "Could not save planet colours to flash");
      return;
    }
    colours_ = next;
    ESP_LOGI("globe_lamp", "Planet colours saved to flash");
  }

  void save_warm_white() {
    if (!warm_active())
      return;
    const auto level = std::lround(warm_->remote_values.get_brightness() * 255);
    const WarmSetting next{current_colour(warm_), static_cast<uint8_t>(std::max(1L, level))};
    if (!warm_storage_.save(&next) || !esphome::global_preferences->sync()) {
      ESP_LOGE("globe_lamp", "Could not save warm white to flash");
      return;
    }
    warm_setting_ = next;
    ESP_LOGI("globe_lamp", "Warm white saved to flash");
  }

  void off() {
    if (!warm_)  // GPIO fault reported before on_boot.
      return;
    warm_->turn_off().set_transition_length(0).perform();
    for (auto *light : lights_)
      light->turn_off().set_transition_length(0).perform();
  }

  void preset(bool warm) {
    if (warm) {
      paint(warm_, warm_setting_.colour, true, warm_setting_.level);
      return;
    }
    for (size_t i = 0; i < lights_.size(); ++i)
      paint(lights_[i], colours_[i], true);
  }

  // Both sets of partitions write to the same strip. Stop the inactive set's
  // transitions, then repaint the active set because turning off clears pixels.
  void changed(bool warm_command) {
    if (!warm_ || switching_)
      return;
    if (!warm_command && !warm_active() && !warm_->current_values.is_on())
      return;
    const bool planets = lit();
    switching_ = true;
    if (warm_active() && (warm_command || !planets)) {
      bool cleared = false;
      for (auto *light : lights_) {
        if (warm_command && !light->remote_values.is_on() && !light->current_values.is_on() &&
            !light->is_transformer_active())
          continue;
        light->turn_off().set_transition_length(0).perform();
        cleared = true;
      }
      if (cleared)
        warm_->get_output()->update_state(warm_);
    } else if (planets) {
      warm_->turn_off().set_transition_length(0).perform();
      for (auto *light : lights_)
        light->get_output()->update_state(light);
    }
    switching_ = false;
  }

  void press() {
    if (warm_active()) {
      warm_->turn_off().set_transition_length(0).perform();
    } else if (!lit()) {
      for (auto *light : lights_)
        light->turn_on().perform();
    } else {
      preset(true);
    }
  }

  void step(int direction) {
    const bool active = warm_active() || lit();
    if (!active && direction < 0)
      return;
    // Thirty detents from 2% to full brightness, as on the original lamp.
    const float ratio = std::pow(50.0f, direction / 29.0f);
    auto adjust = [&](Light *light) {
      const auto &v = light->remote_values;
      if (active && !v.is_on())
        return;
      const float level = v.get_brightness() * ratio;
      if (level < 0.0199f && direction < 0 && active) {
        light->turn_off().set_transition_length(0).perform();
      } else {
        light->turn_on().set_brightness(std::clamp(level, 0.02f, 1.0f))
            .set_transition_length(0).perform();
      }
    };
    if (warm_active())
      adjust(warm_);
    else
      for (auto *light : lights_)
        adjust(light);
  }

 private:
  struct RGBW { uint8_t r, g, b, w; };
  struct WarmSetting { RGBW colour; uint8_t level; };
  using Palette = std::array<RGBW, 10>;
  static constexpr RGBW DEFAULT_WARM_WHITE{255, 110, 0, 60};
  esphome::ESPPreferenceObject storage_;
  esphome::ESPPreferenceObject warm_storage_;
  WarmSetting warm_setting_{DEFAULT_WARM_WHITE, 255};
  // Default linear RGBW palette in chain order, until the first explicit save.
  Palette colours_{{
      {255, 130, 0, 0},   // Sun
      {40, 30, 20, 120},  // Mercury
      {210, 88, 5, 22},   // Venus
      {0, 65, 200, 40},   // Earth
      {255, 22, 0, 0},    // Mars
      {220, 72, 5, 22},   // Jupiter
      {220, 150, 0, 15},  // Saturn
      {0, 155, 145, 50},  // Uranus
      {0, 80, 245, 10},   // Neptune
      {120, 70, 50, 60},  // Pluto
  }};

  // Use the target RGBW before on/off, dimming and current limiting.
  static RGBW current_colour(const Light *light) {
    const auto &v = light->remote_values;
    const auto c = esphome::light::color_from_light_color_values(v);
    return v.get_color_mode() == esphome::light::ColorMode::WHITE
               ? RGBW{0, 0, 0, c.w}
               : RGBW{c.r, c.g, c.b, c.w};
  }

  static void paint(Light *light, RGBW c, bool on, uint8_t level = 0) {
    // ESPHome normalises RGB to its largest component. Keep its absolute gain.
    const float peak = std::max({c.r, c.g, c.b});
    const float divisor = std::max(peak, 1.0f);  // White-only colours have no RGB.
    auto call = light->make_call();
    if (level)
      call.set_brightness(level / 255.0f);
    call.set_state(on).set_color_mode(esphome::light::ColorMode::RGB_WHITE)
        .set_color_brightness(peak / 255.0f)
        .set_rgbw(c.r / divisor, c.g / divisor, c.b / divisor, c.w / 255.0f)
        .set_transition_length(0).perform();
  }

  bool lit() const {
    for (auto *light : lights_)
      if (light->remote_values.is_on())
        return true;
    return false;
  }

  void set_scale(float next, bool repaint) {
    scale_ = std::clamp(next, SCALE_MIN, 1.0f);
    const uint8_t byte = esphome::light::to_uint8_scale(scale_);
    if (byte == scale_byte_)
      return;
    scale_byte_ = byte;
    const float s = byte / 255.0f;
    if (warm_)
      static_cast<esphome::light::AddressableLight *>(warm_->get_output())->set_correction(s, s, s, s);
    for (auto *light : lights_)
      static_cast<esphome::light::AddressableLight *>(light->get_output())->set_correction(s, s, s, s);
    if (!repaint)
      return;
    if (warm_active()) {
      warm_->get_output()->update_state(warm_);
    } else {
      for (auto *light : lights_) {
        if (light->remote_values.is_on() || light->current_values.is_on())
          light->get_output()->update_state(light);
      }
    }
  }

  Lights lights_{};
  Light *warm_{nullptr};
  bool switching_{false};
  bool usb_host_{false};
  float active_budget_ma_{MAX_BUDGET_MA};
  float scale_{1.0f};
  uint8_t scale_byte_{255};
  int overcurrent_count_{0};
};

inline GlobeLamp globe_lamp;
