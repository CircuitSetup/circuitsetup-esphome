"""Native ESPHome boot/debounce regression; run explicitly in the ESPHome image.

The template input replaces only the physical GPIO. Real filters, automations,
preferences, cover, and button components run in the native host firmware.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory() as directory:
    directory = Path(directory)
    shutil.copytree(ROOT / "packages", directory / "packages")
    sensor = directory / "packages/garage-door-wired-sensor.yaml"
    text = sensor.read_text()
    start = text.index("  - pin:")
    end = text.index("    device_class:", start)
    text = text[:start] + "  - lambda: return id(raw_open);\n" + text[end:]
    text = text.replace("platform: gpio", "platform: template")
    sensor.write_text(text)
    (directory / "check.h").write_text('''
#include <cstdio>
#include <cstdlib>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAILED %d: %s\\n",__LINE__,#x); abort(); } } while(0)
''')
    (directory / "boot.yaml").write_text('''
substitutions:
  garage_door_cover_name: Garage Door
  garage_door_opener_momentary_duration: 300ms
  garage_door_close_warning_duration: 5s
  sensor_debounce_time: 200ms
esphome:
  name: dry-boot-regression
  includes: [check.h]
  on_boot:
    - priority: -100
      then:
        - delay: 100ms
        - lambda: |-
            CHECK(!id(dry_contact_sensor_ready));
            id(dry_contact_calibrate).press();
            CHECK(id(pulses) == 0);
            if (getenv("BOUNCE")) {
              id(raw_open) = !id(raw_open);
              id(garage_door_input).publish_state(id(raw_open));
            }
        - delay: 100ms
        - lambda: |-
            if (getenv("BOUNCE")) CHECK(!id(dry_contact_sensor_ready));
            if (getenv("BOUNCE")) {
              id(raw_open) = !id(raw_open);
              id(garage_door_input).publish_state(id(raw_open));
            }
        - delay: 250ms
        - lambda: |-
            CHECK(id(dry_contact_sensor_ready));
            CHECK(id(garage_door_input).state == id(raw_open));
            CHECK(id(garage_door).position == (id(raw_open) ? 1.0f : 0.0f));
            CHECK(id(pulses) == 0 && id(warnings) == 0 && id(blinks) == 1);
            CHECK(id(garage_door).current_operation == COVER_OPERATION_IDLE);
            id(dry_contact_calibrate).press();
            CHECK(id(pulses) == (id(raw_open) ? 0 : 1));
            puts("PASS: stationary boot, bounced input, debounced readiness, no unintended motion");
            exit(0);
host:
logger:
  level: ERROR
packages:
  sensor: !include packages/garage-door-wired-sensor.yaml
  cover: !include packages/garage-door-cover-wired.yaml
globals:
  - id: raw_open
    type: bool
    initial_value: 'getenv("BOOT_OPEN") != nullptr'
  - id: blink_on_state
    type: bool
    initial_value: 'true'
  - id: blinks
    type: int
    initial_value: '0'
  - id: pulses
    type: int
    initial_value: '0'
  - id: warnings
    type: int
    initial_value: '0'
button:
  - platform: template
    id: garage_door_opener_button
    on_press:
      - lambda: ++id(pulses);
  - platform: template
    id: pre_close_warning
    on_press:
      - lambda: ++id(warnings);
script:
  - id: blink_status_led
    then:
      - lambda: ++id(blinks);
  - id: pre_close_warning_stop
    then:
      - lambda: (void) 0;
''')
    subprocess.run(["esphome", "compile", str(directory / "boot.yaml")], check=True)
    executable = directory / ".esphome/build/dry-boot-regression/.pioenvs/dry-boot-regression/program"
    for opened, bounced in ((False, False), (True, False), (False, True), (True, True)):
        env = os.environ.copy()
        env.pop("BOOT_OPEN", None)
        env.pop("BOUNCE", None)
        if bounced:
            env["BOUNCE"] = "1"
        if opened:
            env["BOOT_OPEN"] = "1"
        # Each run has its own preference file and no real device connections.
        run_dir = directory / f"{opened}-{bounced}"
        run_dir.mkdir()
        subprocess.run([str(executable)], cwd=run_dir, env=env, check=True, timeout=15)
