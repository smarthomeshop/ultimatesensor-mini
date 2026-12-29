// Host-only test. Link the real Mini driver against a virtual clock and bus.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>
#include <utility>
#include <algorithm>

namespace esphome {
static uint32_t clock_ms;
uint32_t millis() { return clock_ms; }
void delay(uint32_t delta) { clock_ms += delta; }
struct PollingComponent {
  virtual void setup() = 0;
  virtual void update() = 0;
  bool warning{};
  uint32_t interval{30000}, timeout{};
  std::function<void()> pending, service;
  uint32_t get_update_interval() const { return interval; }
  void status_set_warning() { warning = true; }
  void status_clear_warning() { warning = false; }
  void set_interval(unsigned ms, std::function<void()> f) {
    assert(ms == 500);
    service = std::move(f);
  }
  void set_timeout(unsigned ms, std::function<void()> f) {
    assert(!pending);
    timeout = ms;
    pending = std::move(f);
  }
  void run_next(unsigned minimum) {
    assert(pending && timeout >= minimum);
    delay(timeout);
    auto cb = std::move(pending);
    pending = nullptr;
    cb();
  }
};
template<class T> struct Entity {
  T state{};
  unsigned published{};
  std::function<void(T)> callback;
  void publish_state(T x) { ++published; state = x; if (callback) callback(x); }
  void add_on_state_callback(std::function<void(T)> f) { callback = f; }
};
namespace sensor { using Sensor = Entity<float>; }
namespace number { using Number = Entity<float>; }
namespace switch_ { using Switch = Entity<bool>; }
namespace text_sensor { using TextSensor = Entity<std::string>; }

namespace sensirion_common {
struct SensirionI2CDevice {
  struct Command { uint16_t code, value; };
  std::vector<Command> commands;
  bool running{}, ignored{}, fail_result{}, ack_lost{};
  uint16_t pressure{}, offset{};
  uint16_t fail{}, target{400}, enable{1}, frame{430}, ready{1}, result{0x8000};
  uint32_t stopped{}, force_time{}, last_target_write{};
  int count(uint16_t code) const {
    return std::count_if(commands.begin(), commands.end(), [code](Command x) { return x.code == code; });
  }
  template<typename T> bool write_command(T cmd, uint16_t value = 0) {
    static_assert(sizeof(T) == 2, "SCD4x commands are 16 bits");
    commands.push_back({cmd, value});
    if (cmd == 0x243a) last_target_write = millis();
    if (cmd == fail && !ack_lost) return false;
    if (cmd == 0xe000) pressure = value;
    if (cmd == 0x3f86) { running = false; stopped = millis(); return true; }
    if (cmd != 0xe000) assert(!running && millis() - stopped >= 500);
    if (cmd == 0x21ac) running = true;
    if (cmd == 0x241d) offset = value;
    if (cmd == 0x2416) enable = value;
    if (cmd == 0x243a) { assert(enable); if (!ignored) target = value; }
    if (cmd == 0x362f) force_time = millis();
    return cmd != fail;
  }
  bool get_register(uint16_t cmd, uint16_t &out, unsigned wait) {
    commands.push_back({cmd, 0});
    assert(wait >= 1);
    delay(wait);
    if (cmd == fail) return false;  // includes CRC failure from SensirionI2CDevice
    if (cmd == 0xe4b8) { out = running ? ready : 0; return true; }
    assert(!running);
    if (cmd == 0x2313) out = enable;
    else if (cmd == 0x2318) out = offset;
    else if (cmd == 0x233f) {
      if (count(0x243a)) assert(millis() - last_target_write >= 1 + wait);
      out = target;
    }
    else assert(false);
    return true;
  }
  bool get_register(uint16_t cmd, uint16_t *out, unsigned length, unsigned wait) {
    assert(running && cmd == 0xec05 && length == 3 && wait >= 1);
    delay(wait);
    out[0] = frame; out[1] = out[2] = 32768;
    return fail != cmd;
  }
  bool read_data(uint16_t &out) {
    assert(!running && millis() - force_time >= 400);
    out = result;
    return !fail_result;
  }
};
}  // namespace sensirion_common
}  // namespace esphome
#include "mini_scd41.cpp"
using namespace esphome;

