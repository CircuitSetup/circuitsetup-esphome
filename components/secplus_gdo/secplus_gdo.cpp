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

#include "secplus_gdo.h"

#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_private/panic_internal.h"
#include "esphome/core/defines.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "hal/gpio_ll.h"
#include "inttypes.h"
#include "esp_timer.h"

namespace esphome {
namespace secplus_gdo {

    constexpr char TAG[] = "secplus_gdo";
    constexpr uint8_t ROLLING_CODE_ANCHOR_RETRIES = 3;
    constexpr uint8_t FAST_DIAGNOSTIC_RETRIES = 3;
    constexpr uint32_t DIAGNOSTIC_RETRY_DELAY_MS = 1000;
    constexpr uint32_t DIAGNOSTIC_COOLDOWN_MS = 60000;

    static void process_gdo_event(const gdo_status_t *status, gdo_cb_event_t event, GDOComponent *gdo) {
        switch (event) {
        case GDO_CB_EVENT_SYNCED: {
            const bool has_opener_status = status->door != GDO_DOOR_STATE_UNKNOWN;
            // A delayed first sync event may already contain an expired door report.
            if (status->synced || !has_opener_status) {
                gdo->reset_diagnostic_resync_state();
            } else {
                gdo->schedule_diagnostic_data_resync();
            }
            const bool effective_synced = gdo->has_opener_connection(*status);
            ESP_LOGI(TAG, "Synced: %s, gdolib diagnostic sync: %s, protocol: %s",
                     effective_synced ? "true" : "false", status->synced ? "complete" : "incomplete",
                     gdo_protocol_type_to_string(status->protocol));
            if (status->protocol == GDO_PROTOCOL_SEC_PLUS_V2) {
                ESP_LOGI(TAG, "Client ID: %" PRIu32 ", Rolling code: %" PRIu32, status->client_id, status->rolling_code);
                if (status->synced) {
                    // A cached door state alone cannot confirm that an outgoing diagnostic request was received.
                    gdo->set_client_id(status->client_id);
                    gdo->set_rolling_code(status->rolling_code);
                }
            }

            if (!status->synced) {
                if (!has_opener_status && (status->protocol == 0 || status->protocol == GDO_PROTOCOL_SEC_PLUS_V2)) {
                    bool rolling_code_search_advanced = false;
                    const auto next_rolling_code =
                        gdo->next_rolling_code_search_value(status->rolling_code, &rolling_code_search_advanced);
                    if (gdo_set_rolling_code(next_rolling_code) != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to set rolling code");
                    } else {
                        if (rolling_code_search_advanced) {
                            ESP_LOGI(TAG, "Rolling code search advanced to %" PRIu32 ", retrying sync",
                                     next_rolling_code);
                        } else {
                            ESP_LOGI(TAG, "Retrying rolling code anchor %" PRIu32, next_rolling_code);
                        }
                        const auto err = gdo_sync();
                        if (err != ESP_OK) {
                            ESP_LOGE(TAG, "Failed to start resync: %s", esp_err_to_name(err));
                        }
                    }
                }
            } else {
                gdo->set_protocol_state(status->protocol);
            }

            gdo->set_sync_state(effective_synced);
            break;
        }
        case GDO_CB_EVENT_LIGHT:
            gdo->set_light_state(status->light);
            break;
        case GDO_CB_EVENT_LOCK:
            gdo->set_lock_state(status->lock);
            break;
        case GDO_CB_EVENT_DOOR_POSITION: {
            const float position = status->door_position < 0 ? -1.0f :
                static_cast<float>(10000 - status->door_position) / 10000.0f;
            gdo->set_door_state(status->door, position);
            if (status->door != GDO_DOOR_STATE_OPENING && status->door != GDO_DOOR_STATE_CLOSING) {
                gdo->set_motor_state(GDO_MOTOR_STATE_OFF);
            }
            break;
        }
        case GDO_CB_EVENT_LEARN:
            ESP_LOGI(TAG, "Learn: %s", gdo_learn_state_to_string(status->learn));
            gdo->set_learn_state(status->learn);
            break;
        case GDO_CB_EVENT_OBSTRUCTION:
            ESP_LOGI(TAG, "Obstruction: %s", gdo_obstruction_state_to_string(status->obstruction));
            gdo->set_obstruction(status->obstruction);
            break;
        case GDO_CB_EVENT_MOTION:
            ESP_LOGI(TAG, "Motion: %s", gdo_motion_state_to_string(status->motion));
            gdo->set_motion_state(status->motion);
            break;
        case GDO_CB_EVENT_BATTERY:
            ESP_LOGI(TAG, "Battery: %s", gdo_battery_state_to_string(status->battery));
            gdo->set_battery_state(status->battery);
            break;
        case GDO_CB_EVENT_BUTTON:
            ESP_LOGI(TAG, "Button: %s", gdo_button_state_to_string(status->button));
            gdo->set_button_state(status->button);
            break;
        case GDO_CB_EVENT_MOTOR:
            ESP_LOGI(TAG, "Motor: %s", gdo_motor_state_to_string(status->motor));
            gdo->set_motor_state(status->motor);
            break;
        case GDO_CB_EVENT_OPENINGS:
            ESP_LOGI(TAG, "Openings: %" PRIu16, status->openings);
            gdo->set_openings(status->openings);
            break;
        case GDO_CB_EVENT_TTC:
            ESP_LOGI(TAG, "Time to close: %" PRIu16, status->ttc_seconds);
            break;
        case GDO_CB_EVENT_PAIRED_DEVICES:
            ESP_LOGI(TAG,
                     "Paired devices: %" PRIu8 " remotes, %" PRIu8 " keypads, %" PRIu8 " wall controls, %" PRIu8
                     " accessories, %" PRIu8 " total",
                     status->paired_devices.total_remotes, status->paired_devices.total_keypads,
                     status->paired_devices.total_wall_controls, status->paired_devices.total_accessories,
                     status->paired_devices.total_all);
            gdo->set_paired_devices(status->paired_devices);
            break;
        case GDO_CB_EVENT_OPEN_DURATION_MEASUREMENT:
            ESP_LOGI(TAG, "Open duration: %" PRIu16, status->open_ms);
            gdo->set_open_duration(status->open_ms);
            break;
        case GDO_CB_EVENT_CLOSE_DURATION_MEASUREMENT:
            ESP_LOGI(TAG, "Close duration: %" PRIu16, status->close_ms);
            gdo->set_close_duration(status->close_ms);
            break;
        default:
            ESP_LOGI(TAG, "Unknown event: %d", event);
            break;
        }
    }

