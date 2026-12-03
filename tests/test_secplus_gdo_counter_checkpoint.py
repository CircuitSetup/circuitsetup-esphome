"""Exercise healthy counter persistence and reboot through the real number preference methods."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from dry_contact_runtime import method


ROOT = Path(__file__).resolve().parents[1]

HOST = r"""
#include <cassert>
#include <cstdint>
#include <functional>
#include <optional>

#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)

constexpr int ESP_OK = 0, GDO_PROTOCOL_SEC_PLUS_V2 = 2;
struct gdo_status_t {
    bool synced = false;
    int protocol = GDO_PROTOCOL_SEC_PLUS_V2;
    uint32_t rolling_code = 0;
} driver;
int status_error = ESP_OK, reads = 0, driver_writes = 0, saves = 0;
int gdo_get_status(gdo_status_t *out) {
    ++reads;
    *out = driver;
    return status_error;
}
int gdo_deinit() { driver = {}; return ESP_OK; }

std::optional<double> stored;
struct Preference {
    template<class T> bool load(T *value) {
        if (!stored) return false;
        *value = *stored;
        return true;
    }
    bool save(const double *value) { ++saves; stored = *value; return true; }
};
struct NumberBase {
    virtual void setup() {}
    float state = 0;
    void publish_state(float) {}
    template<class T> Preference make_entity_preference() { return {}; }
};
struct Number : NumberBase {
    Preference pref_;
    bool has_state_ = false;
    double value_ = 0;
    std::function<int(double)> f_control = [](double value) {
        ++driver_writes;
        driver.rolling_code = value;
        return ESP_OK;
    };
    // NUMBER_METHODS
};
struct GDOComponent {
    gdo_status_t status_;
    bool initialized_ = false, started_ = false;
    Number number;
    std::function<void()> tick;
    void setup();
    void on_shutdown();
    void reset_event_queue_() {}
    void reset_diagnostic_resync_state() {}
    int init_driver_() { initialized_ = true; return ESP_OK; }
    void release_uart_tx_pin_to_safe_state_() {}
    void mark_failed() { assert(false); }
    void remember_rolling_code_(uint32_t) {}
    void sync_toggle_only_() {}
    void start_if_ready_() {}
    void defer(std::function<void()>) {}
    void set_timeout(const char *, uint32_t, std::function<void()>) {}
    void set_interval(const char *, uint32_t delay, std::function<void()> fn) {
        assert(delay == 300000);
        tick = fn;
    }
    void set_rolling_code(uint32_t value) { number.update_state(value); }
};
"""

CASE = r"""
int main() {
    GDOComponent gdo;
    gdo.number.setup();
    gdo.setup();
    assert(gdo.tick);
    const int initial_reads = reads;
    gdo.tick();
    assert(reads == initial_reads);
    gdo.started_ = true;
    gdo.initialized_ = false;
    gdo.tick();
    assert(reads == initial_reads);
    gdo.initialized_ = true;
    driver.rolling_code = 100;
    gdo.tick();
    driver.synced = true;
    driver.protocol = 1;
    gdo.tick();
    driver.protocol = GDO_PROTOCOL_SEC_PLUS_V2;
    status_error = 1;
    gdo.tick();
    assert(saves == 0);

    status_error = ESP_OK;
    gdo.tick();
    gdo.tick();
    assert(saves == 1 && stored == 100 && driver_writes == 0);
    driver.rolling_code = 105;
    gdo.tick();
    assert(saves == 2 && stored == 105 && driver_writes == 0);
    gdo.on_shutdown();
    Number restored;
    restored.setup();
    assert(driver.rolling_code == 105 && driver_writes == 1);

    // Re-sync writes new preferences just before the normal restart.
    GDOComponent next;
    next.setup();
    next.started_ = true;
    driver.synced = true;
    next.number.update_state(0);
    next.on_shutdown();
    Number reset;
    reset.setup();
    assert(stored == 0 && driver.rolling_code == 0 && driver_writes == 2);
}
"""


@unittest.skipUnless(shutil.which("g++"), "g++ is required for the C++ host checks")
class CounterCheckpointTests(unittest.TestCase):
    def test_healthy_counter_checkpoint_and_restore(self):
        folder = ROOT / "components/secplus_gdo"
        component = (folder / "secplus_gdo.cpp").read_text(encoding="utf-8")
        number = (folder / "number/gdo_number.h").read_text(encoding="utf-8")
        methods = "".join(method(number, name) for name in (
            "void setup()", "void update_state(double", "void apply_value_(double",
        ))
        source = HOST.replace("// NUMBER_METHODS", methods)
        source += method(component, "void GDOComponent::setup()")
        source += method(component, "void GDOComponent::on_shutdown()")
        with tempfile.TemporaryDirectory() as directory:
            cpp = Path(directory) / "checkpoint.cpp"
            executable = Path(directory) / "checkpoint"
            cpp.write_text(source + CASE, encoding="utf-8")
            subprocess.run(["g++", "-std=c++17", str(cpp), "-o", str(executable)], check=True)
            subprocess.run([str(executable)], check=True)


if __name__ == "__main__":
    unittest.main()