struct Rig {
  mini_scd41::MiniSCD41 d;
  sensor::Sensor co2, temp, hum;
  switch_::Switch on;
  number::Number target, ref;
  text_sensor::TextSensor asc, frc;
  void boot(bool enabled=true, float t=400, float r=420, float offset=10.2f) {
    on.state = enabled;
    target.state = t;
    ref.state = r;
    d.configure(&co2, &temp, &hum, &on, &target, &ref, &asc, &frc, offset);
    d.setup();
    d.run_next(1000);
    d.run_next(500);
    assert(d.running && !d.pending);
    assert(d.commands[1].code == 0x241d && d.commands[1].value == uint16_t(offset*65536.0f/175));
  }
  void tick(uint32_t ms) { delay(ms); d.service(); }
  void reading(int value=430, unsigned period=0) {
    assert(d.running);
    d.frame = value;
    delay((period ? period : d.interval)-4);
    d.update();
    d.service();
  }
  void series(int n=8) { while (n--) reading(); }
  void blocked() {
    auto before = d.commands.size();
    d.request_calibration();
    assert(d.commands.size() == before && d.running && !d.pending);
  }
  void calibrate(uint16_t expected=420) {
    auto before = d.count(0x362f);
    d.request_calibration();
    assert(!d.running && d.pending);
    d.request_calibration();
    d.update();
    d.run_next(500);
    assert(d.commands.back().code == 0x362f && d.commands.back().value == expected);
    d.request_calibration();
    d.update();
    d.run_next(400);
    if (d.fail_result || d.fail==0x362f) {
      assert(!d.running && d.pending && d.count(0x362f)==before+1);
      d.run_next(30000);
      d.run_next(510);
    }
    assert(d.running && !d.pending && d.count(0x362f) == before + 1);
  }
};