    static void gdo_event_handler(const gdo_status_t *status, gdo_cb_event_t event, void *arg) {
        auto *gdo = static_cast<GDOComponent *>(arg);
        if (gdo == nullptr || status == nullptr) {
            return;
        }

        gdo->defer_gdo_event(*status, event);
    }

    // gdolib's task must not publish, log, allocate, or touch ESPHome's scheduler (#148 upstream).
    void GDOComponent::defer_gdo_event(const gdo_status_t &status, gdo_cb_event_t event) {
        auto *slot = this->free_events_.pop();
        if (slot == nullptr) {
            this->event_queue_.increment_dropped_count();
            if (event == GDO_CB_EVENT_SYNCED) {
                this->sync_event_dropped_.store(true, std::memory_order_release);
            }
            if (event == GDO_CB_EVENT_MOTOR && status.motor == GDO_MOTOR_STATE_ON) {
                this->motor_on_event_dropped_.store(true, std::memory_order_release);
            }
            this->refresh_needed_.store(true, std::memory_order_release);
        } else {
            slot->status = status;
            slot->event = event;
            // With a slot held here, the equally sized event queue cannot be full.
            this->event_queue_.push(slot);
        }
        this->enable_loop_soon_any_context();
    }

    void GDOComponent::handle_gdo_event_(const gdo_status_t &status, gdo_cb_event_t event) {
        if (status.protocol > 0 && status.protocol < GDO_PROTOCOL_MAX) {
            this->status_.protocol = status.protocol;
        }
        if (event == GDO_CB_EVENT_DOOR_POSITION) {
            this->observe_door_state_(status);
        }
        process_gdo_event(&status, event, this);
    }

