/*
 * Copyright (C) 2024  Konnected Inc.
 * Copyright (C) 2026  CircuitSetup
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "esphome/components/light/light_output.h"
#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include "gdo.h"

namespace esphome {
namespace secplus_gdo {

class GDOLight : public light::LightOutput, public Component {
    public:
        void dump_config() override { ESP_LOGCONFIG(TAG, "GDO light configured"); }
        light::LightTraits get_traits() override {
            auto traits = light::LightTraits();
            traits.set_supported_color_modes({light::ColorMode::ON_OFF});
            return traits;
        }

        void setup_state(light::LightState *state) override { this->state_ = state; }

        void write_state(light::LightState *state) override {
            if (!this->synced_) {
                ESP_LOGW(TAG, "Ignoring light command while opener is not synced");
                this->set_state(this->light_state_);
                return;
            }

            if (state == nullptr) {
                ESP_LOGE(TAG, "Cannot control light without a valid LightState");
                return;
            }

            bool binary;
            state->current_values_as_binary(&binary);
            const auto err = binary ? gdo_light_on() : gdo_light_off();
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "Failed to send light command: %s", esp_err_to_name(err));
                this->set_state(this->light_state_);
            }
        }

        void set_state(gdo_light_state_t state) {
            if (state == GDO_LIGHT_STATE_MAX) {
                return;
            }

            this->light_state_ = state;
            ESP_LOGI(TAG, "Light state: %s", gdo_light_state_to_string(state));
            if (this->state_ == nullptr) {
                ESP_LOGW(TAG, "Skipping light publish because LightState is not ready yet");
                return;
            }

            const bool is_on = state == GDO_LIGHT_STATE_ON;
            this->state_->current_values.set_state(is_on);
            this->state_->remote_values.set_state(is_on);
            this->state_->publish_state();
        }

        void set_sync_state(bool synced) { this->synced_ = synced; }

    private:
        light::LightState *state_{nullptr};
        gdo_light_state_t light_state_{GDO_LIGHT_STATE_MAX};
        static constexpr auto TAG{"GDOLight"};
        bool synced_{false};
    }; // GDOLight
} // namespace secplus_gdo
} // namespace esphome
