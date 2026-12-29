"""Mini V2: a configuration refresh must not re-arm lighting or CO2 alerts.

Run with unittest, PyYAML and a C++17 compiler. The host test executes the
assignment block from cloud.yaml with already validated input values.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[1] / "ultimatesensor-mini-v2"


class CloudRefreshTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.config = yaml.load((ROOT / "cloud.yaml").read_text(), Loader=yaml.BaseLoader)
        scripts = {s["id"]: s["then"] for s in cls.config["script"]}
        request = scripts["cloud_sync_configuration"][-1]["http_request.get"]
        cls.response = request["on_response"]["then"]

    def test_six_hour_refresh_still_validates_and_acknowledges(self):
        periodic, = [i for i in self.config["interval"] if i["interval"] == "6h"]
        self.assertIn({"script.execute": "cloud_sync_configuration"}, periodic["then"])
        self.assertIn("if (!valid_values)", self.response[0]["lambda"])
        self.assertIn({"script.execute": "cloud_ack_configuration"}, self.response[1]["if"]["then"])
        self.assertNotIn("rgb_status_led", str(self.response))

    def test_refresh_preserves_state_but_accepts_real_changes(self):
        # Both release and development handlers finish validation before the
        # first write. The local build also validates optional Wi-Fi settings.
        callback = self.response[0]["lambda"]
        body = callback.split("const bool parsed =", 1)[1].split("return true;", 1)[0]
        apply = re.split(r"return false;\s*}\s*(?:#endif\s*)?", body)[-1]
        self.assertIn("id(cloud_led_configuration_version) = version;", apply)
        declarations = "\n".join(
            f"{item['type']} {item['id']}{{}};"
            for item in self.config["globals"] if f"id({item['id']})" in apply
        )
        program = r'''
#include <array>
#include <cassert>
#include <cstdint>
#include <string>
#define id(x) x
// Fixtures for validated booleans and optional schedule/link fields.
struct Input {
  Input operator[](const char *) const { return {}; }
  template<class T> T as() const { return true; }
  bool isNull() const { return true; }
  std::array<int, 5> settings() const { return {}; }
} configuration, extra_settings, local_schedule;
namespace shs { void apply_local_light_link(const std::array<uint8_t, 23> &) {} }
std::array<uint8_t, 23> local_link{};
std::array<std::array<int, 5>, 7> extra_windows{};
bool has_local_light_schedule = false;
''' + declarations + r'''
void refresh(uint32_t version, bool quiet_settings_present, int motion_brightness, int co2_warning) {
  int night_brightness=20, night_start=21, night_end=6;
  int quiet_start=19, quiet_end=8, co2_critical=1600, co2_cooldown=10;
''' + apply + r'''
}
int main() {
  refresh(7, false, 65, 1100);
  for (int state : {0, 1, 2, 5, 6, 8, 9}) {
    cloud_led_runtime_state = state;
    cloud_last_co2_alert_ms = 123456;
    cloud_last_co2_alert_severity = 1;
    for (uint32_t version : {7u, 8u}) {
      cloud_configuration_ack_applied = false;
      refresh(version, version == 8, 65, 1100);
      assert(cloud_led_runtime_state == state);
      assert(cloud_last_co2_alert_ms == 123456 && cloud_last_co2_alert_severity == 1);
      assert(cloud_configuration_ack_applied && cloud_led_configuration_version == version);
    }
    assert(cloud_sps30_quiet_start_hour == 19);
  }
  refresh(8, true, 80, 1100);
  assert(cloud_motion_light_brightness == 80 && cloud_led_runtime_state == -1);
  assert(cloud_last_co2_alert_ms == 123456);
  cloud_led_runtime_state = 2;
  refresh(8, true, 80, 1200);
  assert(cloud_co2_warning_ppm == 1200 && cloud_led_runtime_state == 2);
  assert(cloud_last_co2_alert_ms == 0 && cloud_last_co2_alert_severity == 0);
}
'''
        compiler = os.environ.get("CXX") or shutil.which("c++")
        self.assertIsNotNone(compiler, "C++17 compiler required")
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "refresh"
            subprocess.run([compiler, "-std=c++17", "-x", "c++", "-", "-o", exe],
                           input=program, text=True, check=True, timeout=60)
            result = subprocess.run([exe], cwd=folder, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