    void GDOComponent::observe_door_state_(const gdo_status_t &status) {
        this->status_.door = status.door;
        if (this->diagnostic_status_ms_ != status.last_status_ms) {
            this->diagnostic_status_ms_ = status.last_status_ms;
            if (!status.synced && this->diagnostic_retry_count_ != 0 && status.door != GDO_DOOR_STATE_UNKNOWN) {
                this->arm_diagnostic_status_expiry_();
                this->set_sync_state(this->has_opener_connection(status));
            }
        }
    }

    void GDOComponent::loop() {
        while (auto *slot = this->event_queue_.pop()) {
            this->handle_gdo_event_(slot->status, slot->event);
            this->free_events_.push(slot);
        }

        const auto dropped = this->event_queue_.get_and_reset_dropped_count();
        if (dropped != 0) {
            ESP_LOGW(TAG, "Dropped %" PRIu16 " GDO events, refreshing current status", dropped);
        }
        if (this->refresh_needed_.exchange(false, std::memory_order_acquire) && !this->republish_status_()) {
            this->refresh_needed_.store(true, std::memory_order_release);
            return;
        }

        // ESPHome applies pending cross-task wake requests after this disable.
        this->disable_loop();
    }

    bool GDOComponent::republish_status_() {
        // A sync event dropped after this exchange belongs to the next snapshot.
        const bool sync_event_dropped = this->sync_event_dropped_.exchange(false, std::memory_order_acquire);
        const bool motor_on_event_dropped = this->motor_on_event_dropped_.exchange(false, std::memory_order_acquire);
        gdo_status_t status{};
        if (gdo_get_status(&status) != ESP_OK) {
            if (sync_event_dropped) {
                this->sync_event_dropped_.store(true, std::memory_order_release);
            }
            if (motor_on_event_dropped) {
                this->motor_on_event_dropped_.store(true, std::memory_order_release);
            }
            return false;
        }

        // Consume the old command attribution before publishing can trigger a new command.
        if (motor_on_event_dropped) {
            this->button_triggered_ = false;
            this->cover_triggered_ = false;
        }
        if (status.protocol > 0 && status.protocol < GDO_PROTOCOL_MAX) {
            this->status_.protocol = status.protocol;
            if (status.synced) {
                this->set_protocol_state(status.protocol);
            }
        }
        this->observe_door_state_(status);
        if (sync_event_dropped) {
            this->handle_gdo_event_(status, GDO_CB_EVENT_SYNCED);
        } else {
            const bool effective_synced = this->has_opener_connection(status);
            this->set_sync_state(effective_synced);
            if (status.synced && status.protocol == GDO_PROTOCOL_SEC_PLUS_V2) {
                this->set_client_id(status.client_id);
                this->set_rolling_code(status.rolling_code);
            }
        }
        this->set_door_state(status.door, status.door_position < 0 ? -1.0f :
                             static_cast<float>(10000 - status.door_position) / 10000.0f);
        this->set_light_state(status.light);
        this->set_lock_state(status.lock);
        this->set_obstruction(status.obstruction);
        this->set_motion_state(status.motion);
        this->set_battery_state(status.battery);
        this->set_learn_state(status.learn);
        this->set_openings(status.openings);
        this->set_paired_devices(status.paired_devices);
        if (status.open_ms != 0) {
            this->set_open_duration(status.open_ms);
        }
        if (status.close_ms != 0) {
            this->set_close_duration(status.close_ms);
        }

        // Refresh latched button/motor levels without repeating press or remote-detection side effects.
        if (this->button_sensor_ != nullptr) {
            this->button_sensor_->publish(status.button == GDO_BUTTON_STATE_PRESSED);
        }
        if (this->motor_sensor_ != nullptr) {
            this->motor_sensor_->publish(status.motor == GDO_MOTOR_STATE_ON);
        }
        return true;
    }

    void GDOComponent::start_gdo() {
        this->start_if_ready_();
    }