int main() {
  {
    Rig r;
    r.boot();
    assert(r.asc.state == "On, target confirmed" && r.d.count(0x243a) == 0);
    r.blocked();
    r.series(7);  // exactly 180 s between first and last
    r.blocked();
    r.reading();
    assert(r.frc.state == "Stable - verify known reference before pressing");
    assert(r.co2.state == 430 && r.temp.state == 42.5f && r.hum.state == 50);
    r.calibrate();
    assert(r.frc.state == "Blocked: cooldown | Last: Calibration confirmed");
    r.blocked();
    r.series();
    r.blocked();  // valid series but still in cooldown
    r.series(13);
    assert(r.frc.state == "Stable - verify known reference before pressing | Last: Calibration confirmed");
    r.ref.publish_state(421);
    assert(r.frc.state == "Waiting for stable readings | Last: Calibration confirmed");
    r.series();
    r.calibrate(421);
  }
  {
    Rig r;
    r.d.interval = 60000;
    r.boot(false, 570, 510, 2.3f);
    assert(r.d.enable == 0 && r.asc.state == "Off confirmed");
    r.target.publish_state(560);
    r.ref.publish_state(505);
    r.on.publish_state(false);
    r.tick(7000);
    assert(r.d.count(0x233f) == 0 && r.d.count(0x243a) == 0 && r.d.count(0x3f86) == 1);
    r.series(4);
    r.blocked();
    r.reading();
    r.calibrate(505);
    r.on.publish_state(true);
    r.tick(4000);
    r.target.publish_state(521);
    r.tick(4000);
    assert(r.d.running);
    r.tick(1001);
    assert(!r.d.running);
    r.target.publish_state(511);
    r.d.run_next(500);
    assert(r.d.count(0x243a) == 0);
    r.tick(5100);
    r.d.run_next(500);
    assert(r.d.target == 511 && r.d.count(0x243a) == 1 && r.d.count(0x233f) == 2);
    r.target.publish_state(511);
    r.on.publish_state(true);
    r.ref.publish_state(601);
    r.tick(8000);
    r.target.publish_state(500);
    r.target.publish_state(511);
    r.tick(8000);
    assert(!r.d.pending && r.d.count(0x243a) == 1);
  }
  {
    Rig r;
    r.boot();
    r.d.ignored = true;
    r.target.publish_state(480);
    assert(r.asc.state == "Pending");
    r.tick(5100);
    r.d.run_next(500);
    assert(r.asc.state == "On, target mismatch" && r.d.target == 400);
    r.target.publish_state(480);
    r.tick(7000);
    assert(r.asc.state == "On, target mismatch" && !r.d.pending);
    r.target.publish_state(400);
    r.tick(5100);
    r.d.run_next(500);
    assert(r.asc.state == "On, target confirmed" && r.d.target == 400);
  }
  for (auto fault : {0x2313,0x2416,0x233f,0x243a,0}) {
    Rig r;
    r.d.fail = fault;
    r.d.ignored = fault == 0;
    r.boot(true, 550);
    assert(r.asc.state != "On, target confirmed" && r.asc.state != "Pending");
    if (fault == 0x233f || fault == 0x2313 || fault == 0x2416) assert(!r.d.count(0x243a));
    if (!fault) assert(r.asc.state == "On, target mismatch");
    bool mode_fault = fault == 0x2313 || fault == 0x2416;
    if (mode_fault) {
      r.tick(61000);
      r.d.run_next(510);
    }
    r.series();
    assert(r.co2.state == 430 && r.d.running && r.d.count(0x3f86) == (mode_fault ? 2 : 1));
    if (mode_fault) r.blocked();
  }
  for (float val : {NAN, INFINITY, 399.f, 601.f, 440.5f}) {
    Rig r;
    r.boot(true, val);
    assert(!r.d.count(0x243a) && r.asc.state == "Invalid target");
    r.series();
    r.blocked();
  }
  for (float val : {NAN, INFINITY, 399.f, 2001.f, 440.5f}) {
    Rig r;
    r.boot(true, 510, val);
    r.series();
    r.blocked();
  }
  for (unsigned gap : {40001, 72000, 480000}) {
    Rig r;
    r.boot();
    r.series();
    assert(r.frc.state.find("Stable -") == 0);
    r.tick(gap);
    assert(r.frc.state == "Waiting for stable readings");
    r.blocked();
    r.reading();
    r.blocked();
  }
  for (auto invalid : {0, 399, 5001, 65535, 461}) {
    Rig r;
    r.boot();
    r.series();
    r.reading(invalid);
    assert(r.frc.state == ((invalid==399 || invalid==5001) ?
                           "Blocked: CO2 outside 400-5000 ppm" : "Waiting for stable readings"));
    r.blocked();
    r.reading();
    r.blocked();
  }
  for (auto op : {0, 1, 2, 3, 4, 5}) {
    Rig r;
    r.boot();
    r.series();
    if (op == 0) r.d.fail = 0xec05;
    if (op == 1) r.d.ready = 0x8000;
    if (op == 2) r.d.fail = 0xe4b8;
    if (op == 3) r.ref.publish_state(430);
    if (op == 4) r.on.publish_state(false);
    if (op == 5) r.d.set_ambient_pressure_compensation(1013);
    if (op < 3) r.reading();
    assert(r.frc.state.find("Stable -") == std::string::npos);
    r.blocked();
  }
  for (auto change : {0,1,2}) {
    Rig r;
    r.boot();
    r.series();
    r.d.request_calibration();
    if (!change) { r.ref.publish_state(499); r.ref.publish_state(420); }
    if (change == 1) r.on.publish_state(false);
    if (change == 2) r.d.set_ambient_pressure_compensation(987);
    r.d.run_next(500);
    assert(r.d.running && r.d.count(0x362f) == 0);
    assert(r.frc.state.find("Cancelled") != std::string::npos);
    r.blocked();
  }
  for (auto fault : {0,1,2,3}) {
    Rig r;
    r.boot();
    r.series();
    if (!fault) r.d.result = 0xffff;
    if (fault == 1) r.d.fail_result = true;
    if (fault == 2) r.d.fail = 0x362f;
    if (fault == 3) r.d.fail = 0x3f86;
    if (fault == 3) {
      r.d.request_calibration();
      r.d.fail = 0;
      r.d.run_next(30000);
      r.d.run_next(500);
      assert(r.d.running && r.d.count(0x362f) == 0);
    } else {
      r.calibrate();
      assert(r.frc.state.find(fault ? "Result unconfirmed" : "Calibration failed") != std::string::npos);
    }
    r.blocked();
  }
  {
    clock_ms = UINT32_MAX-90000;
    Rig r;
    r.boot(true, 600, 2000);
    r.series();
    r.calibrate(2000);
    r.blocked();
  }
  // A brownout of just the SCD41 leaves the ESP running. Model three
  // separate failures, plus a sensor that acknowledges but is idle.
  for (unsigned interval : {30000u, 60000u}) {
    for (unsigned failure : {0u, 1u, 2u, 3u, 4u}) {
      clock_ms = UINT32_MAX-320000;
      Rig r;
      r.d.interval = interval;
      r.boot(true, 467);
      r.d.set_ambient_pressure_compensation(1002);
      r.tick(500);
      r.series(9);
      assert(r.frc.state.find("Stable -") == 0);
      unsigned published = r.co2.published;
      if (failure == 0) r.d.running = false;  // chip reset, not the ESP
      if (failure == 1) r.d.fail = 0xe4b8;
      if (failure == 2) r.d.fail = 0xec05;
      if (failure == 3) r.d.ready = 0;
      if (failure == 4) r.d.frame = 0;
      for (int i=0; i<3; ++i) {
        delay(interval-3000);
        r.d.update();
        r.tick(3000);
        assert(r.co2.published == published && r.co2.state == 430);
        assert(r.asc.state != "On, target confirmed");
        r.d.request_calibration();
        assert(!r.d.count(0x362f));
        assert((i == 2) == bool(r.d.pending));
      }
      assert(r.d.warning && r.asc.state == "Sensor communication failure");
      assert(r.d.timeout == 30000);
      auto commands = r.d.commands.size();
      r.target.publish_state(496);
      r.d.set_ambient_pressure_compensation(1021);
      r.tick(500);
      r.d.update();
      r.d.request_calibration();
      assert(r.d.commands.size() == commands && r.d.pending);
      r.d.fail = 0;
      r.d.ready = 1;
      r.d.frame = 430;
      r.d.target = 400;
      r.d.run_next(30000);
      r.d.run_next(500);
      assert(r.d.running && r.d.target == 496 && r.d.count(0xe000) == 2);
      assert(r.d.pressure == 1021 && r.d.count(0x241d) == 2);
      assert(r.asc.state == "On, target confirmed" && r.d.count(0x3f86) == 2);
      r.blocked();
      r.reading();
      assert(!r.d.warning && r.co2.published == published + 1);
      r.blocked();
      r.series();
      r.calibrate();
    }
    // The first poll can land just after START. An early poll and two
    // isolated outages must not put a healthy sensor into a restart loop.
    Rig r;
    r.d.interval = interval;
    r.boot();
    r.d.ready = 0;
    r.tick(1200);
    r.d.update();
    r.tick(3000);
    for (unsigned i=0; i<2; ++i) {
      r.reading();
      r.tick(3000);
    }
    assert(!r.d.pending);
    r.d.ready = 1;
    r.reading();
    r.d.fail = 0xec05;
    r.reading();
    r.d.fail = 0;
    r.reading();
    assert(r.d.count(0x3f86) == 1 && !r.d.pending);
    // Simulate 30 s low-power hardware frames and +/-1 s polling jitter.
    auto start = millis();
    uint32_t previous = 0;
    for (unsigned cycle=1; cycle<=12; ++cycle) {
      auto when = cycle * interval + (cycle % 2 ? -1000 : 1000);
      delay(when - (millis() - start));
      auto available = (millis() - start) / 30000;
      r.d.ready = available > previous;
      auto n = r.co2.published;
      r.d.update();
      if (!r.d.ready) {
        r.blocked();  // no manual calibration during a pending data check
        r.d.ready = 1;
        r.tick(3000);
      }
      previous = (millis() - start) / 30000;
      assert(r.co2.published == n + 1 && r.d.count(0x3f86) == 1);
      assert(!r.d.pending && !r.d.warning);
    }
    assert(r.frc.state.find("Stable -") == 0);
  }
  {
    // Persistent outage: one timeout at a time, delay capped, service
    // never conflicts with the retry and a good frame resets backoff.
    Rig r;
    r.boot();
    r.series();
    r.d.fail = 0xe4b8;
    r.series(3);
    r.d.fail = 0x3f86;
    for (unsigned wait : {30000u,60000u,120000u,240000u,240000u,240000u}) {
      assert(r.d.pending && r.d.timeout == wait);
      auto n = r.d.commands.size();
      r.d.update();
      r.d.request_calibration();
      r.tick(500);
      assert(r.d.commands.size() == n);
      r.d.run_next(wait);
    }
    r.on.publish_state(false);
    r.d.fail = 0;
    r.d.run_next(240000);
    r.d.run_next(510);
    assert(r.asc.state == "Off confirmed" && !r.d.enable);
    r.reading();
    r.d.fail = 0xec05;
    r.series(3);
    assert(r.d.timeout == 30000 && !r.d.count(0x362f));
    r.d.fail = 0x233f;
    r.on.publish_state(true);
    r.d.run_next(30000);
    r.d.run_next(510);
    r.series();
    assert(r.asc.state == "On, target unreadable" && !r.d.pending);
  }
  {
    // ACK but no usable data after each START must not clear backoff.
    Rig r;
    r.boot();
    for (unsigned wait : {30000u,60000u,120000u}) {
      for (int i=0;i<3;i++) r.reading(0);
      assert(r.d.pending && r.d.timeout == wait && r.co2.published == 0);
      r.d.run_next(wait);
      r.d.run_next(510);
    }
    r.reading();
    assert(r.co2.published == 1);
  }
  for (int fault : {0,1,2}) {
    Rig r;
    r.boot();
    r.series();
    r.d.request_calibration();
    r.d.run_next(510);
    r.d.fail_result = fault == 0;
    r.d.fail = 0x21ac;
    r.d.ack_lost = fault == 2;
    r.d.run_next(410);
    assert(r.d.count(0x362f) == 1 && r.d.pending);
    r.d.fail = 0;
    r.d.run_next(30000);
    r.d.run_next(510);
    r.series();
    assert(r.frc.state.find(fault ? "Last: Calibration confirmed" : "Last: Result unconfirmed") != std::string::npos);
    assert(r.d.count(0x362f) == 1);
    r.blocked();
  }
  {
    Rig r;
    r.boot();
    r.d.set_ambient_pressure_compensation(1000);
    r.tick(500);
    r.series(9);
    r.d.request_calibration();
    // A changed pressure, even if subsequently restored, cancels FRC.
    r.d.set_ambient_pressure_compensation(1002);
    r.d.set_ambient_pressure_compensation(1000);
    r.d.run_next(510);
    assert(!r.d.count(0x362f));
    r.blocked();
    r.series();
    r.d.fail = 0xe000;
    r.d.ack_lost = true;
    r.d.set_ambient_pressure_compensation(1014);
    r.tick(500);
    assert(r.d.pressure == 1014);
    r.d.set_ambient_pressure_compensation(1000);
    r.d.fail = 0;
    r.tick(500);
    assert(r.d.pressure == 1000);
    r.series(9);
    r.d.set_ambient_pressure_compensation(1000);
    r.d.request_calibration();
    r.d.run_next(510);
    // Once sent, the command cannot be cancelled. Defer pressure until RUN.
    r.d.set_ambient_pressure_compensation(990);
    r.tick(100);
    assert(r.d.pressure == 1000);
    r.d.run_next(410);
    r.tick(500);
    assert(r.d.pressure == 990 && r.d.count(0x362f) == 1);
    r.blocked();
  }
  {
    Rig r;
    r.boot();
    r.series();
    r.tick(39900);
    r.d.ready = 0;
    r.d.request_calibration();
    r.d.run_next(510);
    assert(r.d.count(0x362f) == 0); // stale while waiting for STOP
    r.blocked();
  }
  for (auto iv : {30000u,60000u}) {
    Rig r;
    r.d.interval = iv;
    r.boot();
    r.d.set_ambient_pressure_compensation(1012.9f);
    r.tick(500);
    assert(r.d.pressure == 1013);
    r.reading(441);  // May already have been in the buffer before 0xe000.
    assert(r.co2.state == 441 && r.co2.published == 1);
    for (unsigned i=0;i<180000/iv+1;++i) {
      r.d.set_ambient_pressure_compensation(i%2 ? 1012.9f : 1013.1f);
      r.reading(430);
    }
    assert(r.d.count(0xe000) == 1);
    r.blocked();  // excluding the first frame leaves exactly 180 seconds
    r.d.set_ambient_pressure_compensation(1012);
    r.d.set_ambient_pressure_compensation(1014);
    r.reading();
    assert(r.d.count(0xe000) == 1 && r.frc.state.find("Stable -")==0);
    r.d.set_ambient_pressure_compensation(1014.6f);
    r.tick(500);
    assert(r.d.pressure == 1015 && r.d.count(0xe000) == 2);
    r.blocked();
  }
  for (auto fault : {0x2313,0x2416}) {
    for (bool temporary : {false,true}) {
      Rig r;
      r.boot();
      r.d.fail=fault;
      r.on.publish_state(false);
      r.tick(5100);
      r.d.run_next(510);
      assert(r.asc.state == "ASC unconfirmed - one retry pending");
      r.reading();
      r.blocked();
      r.tick(29000);
      assert(!r.d.pending);
      if (temporary) r.d.fail=0;
      r.tick(1100);
      assert(r.d.pending);
      r.d.run_next(510);
      r.series(12);
      assert(!r.d.pending && r.d.count(0x2416)==3 && r.d.count(0x3f86)==3);
      if (temporary) {
        assert(r.asc.state=="Off confirmed" && !r.d.enable);
        r.calibrate();
      } else {
        assert(r.asc.state=="ASC unconfirmed - check sensor");
        assert(r.frc.state=="Blocked: ASC mode unconfirmed");
        r.blocked();
      }
    }
  }
  {
    Rig r;
    r.d.fail=0x2313;
    r.boot(false);
    r.tick(61000);
    r.on.publish_state(true); // newer request during retry STOP
    r.d.fail=0;
    r.d.run_next(510);
    assert(r.d.count(0x2416)==1);
    r.tick(5100);
    r.d.run_next(510);
    assert(r.d.count(0x2416)==2 && r.d.enable && r.asc.state=="On, target confirmed");
  }
  for (int fault=0;fault<12;++fault) {
    Rig r;
    r.boot();
    r.series();
    if (fault==0) r.d.fail=0xe4b8;
    if (fault==1) r.d.fail=0xec05;
    if (fault==2) r.d.ready=0xffff;
    if (fault==3) r.d.frame=0xffff;
    if (fault==4) r.d.frame=0;
    if (fault==5) r.d.frame=620;
    if (fault==6) {r.d.running=false;r.d.offset=1497;} // only SCD41 reset
    if (fault==7) r.d.fail=0x2318;
    if (fault==8) r.d.fail=0x2313;
    if (fault==9) r.d.enable=0;
    if (fault==10) r.d.offset=0xffff;
    r.d.request_calibration();
    if (fault==11) r.d.offset=1497; // reset while waiting for STOP
    if (r.d.pending) r.d.run_next(510);
    assert(r.d.count(0x362f)==0 && r.frc.state.find("Cancelled")!=std::string::npos);
    if (r.d.pending) {
      r.d.fail=0;
      r.d.run_next(30000);
      r.d.run_next(510);
      assert(r.d.running && r.d.enable);
    }
    assert(r.d.count(0x362f)==0);
    r.blocked();
  }
  {
    Rig r;
    r.boot();
    r.series();
    r.d.ready=0; // the regular poll just consumed the frame
    r.calibrate();
    assert(r.d.count(0x2318)==1 && r.d.count(0x2313)==2);
  }
  // Sensor reset followed by an ASC change before the third missed poll.
  for (auto iv : {30000u,60000u}) {
    for (unsigned misses : {0u,1u,2u}) {
      Rig r;
      r.d.interval = iv;
      r.boot(true, 450, 420, iv == 30000 ? 10.2f : 2.3f);
      const auto offset = r.d.offset;
      if (iv == 30000) {
        r.d.set_ambient_pressure_compensation(1013);
        r.tick(500);
      }
      r.series(10);
      r.d.running = false;
      r.d.offset = 1497;
      r.d.pressure = 0;
      r.d.target = 400;
      for (unsigned i=0; i<misses; ++i) {
        delay(iv);
        r.d.update();
        r.tick(3000);
      }
      r.target.publish_state(470);
      r.tick(5100);
      r.d.run_next(510);
      assert(r.d.running && r.d.offset == offset && r.d.target == 470);
      assert(iv == 30000 ? r.d.pressure == 1013 : r.d.count(0x2427) == 2);
      assert(r.d.count(0x241d) == 2 && r.d.count(0x3f86) == 2);
      r.blocked();
      r.series(10);
      r.calibrate();
    }
  }
  // A sensor-only reset is invisible to the ESP. Even when the user
  // reverts the change during STOP, restore both ON+target and OFF.
  for (auto iv : {30000u,60000u}) {
    for (bool enabled : {false,true}) {
      for (int cancel : {0,1,2}) {
        Rig r;
        r.d.interval = iv;
        r.boot(enabled, 480, 420, iv == 30000 ? 10.2f : 2.3f);
        const auto initial_offset = r.d.offset;
        if (iv==30000) {
          r.d.set_ambient_pressure_compensation(1002);
          r.tick(500);
        }
        r.series(10);
        if (!cancel) {
          r.on.publish_state(!enabled);
          r.tick(5100);
        } else {
          if (cancel==2) {
            r.tick(iv+9900);
            r.d.ready=0; // the reading expires during STOP
          }
          r.d.request_calibration();
        }
        assert(!r.d.running && r.d.pending);
        r.d.enable=1;
        r.d.target=400;
        r.d.pressure=0;
        r.d.offset=1497;
        if (!cancel) r.on.publish_state(enabled);
        if (cancel==1) r.ref.publish_state(435);
        r.d.run_next(510);
        assert(r.d.running && r.d.offset==initial_offset && r.d.enable==enabled);
        assert(r.d.pressure==(iv==30000 ? 1002 : 0));
        assert(r.d.count(0x2313)==2 && r.d.count(0x362f)==0);
        assert(r.d.target==(enabled?480:400) && r.d.count(0x243a)==(enabled?2:0));
        assert(r.asc.state==(enabled?"On, target confirmed":"Off confirmed"));
        if (cancel) assert(r.frc.state.find("Cancelled")!=std::string::npos);
        r.blocked();
        r.d.ready=1;
        r.series(12);
        assert(!r.d.pending && r.d.count(0x362f)==0 && r.d.count(0x3f86)==2);
      }
    }
  }
  for (bool applied : {false,true}) {
    Rig r;
    r.d.fail=0x243a;
    r.d.ack_lost=applied;
    r.boot(true,480);
    assert(r.d.count(0x243a)==1 && r.d.count(0x233f)==2);
    assert(r.asc.state==(applied?"On, target confirmed":"On, target mismatch"));
    assert(r.d.target==(applied?480:400));
    r.series(10);
    assert(r.d.count(0x3f86)==1 && !r.d.pending);
  }
  {
    Rig r;
    r.boot(true,480);
    r.target.publish_state(490);
    r.tick(5100);
    r.d.offset=1497;
    r.d.target=400;
    r.target.publish_state(500);
    r.d.run_next(510);
    assert(r.asc.state=="Pending" && r.d.target==400);
    r.target.publish_state(480); // returned to old value just after START
    assert(r.asc.state=="Pending");
    r.tick(5100);
    r.d.run_next(510);
    assert(r.d.target==480 && r.asc.state=="On, target confirmed");
  }
  // Reset the chip during the one-shot 410 ms command, with the ESP
  // still running. Neither a lost ACK nor an absent response proves FRC.
  for (auto iv : {30000u,60000u}) {
    for (bool enabled : {false,true}) {
      for (bool lost_ack : {false,true}) {
        Rig r;
        r.d.interval = iv;
        r.boot(enabled, 480, 420, iv==30000 ? 10.2f : 2.3f);
        auto offset = r.d.offset;
        if (iv==30000) {
          r.d.set_ambient_pressure_compensation(1002);
          r.tick(500);
        }
        r.series(10);
        r.d.request_calibration();
        if (lost_ack) {
          r.d.fail=0x362f;
          r.d.ack_lost=true;
        }
        r.d.run_next(510);
        assert(r.d.pending && r.d.timeout==410 && r.d.count(0x362f)==1);
        r.d.enable=1;
        r.d.target=400;
        r.d.offset=1497;
        r.d.pressure=0;
        r.d.fail_result=!lost_ack;
        r.d.run_next(410);
        assert(!r.d.running && r.d.pending && r.d.timeout==30000);
        assert(r.asc.state=="Sensor communication failure");
        assert(r.frc.state=="Blocked: cooldown | Last: Result unconfirmed");
        r.d.request_calibration();
        r.d.update();
        r.tick(500);
        r.d.fail=0;
        r.d.fail_result=r.d.ack_lost=false;
        r.d.run_next(30000);
        r.d.run_next(510);
        assert(r.d.running && !r.d.pending && r.d.count(0x362f)==1);
        assert(r.d.offset==offset && r.d.pressure==(iv==30000?1002:0));
        assert(r.d.enable==enabled && r.d.target==(enabled?480:400));
        assert(r.asc.state==(enabled?"On, target confirmed":"Off confirmed"));
        r.blocked();
        r.series(22);
        assert(r.d.count(0x362f)==1 && !r.d.pending);
        assert(r.frc.state=="Stable - verify known reference before pressing | Last: Result unconfirmed");
      }
    }
    Rig r;
    r.d.interval=iv;
    r.boot();
    for (int i=0;i<12;++i) r.reading(385);
    assert(r.co2.state==385 && r.co2.published==12);
    assert(r.frc.state=="Blocked: CO2 outside 400-5000 ppm");
    r.blocked();
    r.tick(iv+10001);
    assert(r.frc.state=="Waiting for stable readings");
    r.reading(5001);
    assert(r.frc.state=="Blocked: CO2 outside 400-5000 ppm");
    r.reading(400);
    assert(r.frc.state=="Waiting for stable readings");
    r.blocked();
    for (int i=0;i<10;++i) r.reading(5000);
    assert(r.frc.state.find("Stable -")==0);
    r.d.result=0xffff;
    r.calibrate();
    assert(r.frc.state=="Blocked: cooldown | Last: Calibration failed");
    assert(r.d.count(0x241d)==1 && r.d.count(0x362f)==1);
  }
  return 0;
}
