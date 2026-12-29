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

#include "gdo_door.h"

#include <functional>
#include <utility>

#include "../secplus_gdo.h"
#include "esphome/core/log.h"
#include "inttypes.h"

namespace esphome {
namespace secplus_gdo {

// If CLOSING is lost, a real close looks refused until CLOSED arrives. Allow for
// opener startup and a missing or outdated travel time (konnected-esphome #166).
static constexpr uint32_t CLOSE_WATCHDOG_MIN_MS = 15000;
static constexpr uint32_t CLOSE_WATCHDOG_MARGIN_MS = 5000;

static uint32_t close_watchdog_ms() {
    gdo_status_t status;
    if (gdo_get_status(&status) != ESP_OK) return CLOSE_WATCHDOG_MIN_MS;
    const uint32_t ms = status.close_ms + CLOSE_WATCHDOG_MARGIN_MS;
    return ms > CLOSE_WATCHDOG_MIN_MS ? ms : CLOSE_WATCHDOG_MIN_MS;
}

void GDODoor::set_state(gdo_door_state_t state, float position) {
    // A driver snapshot during reconnection can still contain the old position.
    if (state == GDO_DOOR_STATE_UNKNOWN) {
        this->position_known_ = false;
        this->cancel_pre_close_warning();
        return;
    }
    const bool terminal = state == GDO_DOOR_STATE_STOPPED || state == GDO_DOOR_STATE_OPEN ||
                          state == GDO_DOOR_STATE_CLOSED;
    if (terminal && this->toggle_sequence_ &&
        !(state == GDO_DOOR_STATE_STOPPED && this->sequence_stop_sent_)) {
        this->cancel_movement_timeouts_();
    }
    this->position_known_ = state == GDO_DOOR_STATE_OPEN || state == GDO_DOOR_STATE_CLOSED ||
                            (position >= 0.0f && position <= 1.0f);
    if (!this->position_known_) position = this->state_ == GDO_DOOR_STATE_UNKNOWN ? 0.5f : this->position;
    if (this->active_target_ && (state == GDO_DOOR_STATE_OPENING || state == GDO_DOOR_STATE_CLOSING)) {
        const bool opening = *this->active_target_ > this->position;
        if (!this->toggle_sequence_ && opening != (state == GDO_DOOR_STATE_OPENING)) this->active_target_.reset();
        this->cancel_timeout("target_feedback");
    }
    if (this->pre_close_active_) {
        // External motion or a completed close supersedes the delayed command.
        if (state == GDO_DOOR_STATE_CLOSING || state == GDO_DOOR_STATE_OPENING ||
            state == GDO_DOOR_STATE_CLOSED) {
            this->cancel_timeout("pre_close");
            this->pre_close_active_ = false;
            if (this->pre_close_end_trigger) {
                this->pre_close_end_trigger->trigger();
            }
            this->clear_pre_close_state_();
        } else {
            // Keep the warning visible, but cancellation must restore the latest real state.
            if (state == GDO_DOOR_STATE_OPEN || state == GDO_DOOR_STATE_STOPPED) {
                this->state_ = this->pre_close_restore_state_ = state;
                this->pre_close_restore_position_ = state == GDO_DOOR_STATE_OPEN ? COVER_OPEN : position;
                this->pre_close_restore_operation_ = COVER_OPERATION_IDLE;
            }
            return;
        }
    }

    ESP_LOGI(TAG, "Door state: %s, position: %.0f%%", gdo_door_state_to_string(state), position * 100.0f);
#ifdef USE_MQTT
    const float previous_position = this->position;
    const auto previous_operation = this->current_operation;
#endif

    switch (state) {
    case GDO_DOOR_STATE_OPEN:
        this->position = COVER_OPEN;
        this->current_operation = COVER_OPERATION_IDLE;
        break;
    case GDO_DOOR_STATE_CLOSED:
        this->position = COVER_CLOSED;
        this->current_operation = COVER_OPERATION_IDLE;
        break;
    case GDO_DOOR_STATE_OPENING:
        this->current_operation = COVER_OPERATION_OPENING;
        this->last_motion_ = COVER_OPERATION_OPENING;
        this->position = position;
        break;
    case GDO_DOOR_STATE_CLOSING:
        this->current_operation = COVER_OPERATION_CLOSING;
        this->last_motion_ = COVER_OPERATION_CLOSING;
        this->position = position;
        break;
    case GDO_DOOR_STATE_STOPPED: // falls through
    case GDO_DOOR_STATE_MAX: // falls through
    default:
        this->current_operation = COVER_OPERATION_IDLE;
        this->position = position;
        break;
    }

#ifdef USE_MQTT // if MQTT component is enabled, do not publish the same state more than once
    if (this->state_ == state && this->current_operation == previous_operation &&
        this->position == previous_position) {
        return;
    }
#endif

    this->state_ = state;
    if (terminal && !this->toggle_sequence_) this->active_target_.reset();
    if (terminal && state != GDO_DOOR_STATE_STOPPED) this->pending_target_.reset();
    if (state == GDO_DOOR_STATE_STOPPED && this->pending_target_) {
        auto call = *this->pending_target_;
        this->pending_target_.reset();
        this->control(call);
        return;
    }
    this->publish_state(false);
}

bool GDODoor::send_command_(const char *action, std::function<esp_err_t()> &&command, bool motion_start) {
    if (!this->synced_) {
        return false;
    }
    const auto err = command();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", action, esp_err_to_name(err));
        return false;
    }
    if (motion_start && this->parent_) this->parent_->notify_cover_command();
    return true;
}

void GDODoor::remember_pre_close_state_() {
    this->pre_close_restore_state_ = this->state_;
    this->pre_close_restore_position_ = this->position;
    this->pre_close_restore_operation_ = this->current_operation;
    this->has_pre_close_restore_ = true;
}

void GDODoor::restore_pre_close_state_() {
    if (!this->has_pre_close_restore_) {
        return;
    }

    this->state_ = this->pre_close_restore_state_;
    this->position = this->pre_close_restore_position_;
    this->current_operation = this->pre_close_restore_operation_;
    this->publish_state(false);
    this->clear_pre_close_state_();
}

void GDODoor::clear_pre_close_state_() {
    this->has_pre_close_restore_ = false;
}

bool GDODoor::do_action_after_warning(cover::CoverCall call) {
    if (this->pre_close_active_) {
        return false;
    }

    this->pre_close_active_ = true;
    if (call.get_position().has_value()) this->active_target_ = *call.get_position();
    const auto generation = this->command_generation_;
    this->remember_pre_close_state_();
    this->cancel_timeout("close_watchdog");
    // The UI can show Closing without replacing the opener's last state/direction.
    this->current_operation = COVER_OPERATION_CLOSING;
    this->publish_state(false);

    if (!this->pre_close_active_ || generation != this->command_generation_) return false;
    ESP_LOGD(TAG, "WARNING for %" PRIu32 "ms", this->pre_close_duration_);
    if (this->pre_close_start_trigger) {
        this->pre_close_start_trigger->trigger();
    }

    if (!this->pre_close_active_ || generation != this->command_generation_) return false;
    this->set_timeout("pre_close", this->pre_close_duration_, [this, generation, call = std::move(call)]() mutable {
        if (!this->pre_close_active_ || generation != this->command_generation_) return;
        this->pre_close_active_ = false;
        if (this->pre_close_end_trigger) {
            this->pre_close_end_trigger->trigger();
        }
        if (generation != this->command_generation_) return;
        // Keep duplicate Close requests from sending Stop while we wait for feedback.
        const uint32_t watchdog_ms = close_watchdog_ms();
        if (!this->do_action(call, watchdog_ms)) {
            this->active_target_.reset();
            this->restore_pre_close_state_();
        } else {
            this->clear_pre_close_state_();
            this->set_timeout("close_watchdog", watchdog_ms, [this]() { this->check_close_started(); });
        }
    });

    return true;
}

// The CLOSING state set before the pre-close warning is optimistic. If the opener refuses
// the close, its door state never changes and gdolib sends no door event to restore it.
void GDODoor::check_close_started() {
    if (this->current_operation != COVER_OPERATION_CLOSING) {
        return; // a real door event already moved us off the optimistic state
    }

    gdo_status_t status;
    if (gdo_get_status(&status) != ESP_OK || status.door == GDO_DOOR_STATE_CLOSING ||
        status.door == GDO_DOOR_STATE_UNKNOWN || status.door >= GDO_DOOR_STATE_MAX ||
        status.motor == GDO_MOTOR_STATE_ON) {
        return;
    }

    float position = status.door_position < 0 ? -1.0f : (float)(10000 - status.door_position) / 10000.0f;
    ESP_LOGW(TAG, "Opener did not start closing; restoring door state %s", gdo_door_state_to_string(status.door));
    this->set_state(status.door, position);
}

bool GDODoor::do_action(const cover::CoverCall &call, uint32_t feedback_ms) {
    if (call.get_position().has_value()) {
        this->set_timeout("target_feedback", feedback_ms, [this]() { this->active_target_.reset(); });
    }
    if (call.get_toggle()) {
        ESP_LOGD(TAG, "Sending TOGGLE action");
        return this->send_command_("door toggle", []() { return gdo_door_toggle(); },
            this->state_ != GDO_DOOR_STATE_OPENING && this->state_ != GDO_DOOR_STATE_CLOSING);
    }

    if (!call.get_position().has_value()) {
        return false;
    }

    auto pos = *call.get_position();
    if (pos == COVER_OPEN) {
        if (this->toggle_only_) {
            ESP_LOGD(TAG, "Sending TOGGLE action");
            if (!this->send_command_("door toggle", []() { return gdo_door_toggle(); })) {
                return false;
            }
            if (this->state_ == GDO_DOOR_STATE_STOPPED && this->last_motion_ == COVER_OPERATION_OPENING) {
                // If the door was stopped while opening, then we need to toggle to stop, then toggle again to open,
                this->toggle_sequence_ = true;
                this->sequence_stop_sent_ = false;
                this->set_timeout("stop_door", 1000, [this]() {
                    if (!this->toggle_sequence_ || !this->synced_) return;
                    this->sequence_stop_sent_ = true;
                    const auto err = gdo_door_stop();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "door stop failed: %s", esp_err_to_name(err));
                        this->active_target_.reset();
                        this->cancel_movement_timeouts_();
                    }
                });
                this->set_timeout("open_door", 2000, [this]() {
                    if (!this->toggle_sequence_ || !this->synced_ || !this->sequence_stop_sent_ ||
                        this->state_ != GDO_DOOR_STATE_STOPPED) return;
                    this->toggle_sequence_ = false;
                    const auto err = gdo_door_toggle();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "door reopen toggle failed: %s", esp_err_to_name(err));
                    }
                });
            }
            return true;
        }

        ESP_LOGD(TAG, "Sending OPEN action");
        return this->send_command_("door open", []() { return gdo_door_open(); });
    }

    if (pos == COVER_CLOSED) {
        if (this->toggle_only_) {
            ESP_LOGD(TAG, "Sending TOGGLE action");
            if (!this->send_command_("door toggle", []() { return gdo_door_toggle(); })) {
                return false;
            }
            if (this->state_ == GDO_DOOR_STATE_STOPPED && this->last_motion_ == COVER_OPERATION_CLOSING) {
                // If the door was stopped while closing, then we need to toggle to stop, then toggle again to close,
                this->toggle_sequence_ = true;
                this->sequence_stop_sent_ = false;
                this->set_timeout("stop_door", 1000, [this]() {
                    if (!this->toggle_sequence_ || !this->synced_) return;
                    this->sequence_stop_sent_ = true;
                    const auto err = gdo_door_stop();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "door stop failed: %s", esp_err_to_name(err));
                        this->active_target_.reset();
                        this->cancel_movement_timeouts_();
                    }
                });
                this->set_timeout("close_door", 2000, [this]() {
                    if (!this->toggle_sequence_ || !this->synced_ || !this->sequence_stop_sent_ ||
                        this->state_ != GDO_DOOR_STATE_STOPPED) return;
                    this->toggle_sequence_ = false;
                    const auto err = gdo_door_toggle();
                    if (err != ESP_OK) {
                        ESP_LOGE(TAG, "door reclose toggle failed: %s", esp_err_to_name(err));
                    }
                });
            }
            return true;
        }

        ESP_LOGD(TAG, "Sending CLOSE action");
        return this->send_command_("door close", []() { return gdo_door_close(); });
    }

    ESP_LOGD(TAG, "Moving garage door to position %f", pos);
    return this->send_command_("door move_to_target", [pos]() {
        return gdo_door_move_to_target(static_cast<uint32_t>(10000 - (pos * 10000)));
    });
}