    void GDOComponent::register_binary_sensor(GDOBinarySensor *sensor) {
        if (sensor == nullptr) {
            return;
        }

        switch (sensor->get_type()) {
        case GDOBinarySensorType::MOTION:
            this->motion_sensor_ = sensor;
            break;
        case GDOBinarySensorType::OBSTRUCTION:
            this->obstruction_sensor_ = sensor;
            break;
        case GDOBinarySensorType::MOTOR:
            this->motor_sensor_ = sensor;
            break;
        case GDOBinarySensorType::BUTTON:
            this->button_sensor_ = sensor;
            break;
        case GDOBinarySensorType::SYNC:
            this->sync_sensor_ = sensor;
            break;
        case GDOBinarySensorType::WIRELESS_REMOTE:
            this->wireless_remote_sensor_ = sensor;
            break;
        }
    }

    void GDOComponent::register_sensor(GDOStat *sensor) {
        if (sensor == nullptr) {
            return;
        }

        switch (sensor->get_type()) {
        case GDOStatType::OPENINGS:
            this->openings_sensor_ = sensor;
            break;
        case GDOStatType::PAIRED_DEVICES_TOTAL:
            this->paired_total_sensor_ = sensor;
            break;
        case GDOStatType::PAIRED_DEVICES_REMOTES:
            this->paired_remotes_sensor_ = sensor;
            break;
        case GDOStatType::PAIRED_DEVICES_KEYPADS:
            this->paired_keypads_sensor_ = sensor;
            break;
        case GDOStatType::PAIRED_DEVICES_WALL_CONTROLS:
            this->paired_wall_controls_sensor_ = sensor;
            break;
        case GDOStatType::PAIRED_DEVICES_ACCESSORIES:
            this->paired_accessories_sensor_ = sensor;
            break;
        }
    }

    void GDOComponent::register_text_sensor(GDOTextSensor *sensor) {
        if (sensor == nullptr) {
            return;
        }

        switch (sensor->get_type()) {
        case GDOTextSensorType::BATTERY:
            this->battery_sensor_ = sensor;
            break;
        }
    }

    void GDOComponent::register_number(GDONumber *num) {
        if (num == nullptr) {
            return;
        }

        switch (num->get_type()) {
        case GDONumberType::OPEN_DURATION:
            this->open_duration_ = num;
            num->set_control_function([](double value) { return gdo_set_open_duration(static_cast<uint16_t>(value)); });
            break;
        case GDONumberType::CLOSE_DURATION:
            this->close_duration_ = num;
            num->set_control_function([](double value) { return gdo_set_close_duration(static_cast<uint16_t>(value)); });
            break;
        case GDONumberType::CLIENT_ID:
            this->client_id_ = num;
            num->set_control_function([](double value) { return gdo_set_client_id(static_cast<uint32_t>(value)); });
            break;
        case GDONumberType::ROLLING_CODE:
            this->rolling_code_ = num;
            num->set_control_function([this](double value) {
                const auto rolling_code = static_cast<uint32_t>(value);
                const auto err = gdo_set_rolling_code(rolling_code);
                if (err == ESP_OK) {
                    this->remember_rolling_code_(rolling_code);
                }
                return err;
            });
            break;
        }
    }

    void GDOComponent::register_switch(GDOSwitch *sw) {
        if (sw == nullptr) {
            return;
        }

        switch (sw->get_type()) {
        case SwitchType::LEARN:
            this->learn_switch_ = sw;
            break;
        case SwitchType::TOGGLE_ONLY:
            this->toggle_only_switch_ = sw;
            break;
        }
    }

    void GDOComponent::set_motion_state(gdo_motion_state_t state) {
        if (this->motion_sensor_ != nullptr) {
            this->motion_sensor_->publish(state == GDO_MOTION_STATE_DETECTED);
        }
    }

    void GDOComponent::set_obstruction(gdo_obstruction_state_t state) {
        if (this->obstruction_sensor_ != nullptr) {
            this->obstruction_sensor_->publish(state == GDO_OBSTRUCTION_STATE_OBSTRUCTED);
        }
    }

