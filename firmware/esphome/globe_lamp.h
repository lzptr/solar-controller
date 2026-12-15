#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include "esphome/components/light/light_state.h"

// Keep the partition states authoritative so local changes also reach HA.
class GlobeLamp {
 public:
  using Lights = std::array<esphome::light::LightState *, 10>;

  void setup(Lights lights) {
    lights_ = lights;
    for (size_t i = 0; i < lights_.size(); ++i) {
      if (lights_[i]->remote_values.get_color_mode() == esphome::light::ColorMode::UNKNOWN)
        paint(i, colours_[i], false);
    }
  }

  void off() {
    if (!lights_[0])  // GPIO fault reported before on_boot.
      return;
    for (auto *light : lights_)
      light->turn_off().set_transition_length(0).perform();
  }

  void preset(bool warm) {
    white_ = false;
    for (size_t i = 0; i < lights_.size(); ++i)
      paint(i, colours_[warm ? 0 : i], true);
  }

  // Temporary white mode keeps the user's individual colours for the next cycle.
  void press() {
    if (!lit()) {
      for (auto *light : lights_)
        light->turn_on().perform();
    } else if (white_ && still_warm()) {
      for (size_t i = 0; i < lights_.size(); ++i) {
        auto call = lights_[i]->turn_off();
        call.from_light_color_values(saved_[i]).set_state(false)
            .set_brightness(lights_[i]->remote_values.get_brightness())
            .set_transition_length(0).perform();
      }
      white_ = false;
    } else {
      for (size_t i = 0; i < lights_.size(); ++i)
        saved_[i] = lights_[i]->remote_values;
      preset(true);
      white_ = true;
    }
  }

  void step(int direction) {
    const bool active = lit();
    if (!active && direction < 0)
      return;
    // Thirty detents from 2% to full brightness, as on the original lamp.
    const float ratio = std::pow(50.0f, direction / 29.0f);
    for (auto *light : lights_) {
      const auto &v = light->remote_values;
      if (active && !v.is_on())
        continue;
      const float level = v.get_brightness() * ratio;
      if (level < 0.0199f && direction < 0 && active) {
        light->turn_off().set_transition_length(0).perform();
      } else {
        light->turn_on().set_brightness(std::clamp(level, 0.02f, 1.0f))
            .set_transition_length(0).perform();
      }
    }
  }

 private:
  struct RGBW { uint8_t r, g, b, w; };
  // Original linear RGBW palette in chain order. The Sun doubles as warm white.
  static constexpr RGBW colours_[] = {
      {255,110,0,60}, {40,30,20,120}, {160,110,20,60}, {0,60,200,40},
      {220,50,10,10}, {200,100,30,60}, {180,130,40,80}, {20,160,170,30},
      {10,40,255,10}, {120,70,50,60}};

  void paint(size_t i, RGBW c, bool on) {
    // ESPHome normalises RGB to its largest component. Keep its absolute gain.
    const float peak = std::max({c.r, c.g, c.b});
    auto call = lights_[i]->make_call();
    call.set_state(on).set_color_mode(esphome::light::ColorMode::RGB_WHITE)
        .set_color_brightness(peak / 255.0f)
        .set_rgbw(c.r / peak, c.g / peak, c.b / peak, c.w / 255.0f)
        .set_transition_length(0).perform();
  }

  bool lit() const {
    for (auto *light : lights_)
      if (light->remote_values.is_on())
        return true;
    return false;
  }

  // A new colour selected in HA supersedes the knob's temporary white mode.
  bool still_warm() const {
    for (auto *light : lights_) {
      const auto &v = light->remote_values;
      if (v.get_color_mode() != esphome::light::ColorMode::RGB_WHITE ||
          v.get_red() != 1 || v.get_green() != colours_[0].g / 255.0f ||
          v.get_blue() != 0 || v.get_white() != colours_[0].w / 255.0f ||
          v.get_color_brightness() != 1)
        return false;
    }
    return true;
  }

  Lights lights_{};
  bool white_{false};
  std::array<esphome::light::LightColorValues, 10> saved_{};
};

inline GlobeLamp globe_lamp;