void GDODoor::control(const cover::CoverCall &call) {
    if (!call.get_stop() && !call.get_toggle() && call.get_position().has_value()) {
        const auto pos = *call.get_position();
        if ((this->pending_target_ && this->pending_target_->get_position() == call.get_position()) ||
            (this->active_target_ && *this->active_target_ == pos)) return;
    }
    ++this->command_generation_;
    this->active_target_.reset();
    this->cancel_timeout("target_feedback");
    this->pending_target_.reset();
    this->cancel_movement_timeouts_();
    if (call.get_stop()) {
        this->cancel_pre_close_warning();
        gdo_status_t status;
        const bool can_stop = this->synced_ ||
            (gdo_get_status(&status) == ESP_OK && status.protocol == GDO_PROTOCOL_SEC_PLUS_V2);
        if (!can_stop) {
            this->publish_state(false);
            return;
        }
        const auto err = gdo_door_stop();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "door stop failed: %s", esp_err_to_name(err));
            this->publish_state(false);
        }
        return;
    }
    if (!this->synced_) {
        ESP_LOGW(TAG, "Ignoring cover command while opener is not synced");
        return;
    }

    if (call.get_toggle()) {
        ESP_LOGD(TAG, "Toggle command received");
        if (this->pre_close_active_) {
            this->cancel_pre_close_warning();
        } else if (this->current_operation == COVER_OPERATION_OPENING ||
                   this->current_operation == COVER_OPERATION_CLOSING) {
            if (!this->do_action(call)) {
                this->publish_state(false);
            }
        } else if (this->position != COVER_CLOSED) {
            if (!this->do_action_after_warning(call)) {
                this->publish_state(false);
            }
        } else if (!this->do_action(call)) {
            this->publish_state(false);
        }
        return;
    }

    if (!call.get_position().has_value()) {
        return;
    }

    auto pos = *call.get_position();
    if (this->pre_close_active_) {
        this->cancel_pre_close_warning();
    }

    if (this->position_known_ && this->current_operation == COVER_OPERATION_IDLE && this->position == pos &&
        ((pos != COVER_OPEN && pos != COVER_CLOSED) ||
         (pos == COVER_OPEN && this->state_ == GDO_DOOR_STATE_OPEN) ||
         (pos == COVER_CLOSED && this->state_ == GDO_DOOR_STATE_CLOSED))) {
        if (pos == COVER_OPEN) {
            ESP_LOGD(TAG, "Door is already open");
        } else if (pos == COVER_CLOSED) {
            ESP_LOGD(TAG, "Door is already closed");
        } else {
            ESP_LOGD(TAG, "Door is already at %.0f%%", pos * 100.0f);
        }
        this->publish_state(false);
        return;
    }

    if (this->current_operation == COVER_OPERATION_OPENING ||
        this->current_operation == COVER_OPERATION_CLOSING) {
        ESP_LOGD(TAG, "Door is in motion - Sending STOP action");
        if (!this->send_command_("door stop", []() { return gdo_door_stop(); }, false)) {
            this->publish_state(false);
            return;
        }
        this->pending_target_ = call;
        this->set_timeout("retarget", 10000, [this]() { this->pending_target_.reset(); });
        return;
    }

    bool action_started = false;
    if (pos == COVER_OPEN) {
        ESP_LOGD(TAG, "Open command received");
        action_started = this->do_action(call);
    } else if (pos == COVER_CLOSED) {
        ESP_LOGD(TAG, "Close command received");
        action_started = this->do_action_after_warning(call);
    } else {
        ESP_LOGD(TAG, "Move to position %f command received", pos);
        if (pos < this->position) {
            ESP_LOGV(TAG, "Current position: %f; Intended position: %f; Door will move down after warning", this->position, pos);
            action_started = this->do_action_after_warning(call);
        } else {
            ESP_LOGV(TAG, "Current position: %f; Intended position: %f; Door will move up immediately", this->position, pos);
            action_started = this->do_action(call);
        }
    }

    if (action_started) this->active_target_ = pos;
    if (!action_started) {
        this->publish_state(false);
    }
}

void GDODoor::cancel_movement_timeouts_() {
    this->toggle_sequence_ = false;
    this->sequence_stop_sent_ = false;
    this->cancel_timeout("retarget");
    this->cancel_timeout("stop_door");
    this->cancel_timeout("open_door");
    this->cancel_timeout("close_door");
}

void GDODoor::cancel_pre_close_warning() {
    ++this->command_generation_;
    this->pending_target_.reset();
    this->active_target_.reset();
    this->cancel_timeout("target_feedback");
    this->cancel_movement_timeouts_();
    if (!this->pre_close_active_) {
        return;
    }

    ESP_LOGD(TAG, "Canceling pending pre-close warning");
    this->cancel_timeout("pre_close");
    this->pre_close_active_ = false;
    if (this->pre_close_end_trigger) {
        this->pre_close_end_trigger->trigger();
    }
    this->restore_pre_close_state_();
}

} // namespace secplus_gdo
} // namespace esphome