    void GDOComponent::set_button_state(gdo_button_state_t state) {
        if (state == GDO_BUTTON_STATE_PRESSED) {
            this->button_triggered_ = true;
            if (this->door_ != nullptr) {
                this->door_->cancel_pre_close_warning();
            }
        }

        if (this->button_sensor_ != nullptr) {
            this->button_sensor_->publish(state == GDO_BUTTON_STATE_PRESSED);
        }
    }

    void GDOComponent::set_motor_state(gdo_motor_state_t state) {
        if (this->motor_sensor_ != nullptr) {
            this->motor_sensor_->publish(state == GDO_MOTOR_STATE_ON);
        }

        if (state == GDO_MOTOR_STATE_ON) {
            if (!this->button_triggered_ && !this->cover_triggered_ && this->wireless_remote_sensor_ != nullptr) {
                this->wireless_remote_sensor_->publish(true);
                this->set_timeout("wireless_remote_off", 500, [this]() {
                    if (this->wireless_remote_sensor_ != nullptr) {
                        this->wireless_remote_sensor_->publish(false);
                    }
                });
            }
            this->button_triggered_ = false;
            this->cover_triggered_ = false;
        }
    }

    void GDOComponent::set_battery_state(gdo_battery_state_t state) {
        if (this->battery_sensor_ != nullptr && state != GDO_BATT_STATE_UNKNOWN) {
            this->battery_sensor_->update_state(gdo_battery_state_to_string(state));
        }
    }

    void GDOComponent::set_openings(uint16_t openings) {
        if (this->openings_sensor_ != nullptr) {
            this->openings_sensor_->update_state(openings);
        }
    }

    void GDOComponent::set_paired_devices(const gdo_paired_device_t &paired_devices) {
        if (this->paired_total_sensor_ != nullptr) {
            this->paired_total_sensor_->update_state(paired_devices.total_all);
        }
        if (this->paired_remotes_sensor_ != nullptr) {
            this->paired_remotes_sensor_->update_state(paired_devices.total_remotes);
        }
        if (this->paired_keypads_sensor_ != nullptr) {
            this->paired_keypads_sensor_->update_state(paired_devices.total_keypads);
        }
        if (this->paired_wall_controls_sensor_ != nullptr) {
            this->paired_wall_controls_sensor_->update_state(paired_devices.total_wall_controls);
        }
        if (this->paired_accessories_sensor_ != nullptr) {
            this->paired_accessories_sensor_->update_state(paired_devices.total_accessories);
        }
    }

    esp_err_t GDOComponent::init_driver_() {
        gdo_config_t gdo_conf = {
            .uart_num = UART_NUM_1,
            .obst_from_status = true,
            .invert_uart = true,
            .uart_tx_pin = (gpio_num_t) GDO_UART_TX_PIN,
            .uart_rx_pin = (gpio_num_t) GDO_UART_RX_PIN,
            .obst_in_pin = (gpio_num_t) -1,
        };

        const auto err = gdo_init(&gdo_conf);
        if (err == ESP_OK) {
            this->initialized_ = true;
        }
        return err;
    }

    void GDOComponent::release_uart_tx_pin_to_safe_state_() {
        // Resetting the pin would briefly pull the inverted TX stage high.
        const auto tx = (gpio_num_t) GDO_UART_TX_PIN;
        gpio_set_pull_mode(tx, GPIO_PULLDOWN_ONLY);
        gpio_set_level(tx, 0);
        gpio_set_direction(tx, GPIO_MODE_OUTPUT);
    }

    void GDOComponent::sync_toggle_only_() {
        bool toggle_only = this->status_.toggle_only;
        if (this->toggle_only_switch_ != nullptr) {
            this->toggle_only_switch_->set_control_function([this](bool state) {
                this->status_.toggle_only = state;
                if (this->door_ != nullptr) {
                    this->door_->set_toggle_only(state);
                }
                if (this->initialized_) {
                    gdo_set_toggle_only(state);
                }
            });
            toggle_only = this->toggle_only_switch_->state;
        }

        this->status_.toggle_only = toggle_only;
        if (this->door_ != nullptr) {
            this->door_->set_toggle_only(toggle_only);
        }
        if (this->initialized_) {
            gdo_set_toggle_only(toggle_only);
        }
    }

