"""Mini V1 and V2 calibration and PM switch regressions."""

from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[1]
DRIVER = ROOT / "components/mini_scd41"


def load(path):
    return yaml.load(path.read_text(), Loader=yaml.BaseLoader)


def run_cpp(tmp, source, name):
    compiler = shutil.which("c++") or shutil.which("clang++")
    if not compiler:
        raise RuntimeError("The Mini host tests need a C++17 compiler")
    exe = tmp / name
    subprocess.run([compiler, "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(tmp), "-I", str(DRIVER), str(source), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], cwd=tmp, check=True)


class MiniCalibrationTests(unittest.TestCase):
    def test_driver_on_virtual_bus(self):
        with tempfile.TemporaryDirectory() as work:
            tmp = Path(work)
            for path in DRIVER.glob("mini_scd41.*"):
                for header in re.findall(r'#include "(esphome/[^"]+)"', path.read_text()):
                    (tmp / header).parent.mkdir(parents=True, exist_ok=True)
                    (tmp / header).touch()
            run_cpp(tmp, ROOT / "tests/mini_scd41_test.cpp", "scd41")

    def test_restore_and_ranges(self):
        package = load(ROOT / "common/mini-co2.yaml")
        asc, = package["switch"]
        self.assertEqual(asc["restore_mode"], "RESTORE_DEFAULT_ON")
        self.assertEqual(asc["name"], "CO2 Automatic Self-Calibration")
        self.assertEqual(asc["optimistic"], "true")
        controls = {c["name"]: c for c in package["number"]}
        for name, maximum, initial in [("CO2 ASC Target", 600, 400),
                                       ("CO2 Calibration Reference", 2000, 420)]:
            control = controls[name]
            self.assertEqual([int(control[k]) for k in ("min_value", "max_value", "step", "initial_value")],
                             [400, maximum, 1, initial])
            self.assertEqual(control["restore_value"], "true")
            self.assertEqual(control["optimistic"], "true")
        for path in [ROOT / "common/mini-co2.yaml", DRIVER / "mini_scd41.cpp"]:
            self.assertNotRegex(path.read_text(), r"safe_reboot|App\.reboot|esp_restart")

    def test_manual_visibility_and_profile_boundaries(self):
        for generation in (1, 2):
            folder = ROOT / f"ultimatesensor-mini-v{generation}"
            if generation == 1:
                manual = load(folder / "co2-button.yaml")
                beta = load(folder / "beta-ultimatesensor-mini-common.yaml")
                self.assertNotIn("calibration", beta["packages"])
                self.assertEqual(load(folder / "ultimatesensor-mini-common.yaml")
                                 ["substitutions"]["mini_co2_button"], "co2-legacy-button.yaml")
            else:
                base = load(folder / "base.yaml")
                self.assertEqual(base["packages"]["calibration"], "../common/mini-co2.yaml")
                manual, = [b for b in base["button"] if b.get("name") == "CO2 Manual Calibration"]
            self.assertEqual(manual["id"], "co2_calibration_button")
            self.assertEqual(manual["name"], "CO2 Manual Calibration")
            self.assertEqual(manual.get("disabled_by_default", "false"), "false" if generation == 1 else "true")
            self.assertIn("request_calibration()", str(manual["on_press"]))
            for profile in folder.glob("ultimatesensor-mini-*.yaml"):
                if profile.stem.endswith("-common"):
                    continue
                packages = load(profile)["packages"]
                if generation == 1:
                    self.assertEqual(packages["calibration"], "co2.yaml")
                    self.assertEqual("pm_switches" in packages, "complete" in profile.stem)
                self.assertEqual(any(v in ("sps30.yaml", "complete.yaml") for v in packages.values()),
                                 "complete" in profile.stem, profile.name)

    def test_pm_scripts_on_boot_switches_and_clock(self):
        for generation in (1, 2):
            folder = ROOT / f"ultimatesensor-mini-v{generation}"
            with self.subTest(generation=generation), tempfile.TemporaryDirectory() as work:
                tmp = Path(work)
                pm = load(folder / ("sps30.yaml" if generation == 1 else "complete.yaml"))
                self.check_switches(folder, pm, generation)
                source = tmp / "pm.cpp"
                source.write_text(self.pm_program(pm))
                run_cpp(tmp, source, "pm")

    def check_switches(self, folder, pm, generation):
        boot = pm["esphome"]["on_boot"][0]["then"]
        self.assertEqual(boot[0], {"delay": "10s"})
        self.assertEqual(boot[-1], {"script.execute": "sps30_evaluate_quiet_hours"})
        self.assertIn({"interval": "30s", "then": [{"script.execute": "sps30_evaluate_quiet_hours"}]},
                      pm["interval"])
        override = load(folder / "sps30-switches.yaml") if generation == 1 else pm
        for sid, script, default in [("pm_sensor_switch", "sps30_apply_operating_mode", "ON"),
                                     ("sps30_quiet_hours_enabled", "sps30_evaluate_quiet_hours", "OFF")]:
            original, = [s for s in pm["switch"] if s["id"] == sid]
            self.assertEqual(original["restore_mode"], "RESTORE_DEFAULT_" + default)
            self.assertEqual(original["optimistic"], "true")
            item, = [s for s in override["switch"] if s["id"] == sid]
            self.assertEqual(item["on_state"], [{"script.execute": script}])
            for key in ["turn_on_action", "turn_off_action"]:
                if generation == 1:
                    self.assertEqual(item[key], "")  # !remove
                else:
                    self.assertNotIn(key, item)

    def pm_program(self, pm):
        # Compile the actual YAML conditions. Model the optimistic publication
        # and the timer boundaries, without emulating hardware fan motion.
        scripts = {s["id"]: s["then"] for s in pm["script"]}
        quiet, action = scripts["sps30_evaluate_quiet_hours"]
        action = action["if"]
        apply = scripts["sps30_apply_operating_mode"][0]["if"]
        stop = apply["then"][0]["if"]
        self.assertEqual(stop["then"], [{"script.stop": "sps30_idle_cycle"},
                                        {"sps30.stop_measurement": "sps30_sensor"}])
        self.assertEqual(stop["else"], [{"script.execute": "sps30_idle_cycle"}])
        idle = scripts["sps30_idle_cycle"][0]["if"]
        cycle = idle["else"][0]["while"]
        self.assertEqual(cycle["then"][0], {"sps30.start_measurement": "sps30_sensor"})
        self.assertEqual(cycle["then"][2], {"sps30.stop_measurement": "sps30_sensor"})
        return r"""
#include <cassert>
#include <cstdint>
#define id(x) x
struct Number { int state; };
struct Switch { bool state; };
struct Time {
  bool valid; int hour;
  bool is_valid() const { return valid; }
  Time now() const { return *this; }
};
int main(){
  Time clock{true,23};
  Switch pm_sensor_switch{true}, sps30_quiet_hours_enabled{true};
  Number sps30_quiet_start_hour{22}, sps30_quiet_end_hour{7};
  Number sps30_idle_interval{5}, sps30_update_interval{60};
  bool sps30_operating_mode_initialized=false, sps30_controller_ready=false;
  bool sps30_quiet_hours_active=false, sps30_applied_quiet_hours_active=false;
  bool running=false, cycling=false;
  int actions=0;
  auto apply=[&](){
    if(![&](){ @READY@ }()) return;
    ++actions;
    if([&](){ @STOP@ }()) { running=cycling=false; return; }
    cycling=[&](){ @CYCLE@ }();
    running=cycling || [&](){ @CONTINUOUS@ }();
  };
  auto evaluate=[&](){
    @QUIET@
    if([&](){ @APPLY@ }()) { @SAVE@ apply(); }
  };
  auto pm=[&](bool state){pm_sensor_switch.state=state; apply();};
  auto hours=[&](bool state){sps30_quiet_hours_enabled.state=state; evaluate();};
  pm(false); hours(true); evaluate();
  assert(actions==0);
  @BOOT@
  evaluate();
  assert(actions==1 && !running && sps30_quiet_hours_active);
  pm(true); assert(!running);
  hours(false); assert(running && cycling);
  assert(([&](){ @ON_MS@ }())==150000);
  assert(([&](){ @OFF_MS@ }())==300000);
  pm(false); assert(!running && !cycling);
  pm(true); assert(running && cycling);
  hours(true); assert(!running);
  int previous=actions;
  clock.hour=0; evaluate(); clock.hour=6; evaluate(); assert(!running && actions==previous);
  clock.hour=7; evaluate(); assert(running);
  clock.hour=21; evaluate(); assert(running);
  clock.hour=22; evaluate(); assert(!running);
  clock.valid=false; evaluate(); assert(running);
  clock.valid=true; evaluate(); assert(!running);
  sps30_quiet_start_hour.state=7; evaluate(); assert(!running);
  sps30_quiet_start_hour.state=4; clock.hour=5; evaluate(); assert(!running);
  clock.hour=7; evaluate(); assert(running);
  sps30_idle_interval.state=0; apply(); assert(running && !cycling);
  pm(false); hours(false); assert(!running);
  sps30_controller_ready=false; sps30_operating_mode_initialized=false;
  pm(true); hours(false); assert(!running);
  @BOOT@
  evaluate(); assert(running && !cycling);
  return 0;
}
""".replace("@READY@", apply["condition"]["lambda"]).replace(
            "@STOP@", stop["condition"]["lambda"]).replace(
            "@CYCLE@", cycle["condition"]["lambda"]).replace(
            "@CONTINUOUS@", idle["condition"]["lambda"]).replace(
            "@QUIET@", quiet["lambda"].replace("$" + "{sps30_time_id}", "clock")).replace(
            "@APPLY@", action["condition"]["lambda"]).replace(
            "@SAVE@", action["then"][0]["lambda"]).replace(
            "@BOOT@", pm["esphome"]["on_boot"][0]["then"][1]["lambda"]).replace(
            "@ON_MS@", cycle["then"][1]["delay"]).replace("@OFF_MS@", cycle["then"][3]["delay"])


if __name__ == "__main__":
    unittest.main()
