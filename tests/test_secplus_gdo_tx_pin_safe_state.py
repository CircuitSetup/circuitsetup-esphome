from pathlib import Path
import shutil
import subprocess

import pytest

from dry_contact_runtime import method


SECPLUS_CPP = Path("components/secplus_gdo/secplus_gdo.cpp")
SECPLUS_HEADER = Path("components/secplus_gdo/secplus_gdo.h")


@pytest.mark.skipif(not shutil.which("g++"), reason="g++ is required for the host GPIO test")
@pytest.mark.parametrize("crash_handler", [True, False], ids=["esphome", "legacy"])
def test_panic_releases_configured_tx_before_forwarding(tmp_path, crash_handler):
    from esphome.__main__ import generate_cpp_contents
    from esphome.config import read_config
    from esphome.core import CORE

    config = tmp_path / "panic.yaml"
    config.write_text(f"""esphome:
  name: gdo-panic
esp32:
  board: esp32-s3-devkitc-1
  framework:
    type: esp-idf
external_components:
  - source:
      type: local
      path: {SECPLUS_CPP.resolve().parents[1].as_posix()}
    components: [secplus_gdo]
secplus_gdo:
  input_gdo_pin: GPIO2
  output_gdo_pin: GPIO17
""", encoding="utf-8")
    CORE.reset()
    CORE.config_path = config
    CORE.config = read_config({})
    generate_cpp_contents(CORE.config)
    flags = [flag for flag in CORE.build_flags if "esp_panic_handler" in flag]
    flags += [d.as_build_flag for d in CORE.defines if d.name.startswith("GDO_UART_TX_")]
    if crash_handler:
        flags.append("-DUSE_ESP32_CRASH_HANDLER")

    # Keep the caller separate so the linker actually redirects the panic.
    (tmp_path / "caller.cpp").write_text(r"""
#include <cassert>
extern "C" void esp_panic_handler(void *);
extern int captures, panics, info;
int main() {
    esp_panic_handler(&info);
    assert(panics == 1);
#ifdef USE_ESP32_CRASH_HANDLER
    assert(captures == 1);
#else
    assert(captures == 0);
#endif
}
""", encoding="utf-8")
    wrapper = SECPLUS_CPP.read_text(encoding="utf-8").rsplit("} // namespace esphome", 1)[1]
    (tmp_path / "panic.cpp").write_text(r"""
#include <cassert>
#define IRAM_ATTR
using panic_info_t = void;
int captures, panics, info;
constexpr int PIN_FUNC_GPIO = 1, IO_MUX_GPIO17_REG = 17, FUN_PD = 1 << 7;
struct Pin { bool up = true, down = false, output = true, peripheral = true, input = false, gpio = false; };
Pin pins[49];
#define GPIO_LL_GET_HW(n) pins
void REG_SET_BIT(int reg, int bit) { pins[reg].down = bit == FUN_PD; }
void gpio_ll_pullup_dis(Pin *p, int n) { p[n].up = false; }
void gpio_ll_output_disable(Pin *p, int n) { assert(p[n].down && !p[n].up); p[n].output = false; }
void gpio_ll_set_output_enable_ctrl(Pin *p, int n, bool peripheral, bool invert) {
    p[n].peripheral = peripheral || invert;
}
void gpio_ll_func_sel(Pin *p, int n, int func) { p[n].gpio = func == PIN_FUNC_GPIO; }
void gpio_ll_input_enable(Pin *p, int n) { p[n].input = true; }
void check_tx(void *arg) {
    const auto &tx = pins[17];
    assert(arg == &info && tx.gpio && tx.input && !tx.output && !tx.peripheral && !tx.up && tx.down);
    assert(pins[1].output && !pins[1].gpio);
}
extern "C" void esp_panic_handler(void *arg) { check_tx(arg); ++panics; }
#ifdef USE_ESP32_CRASH_HANDLER
extern "C" void __real_esp_panic_handler(void *);
extern "C" void __wrap_esp_panic_handler(void *arg) {
    check_tx(arg);
    ++captures;
    __real_esp_panic_handler(arg);
}
#endif
""" + wrapper, encoding="utf-8")
    subprocess.run(["g++", "-std=c++17", *flags, "caller.cpp", "panic.cpp", "-o", "panic"],
                   cwd=tmp_path, check=True)
    subprocess.run([str(tmp_path / "panic")], check=True)


@pytest.mark.skipif(not shutil.which("g++"), reason="g++ is required for the host GPIO test")
def test_component_keeps_inverted_tx_idle_after_driver_teardown(tmp_path):
    source = SECPLUS_CPP.read_text(encoding="utf-8")
    cpp = tmp_path / "tx.cpp"
    exe = tmp_path / "tx"
    cpp.write_text(r"""
#include <cassert>
using gpio_num_t = int;
constexpr int GDO_UART_TX_PIN = 17, GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2, GPIO_PULLDOWN_ONLY = 3;
constexpr int ESP_OK = 0;
#define ESP_LOGW(...) ((void)0)
bool driven = false, pulled_low = false;
int level = 1;
int gdo_deinit() { driven = pulled_low = true; level = 0; return ESP_OK; }
void gpio_reset_pin(int) { assert(false && "reset would pull TX high"); }
void gpio_set_direction(int, int mode) { driven = mode == GPIO_MODE_OUTPUT; }
void gpio_set_level(int, int value) { level = value; }
void gpio_set_pull_mode(int, int pull) { pulled_low = pull == GPIO_PULLDOWN_ONLY; }
void gpio_pullup_dis(int) {}
void gpio_pulldown_en(int) { pulled_low = true; }
struct GDOComponent {
    bool initialized_ = true, started_ = true;
    void reset_diagnostic_resync_state() {}
    void reset_event_queue_() {}
    void release_uart_tx_pin_to_safe_state_();
    void on_shutdown();
};
""" + method(source, "void GDOComponent::release_uart_tx_pin_to_safe_state_()")
        + method(source, "void GDOComponent::on_shutdown()") + r"""
int main() {
    GDOComponent component;
    component.release_uart_tx_pin_to_safe_state_();
    assert(driven && pulled_low && level == 0);
    component.on_shutdown();
    assert(driven && pulled_low && level == 0);
}
""", encoding="utf-8")
    subprocess.run(["g++", "-std=c++17", str(cpp), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)


def test_component_declares_safe_state_helper_for_uart_tx_pin():
    source = SECPLUS_HEADER.read_text(encoding="utf-8")

    assert "void release_uart_tx_pin_to_safe_state_();" in source