    void GDOComponent::start_if_ready_() {
        if (!this->initialized_ || this->started_) {
            return;
        }

        const auto err = gdo_start(gdo_event_handler, this);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to start secplus GDO: %s", esp_err_to_name(err));
            return;
        }

        this->started_ = true;
        ESP_LOGI(TAG, "secplus GDO started");
    }

    void GDOComponent::reset_event_queue_() {
        // The gdolib producer must be stopped; reclaim even a slot abandoned mid-callback.
        while (this->event_queue_.pop() != nullptr) {}
        while (this->free_events_.pop() != nullptr) {}
        for (auto &slot : this->event_slots_) {
            this->free_events_.push(&slot);
        }
        this->event_queue_.get_and_reset_dropped_count();
        this->free_events_.get_and_reset_dropped_count();
        this->refresh_needed_.store(false, std::memory_order_relaxed);
        this->sync_event_dropped_.store(false, std::memory_order_relaxed);
        this->motor_on_event_dropped_.store(false, std::memory_order_relaxed);
    }

    void GDOComponent::setup() {
        this->status_ = {};
        this->reset_event_queue_();

        // Initialize the driver first so child entities can restore saved preferences before we start it.
        const auto init_err = this->init_driver_();
        if (init_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize secplus GDO: %s", esp_err_to_name(init_err));
            this->release_uart_tx_pin_to_safe_state_();
            this->mark_failed();
            return;
        }

        const auto status_err = gdo_get_status(&this->status_);
        if (status_err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to load initial GDO status: %s", esp_err_to_name(status_err));
        } else if (this->status_.rolling_code != 0) {
            this->remember_rolling_code_(this->status_.rolling_code);
        }

        this->sync_toggle_only_();
        this->defer([this]() { this->start_if_ready_(); });
        this->set_timeout("startup_secplus_status_log", 20000, []() {
            gdo_status_t status{};
            const auto err = gdo_get_status(&status);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to read startup Security+ status: %s", esp_err_to_name(err));
                return;
            }

            if (status.protocol == GDO_PROTOCOL_SEC_PLUS_V2) {
                ESP_LOGI(TAG,
                         "Startup Security+ state: opener status: %s, gdolib diagnostic sync: %s, Client ID: %" PRIu32
                         ", Rolling code: %" PRIu32,
                         status.door != GDO_DOOR_STATE_UNKNOWN ? "received" : "not received",
                         status.synced ? "complete" : "incomplete", status.client_id, status.rolling_code);
            }
        });
        this->set_interval("rolling_code_checkpoint", 5 * 60 * 1000, [this]() {
            if (!this->initialized_ || !this->started_) {
                return;
            }
            gdo_status_t status{};
            if (gdo_get_status(&status) == ESP_OK && status.synced &&
                status.protocol == GDO_PROTOCOL_SEC_PLUS_V2) {
                // GDONumber skips unchanged counters and ESPHome batches flash writes.
                this->set_rolling_code(status.rolling_code);
            }
        });
    }

    void GDOComponent::dump_config() {
        ESP_LOGCONFIG(TAG, "secplus GDO:");
        ESP_LOGCONFIG(TAG, "  UART TX pin: %d", GDO_UART_TX_PIN);
        ESP_LOGCONFIG(TAG, "  UART RX pin: %d", GDO_UART_RX_PIN);
        ESP_LOGCONFIG(TAG, "  Initialized: %s", YESNO(this->initialized_));
        ESP_LOGCONFIG(TAG, "  Started: %s", YESNO(this->started_));
        ESP_LOGCONFIG(TAG, "  Cover registered: %s", YESNO(this->door_ != nullptr));
        ESP_LOGCONFIG(TAG, "  Light registered: %s", YESNO(this->light_ != nullptr));
        ESP_LOGCONFIG(TAG, "  Lock registered: %s", YESNO(this->lock_ != nullptr));
        ESP_LOGCONFIG(TAG, "  Protocol select registered: %s", YESNO(this->protocol_select_ != nullptr));
        ESP_LOGCONFIG(TAG, "  Toggle-only switch registered: %s", YESNO(this->toggle_only_switch_ != nullptr));
        ESP_LOGCONFIG(TAG, "  Learn switch registered: %s", YESNO(this->learn_switch_ != nullptr));
    }

    void GDOComponent::on_shutdown() {
        this->reset_diagnostic_resync_state();
        if (!this->initialized_) {
            return;
        }

        const auto err = gdo_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Failed to deinitialize secplus GDO: %s", esp_err_to_name(err));
            return;
        }

        this->release_uart_tx_pin_to_safe_state_();
        this->initialized_ = false;
        this->started_ = false;
        this->reset_event_queue_();
    }

    void GDOComponent::remember_rolling_code_(uint32_t num) {
        this->last_known_rolling_code_ = num;
        this->rolling_code_search_value_ = num;
        this->has_last_known_rolling_code_ = true;
        this->has_rolling_code_search_value_ = false;
        this->rolling_code_anchor_retries_remaining_ = ROLLING_CODE_ANCHOR_RETRIES;
    }

    uint32_t GDOComponent::next_rolling_code_search_value(uint32_t fallback, bool *advanced) {
        if (advanced != nullptr) {
            *advanced = false;
        }

        if (!this->has_last_known_rolling_code_) {
            this->last_known_rolling_code_ = fallback;
            this->has_last_known_rolling_code_ = true;
            this->rolling_code_anchor_retries_remaining_ = ROLLING_CODE_ANCHOR_RETRIES;
        }

        if (this->rolling_code_anchor_retries_remaining_ > 0) {
            this->rolling_code_search_value_ = this->last_known_rolling_code_;
            this->has_rolling_code_search_value_ = true;
            --this->rolling_code_anchor_retries_remaining_;
            return this->rolling_code_search_value_;
        }

        const auto base =
            this->has_rolling_code_search_value_ ? this->rolling_code_search_value_ : this->last_known_rolling_code_;
        const auto next = base + 100;
        this->rolling_code_search_value_ = next;
        this->has_rolling_code_search_value_ = true;
        if (advanced != nullptr) {
            *advanced = true;
        }
        return next;
    }

    void GDOComponent::schedule_diagnostic_data_resync() {
        if (!this->started_ || this->diagnostic_retry_pending_) {
            return;
        }

        if (this->diagnostic_retry_count_ == 0) {
            ESP_LOGI(TAG, "Opener status received, retrying incomplete diagnostics on the current connection");
            gdo_status_t status{};
            if (gdo_get_status(&status) == ESP_OK) {
                this->diagnostic_status_ms_ = status.last_status_ms;
            }
            this->arm_diagnostic_status_expiry_();
        }

        const bool fast_retry = this->diagnostic_retry_count_ < FAST_DIAGNOSTIC_RETRIES;
        if (fast_retry) {
            ++this->diagnostic_retry_count_;
        }
        this->diagnostic_retry_pending_ = true;
        this->set_timeout("diagnostic_retry", fast_retry ? DIAGNOSTIC_RETRY_DELAY_MS : DIAGNOSTIC_COOLDOWN_MS,
                          [this]() { this->retry_diagnostic_data_(); });
    }

    void GDOComponent::retry_diagnostic_data_() {
        this->diagnostic_retry_pending_ = false;
        gdo_status_t status{};
        if (!this->started_ || gdo_get_status(&status) != ESP_OK) {
            return;
        }
        this->observe_door_state_(status);
        if (status.synced || status.door == GDO_DOOR_STATE_UNKNOWN) {
            return;
        }

        if (status.protocol == 0) {
            // Failed AUTO sync clears the protocol. Only a decoded V2 STATUS populates the learn state.
            if (this->status_.protocol != GDO_PROTOCOL_SEC_PLUS_V2 && status.learn == GDO_LEARN_STATE_MAX) {
                this->schedule_diagnostic_data_resync();
                return;
            }
            const auto err = gdo_set_protocol(GDO_PROTOCOL_SEC_PLUS_V2);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Could not restore the detected Security+ 2.0 protocol: %s", esp_err_to_name(err));
                this->schedule_diagnostic_data_resync();
                return;
            }
        } else if (status.protocol != GDO_PROTOCOL_SEC_PLUS_V2) {
            return;
        }

        if (status.door == GDO_DOOR_STATE_OPENING || status.door == GDO_DOOR_STATE_CLOSING ||
            status.motor == GDO_MOTOR_STATE_ON) {
            // gdolib flushes its UART event queue when a sync task starts.
            this->diagnostic_retry_pending_ = true;
            this->set_timeout("diagnostic_retry", DIAGNOSTIC_RETRY_DELAY_MS,
                              [this]() { this->retry_diagnostic_data_(); });
            return;
        }

        const auto err = gdo_sync();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Could not start diagnostic retry: %s", esp_err_to_name(err));
            this->schedule_diagnostic_data_resync();
        }
    }

    void GDOComponent::arm_diagnostic_status_expiry_() {
        const auto now = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        const uint32_t age = now - this->diagnostic_status_ms_;
        this->diagnostic_status_expired_ = age >= DIAGNOSTIC_COOLDOWN_MS;
        const uint32_t delay = this->diagnostic_status_expired_ ? DIAGNOSTIC_COOLDOWN_MS
                                                               : DIAGNOSTIC_COOLDOWN_MS - age;
        this->set_timeout("diagnostic_status_expiry", delay, [this]() {
            gdo_status_t status{};
            if (this->started_ && gdo_get_status(&status) == ESP_OK && !status.synced) {
                const bool received_status = status.last_status_ms != this->diagnostic_status_ms_;
                this->diagnostic_status_ms_ = status.last_status_ms;
                // Identical received statuses may not produce a callback; estimates do not update this timestamp.
                this->arm_diagnostic_status_expiry_();
                if (!received_status) this->diagnostic_status_expired_ = true;
                this->set_sync_state(this->has_opener_connection(status));
                if (this->diagnostic_status_expired_) {
                    ESP_LOGW(TAG, "Opener connection unconfirmed. Diagnostic retries wait for a stationary door.");
                }
            }
        });
    }

    void GDOComponent::reset_diagnostic_resync_state() {
        this->cancel_timeout("diagnostic_retry");
        this->cancel_timeout("diagnostic_status_expiry");
        this->diagnostic_retry_pending_ = false;
        this->diagnostic_status_expired_ = false;
        this->diagnostic_retry_count_ = 0;
    }

    void GDOComponent::set_rolling_code(uint32_t num) {
        this->remember_rolling_code_(num);

        if (this->rolling_code_ != nullptr) {
            this->rolling_code_->update_state(num);
        }
    }

    void GDOComponent::set_sync_state(bool synced) {
        this->status_.synced = synced;

        if (this->door_ != nullptr) {
            this->door_->set_sync_state(synced);
        }

        if (this->light_ != nullptr) {
            this->light_->set_sync_state(synced);
        }

        if (this->lock_ != nullptr) {
            this->lock_->set_sync_state(synced);
        }

        if (this->sync_sensor_ != nullptr) {
            this->sync_sensor_->publish(synced);
        }
    }

} // namespace secplus_gdo
} // namespace esphome

// Only ESPHome's wrapper is renamed. This is the linker's panic entry point.
#undef __wrap_esp_panic_handler
extern "C" {
void __esphome_wrap_esp_panic_handler(panic_info_t *info);
void __real_esp_panic_handler(panic_info_t *info);

void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info) {
    // Pull inverted TX low before releasing it. gpio_ll_pulldown_en reads a flash-resident pin table.
    auto *gpio = GPIO_LL_GET_HW(0);
    constexpr auto tx = GDO_UART_TX_PIN;
    REG_SET_BIT(GDO_UART_TX_MUX_REG, FUN_PD);
    gpio_ll_pullup_dis(gpio, tx);
    gpio_ll_output_disable(gpio, tx);
    gpio_ll_set_output_enable_ctrl(gpio, tx, false, false);
    gpio_ll_func_sel(gpio, tx, PIN_FUNC_GPIO);
    gpio_ll_input_enable(gpio, tx);

#ifdef USE_ESP32_CRASH_HANDLER
    __esphome_wrap_esp_panic_handler(info);
#else
    __real_esp_panic_handler(info);
#endif
}
} // extern "C"
