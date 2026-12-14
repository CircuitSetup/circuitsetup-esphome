"""Exercise the component's diagnostic timers with the public gdolib sync contract."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

import esphome

from dry_contact_runtime import method


ROOT = Path(__file__).resolve().parents[1]

STUBS = r"""
#include <atomic>
#include <cassert>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include "esphome/core/lock_free_queue.h"
using namespace esphome;
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
constexpr int ESP_OK = 0, GDO_PROTOCOL_SEC_PLUS_V2 = 2, GDO_PROTOCOL_MAX = 4;
constexpr int GDO_LEARN_STATE_INACTIVE = 0, GDO_LEARN_STATE_MAX = 2;
constexpr int GDO_DOOR_STATE_UNKNOWN = 0, GDO_DOOR_STATE_OPEN = 1, GDO_DOOR_STATE_CLOSED = 2,
              GDO_DOOR_STATE_OPENING = 4, GDO_DOOR_STATE_CLOSING = 5, GDO_MOTOR_STATE_ON = 1;
using gdo_cb_event_t = int;
constexpr int GDO_CB_EVENT_SYNCED = 0, GDO_CB_EVENT_DOOR_POSITION = 1;
// CONSTANTS
struct gdo_status_t {
    int protocol = GDO_PROTOCOL_SEC_PLUS_V2, door = GDO_DOOR_STATE_OPEN, motor = 0;
    int learn = GDO_LEARN_STATE_MAX;
    bool synced = false;
    uint32_t last_status_ms = 0;
    uint32_t client_id = 10504, rolling_code = 100;
    uint16_t open_ms = 14000, close_ms = 17000;
};
// EVENT_TYPES
uint32_t now_ms = 0;
int64_t esp_timer_get_time() { return static_cast<int64_t>(now_ms) * 1000; }
gdo_status_t driver;
unsigned sync_requests = 0, deinitializations = 0, protocol_writes = 0;
int sync_error = ESP_OK, deinit_error = ESP_OK;
unsigned counter_writes = 0;
int gdo_set_rolling_code(uint32_t) { ++counter_writes; return ESP_OK; }
int gdo_get_status(gdo_status_t *out) { *out = driver; return ESP_OK; }
int gdo_deinit() {
    if (deinit_error != ESP_OK) return deinit_error;
    ++deinitializations;
    driver.door = GDO_DOOR_STATE_UNKNOWN;
    return ESP_OK;
}
int gdo_set_protocol(int value) {
    assert(driver.protocol == 0);
    ++protocol_writes;
    driver.protocol = value;
    return ESP_OK;
}
int gdo_sync() {
    assert(!driver.synced && driver.protocol == GDO_PROTOCOL_SEC_PLUS_V2);
    ++sync_requests;
    return sync_error;
}
class GDOComponent {
 public:
    // EVENT_MEMBERS
    bool diagnostic_retry_pending_ = false, diagnostic_status_expired_ = false;
    bool initialized_ = true, started_ = true;
    uint8_t diagnostic_retry_count_ = 0;
    gdo_status_t status_;
    uint32_t diagnostic_status_ms_ = 0;
    struct Timer { uint32_t delay; std::function<void()> fn; };
    std::map<std::string, Timer> timers;
    GDOComponent() {
        for (auto &slot : event_slots_) free_events_.push(&slot);
    }
    // CONNECTION_CHECK
    void set_client_id(uint32_t) {}
    void set_rolling_code(uint32_t) {}
    void set_protocol_state(int) {}
    uint32_t next_rolling_code_search_value(uint32_t value, bool *) { return value; }
    bool is_sync_state() const { return status_.synced; }
    void set_sync_state(bool value) { status_.synced = value; }
    void handle_gdo_event_(const gdo_status_t &, gdo_cb_event_t);
    void observe_door_state_(const gdo_status_t &);
    void on_shutdown();
    void reset_event_queue_();
    void schedule_diagnostic_data_resync();
    void retry_diagnostic_data_();
    void arm_diagnostic_status_expiry_();
    void reset_diagnostic_resync_state();
    void set_timeout(const char *name, uint32_t ms, std::function<void()> fn) { timers[name] = {ms, fn}; }
    void cancel_timeout(const char *name) { timers.erase(name); }
    void fire(const char *name) {
        auto timer = timers.at(name);
        now_ms += timer.delay;
        auto fn = timer.fn;
        timers.erase(name);
        fn();
    }
    void release_uart_tx_pin_to_safe_state_() {}
};
void process_gdo_event(const gdo_status_t *, gdo_cb_event_t, GDOComponent *) {}
"""

CASES = r"""
int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string scenario = argv[1];
    GDOComponent component;
    if (scenario == "stale_first_sync") {
        now_ms = 65000;
        process_sync(&driver, GDO_CB_EVENT_SYNCED, &component);
        assert(!component.is_sync_state());
        assert(component.timers.count("diagnostic_retry"));
        return 0;
    }
    if (scenario == "v1_no_counter" || scenario == "smart_panel_no_counter") {
        driver.protocol = scenario == "v1_no_counter" ? 1 : 3;
        driver.door = GDO_DOOR_STATE_UNKNOWN;
        process_sync(&driver, GDO_CB_EVENT_SYNCED, &component);
        assert(counter_writes == 0 && sync_requests == 0);
        return 0;
    }
    if (scenario == "shutdown" || scenario == "deinit_error") {
        // A stopped producer may have been interrupted between acquiring and queueing a slot.
        assert(component.free_events_.pop() != nullptr);
        component.event_queue_.push(component.free_events_.pop());
        component.refresh_needed_.store(true);
        component.sync_event_dropped_.store(true);
        component.motor_on_event_dropped_.store(true);
        if (scenario == "deinit_error") deinit_error = 1;
        component.schedule_diagnostic_data_resync();
        component.on_shutdown();
        assert(component.timers.empty());
        if (deinit_error) {
            assert(!component.event_queue_.empty() && component.free_events_.size() == 29);
            assert(component.refresh_needed_.load());
        } else {
            assert(component.event_queue_.empty() && component.free_events_.size() == 31);
            assert(!component.refresh_needed_.load() && !component.sync_event_dropped_.load());
            assert(!component.motor_on_event_dropped_.load() && !component.started_);
        }
        return 0;
    }
    if (scenario == "auto_missed_callback" || scenario == "auto_wait") {
        component.status_.protocol = driver.protocol = 0;
        if (scenario == "auto_missed_callback") driver.learn = GDO_LEARN_STATE_INACTIVE;
        component.schedule_diagnostic_data_resync();
        if (scenario == "auto_wait") {
            component.fire("diagnostic_retry");
            assert(sync_requests == 0 && protocol_writes == 0);
            component.fire("diagnostic_status_expiry");
            assert(!component.has_opener_connection(driver));
            driver.learn = GDO_LEARN_STATE_INACTIVE;
        }
        component.fire("diagnostic_retry");
        assert(sync_requests == 1 && protocol_writes == 1);
    } else if (scenario == "auto_v2" || scenario == "auto_v1" || scenario == "auto_unknown") {
        driver.protocol = scenario == "auto_v2" ? 2 : (scenario == "auto_v1" ? 1 : 0);
        component.status_.protocol = 0;
        component.handle_gdo_event_(driver, 0);
        driver.protocol = 0;  // gdolib clears the protocol on a failed automatic sync.
        component.handle_gdo_event_(driver, 0);
        component.schedule_diagnostic_data_resync();
        if (component.timers.count("diagnostic_retry")) component.fire("diagnostic_retry");
        assert(protocol_writes == (scenario == "auto_v2" ? 1u : 0u));
        assert(sync_requests == protocol_writes);
    } else if (scenario == "opening" || scenario == "closing" || scenario == "motor") {
        if (scenario == "opening") driver.door = GDO_DOOR_STATE_OPENING;
        if (scenario == "closing") driver.door = GDO_DOOR_STATE_CLOSING;
        if (scenario == "motor") driver.motor = GDO_MOTOR_STATE_ON;
        component.schedule_diagnostic_data_resync();
        component.fire("diagnostic_retry");
        assert(sync_requests == 0 && component.timers.count("diagnostic_retry"));
        driver.door = GDO_DOOR_STATE_OPEN;
        driver.motor = 0;
        component.fire("diagnostic_retry");
        assert(sync_requests == 1);
    } else if (scenario == "protocol_unavailable") {
        driver.protocol = 0;
        assert(!component.has_opener_connection(driver));
    } else if (scenario == "fresh_stationary") {
        component.schedule_diagnostic_data_resync();
        driver.last_status_ms = 40000; // No callback for an identical received status.
        component.fire("diagnostic_status_expiry");
        assert(component.has_opener_connection(driver));
        assert(component.timers.at("diagnostic_status_expiry").delay == 40000);
        component.fire("diagnostic_status_expiry");
        assert(!component.has_opener_connection(driver));
        now_ms = driver.last_status_ms = 140000;
        component.handle_gdo_event_(driver, GDO_CB_EVENT_DOOR_POSITION);
        assert(component.has_opener_connection(driver));
    } else if (scenario == "retry_fresh_recovery") {
        component.schedule_diagnostic_data_resync();
        component.fire("diagnostic_status_expiry");
        assert(!component.has_opener_connection(driver));
        now_ms = driver.last_status_ms = 61000;
        component.fire("diagnostic_retry");
        assert(component.has_opener_connection(driver));
    } else if (scenario == "stale_callback") {
        component.schedule_diagnostic_data_resync();
        component.fire("diagnostic_status_expiry");
        now_ms = 130000;
        driver.last_status_ms = 65000;
        component.handle_gdo_event_(driver, GDO_CB_EVENT_DOOR_POSITION);
        assert(!component.has_opener_connection(driver));
    } else if (scenario == "wrap_expiry") {
        now_ms = driver.last_status_ms = UINT32_MAX - 1000;
        component.diagnostic_status_ms_ = driver.last_status_ms;
        component.schedule_diagnostic_data_resync();
        assert(component.timers.at("diagnostic_status_expiry").delay == 60000);
        component.fire("diagnostic_status_expiry");
        assert(!component.has_opener_connection(driver));
    } else if (scenario == "expiry") {
        component.schedule_diagnostic_data_resync();
        assert(component.has_opener_connection(driver));
        component.fire("diagnostic_status_expiry");
        assert(!component.has_opener_connection(driver));
        component.handle_gdo_event_(driver, GDO_CB_EVENT_DOOR_POSITION);
        assert(!component.has_opener_connection(driver));  // Same state on a timed position estimate.
        driver.door = GDO_DOOR_STATE_CLOSED;
        driver.last_status_ms = now_ms;
        component.handle_gdo_event_(driver, GDO_CB_EVENT_DOOR_POSITION);
        assert(component.has_opener_connection(driver) && component.is_sync_state());
        assert(component.timers.count("diagnostic_status_expiry"));
    } else if (scenario == "retries" || scenario == "start_error") {
        // An API error has no completion callback to schedule the next retry.
        if (scenario == "start_error") sync_error = 1;
        for (unsigned i = 0; i < 5; ++i) {
            if (i == 0 || sync_error == ESP_OK) component.schedule_diagnostic_data_resync();
            assert(component.timers.at("diagnostic_retry").delay == (i < 3 ? 1000u : 60000u));
            component.fire("diagnostic_retry");
        }
        assert(sync_requests == 5 && protocol_writes == 0);
        driver.synced = true;
        component.reset_diagnostic_resync_state();
        assert(component.timers.empty() && component.has_opener_connection(driver));
    } else if (scenario == "completed") {
        component.schedule_diagnostic_data_resync();
        driver.synced = true; // Completion raced the pending retry.
        component.fire("diagnostic_retry");
        component.fire("diagnostic_status_expiry");
        assert(sync_requests == 0 && !component.diagnostic_status_expired_);
    } else {
        component.schedule_diagnostic_data_resync();
        component.schedule_diagnostic_data_resync();
        component.fire("diagnostic_retry");
        assert(sync_requests == 1 && protocol_writes == 0);
    }
    assert(deinitializations == 0 && driver.door != GDO_DOOR_STATE_UNKNOWN);
    assert(driver.client_id == 10504 && driver.rolling_code == 100);
    assert(driver.open_ms == 14000 && driver.close_ms == 17000);
}
"""


@unittest.skipUnless(shutil.which("g++"), "g++ is required for the C++ host checks")
class DiagnosticRetryTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temp.cleanup)
        source = (ROOT / "components/secplus_gdo/secplus_gdo.cpp").read_text(encoding="utf-8")
        header = (ROOT / "components/secplus_gdo/secplus_gdo.h").read_text(encoding="utf-8")
        constants = source[source.index("    constexpr uint8_t FAST_DIAGNOSTIC"):source.index("    static void process_gdo_event")]
        declarations = header[header.index("    struct GDOEvent"):header.index("    class GDOComponent")]
        members = header[header.index("        GDOEvent event_slots_"):header.index("        gdo_status_t      status_")]
        stubs = STUBS.replace("// CONSTANTS", constants).replace("// EVENT_TYPES", declarations)
        stubs = stubs.replace("// EVENT_MEMBERS", members)
        stubs = stubs.replace("// CONNECTION_CHECK", method(header, "bool has_opener_connection("))
        start = source.index("    void GDOComponent::schedule_diagnostic_data_resync()")
        end = source.index("    void GDOComponent::set_rolling_code(", start)
        methods = source[start:end]
        for name in ("handle_gdo_event_", "observe_door_state_", "on_shutdown", "reset_event_queue_"):
            methods += method(source, f"GDOComponent::{name}(")
        harness = Path(cls.temp.name) / "retry.cpp"
        sync_case = source[source.index("        case GDO_CB_EVENT_SYNCED:"):source.index("        case GDO_CB_EVENT_LIGHT:")]
        sync_process = "void process_sync(const gdo_status_t *status, int event, GDOComponent *gdo) { switch (event) {" + sync_case + "}}\n"
        harness.write_text(stubs + methods + sync_process + CASES, encoding="utf-8")
        cls.executable = Path(cls.temp.name) / "retry"
        subprocess.run(["g++", "-std=c++17", "-I", str(Path(esphome.__file__).parent.parent),
                        str(harness), "-o", str(cls.executable)], check=True)

    def test_diagnostic_recovery(self):
        for scenario in ("v1_no_counter", "smart_panel_no_counter", "partial", "auto_v2", "auto_v1", "auto_unknown", "auto_missed_callback", "auto_wait",
                         "opening", "closing", "motor", "stale_first_sync",
                         "expiry", "protocol_unavailable", "fresh_stationary", "retry_fresh_recovery", "stale_callback", "wrap_expiry", "retries", "start_error", "completed", "shutdown", "deinit_error"):
            with self.subTest(scenario=scenario):
                subprocess.run([str(self.executable), scenario], check=True)


if __name__ == "__main__":
    unittest.main()
