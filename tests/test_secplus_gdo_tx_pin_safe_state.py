from pathlib import Path
import shutil
import subprocess

import pytest

from dry_contact_runtime import method


SECPLUS_CPP = Path("components/secplus_gdo/secplus_gdo.cpp")
SECPLUS_HEADER = Path("components/secplus_gdo/secplus_gdo.h")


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
