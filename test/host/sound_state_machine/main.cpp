// Scenario walk through the sound state machine (host test, no hardware).
//
// Each block is a "specification" of one part of the announcements; the CHECKs are the
// contract. Run it after touching sound_state_machine.cpp - see README.md.
#include <cstdio>

#include "sound_state_machine.hpp"

using namespace xbot::driver::sound;

static int g_failures = 0;
static int g_checks = 0;

#define CHECK(cond)                                    \
  do {                                                 \
    g_checks++;                                        \
    if (!(cond)) {                                     \
      g_failures++;                                    \
      std::printf("  FAIL %d: %s\n", __LINE__, #cond); \
    }                                                  \
  } while (0)

static AmbientPolicy g_policy{60U, 100U};
static bool g_dice = true;
static AmbientPolicy policy_lookup(SoundId) {
  return g_policy;
}
static bool dice(uint8_t) {
  return g_dice;
}

/** What the machine pushed to the (fake) player during the last tick. */
struct Recorded {
  SoundId first = kNoSound;
  SoundId second = kNoSound;
  uint8_t stops = 0;
};

enum class EventKind : uint8_t { STOP, PLAY };
struct Event {
  EventKind kind;
  SoundId id;
};

static Recorded g_recorded;
static Event g_events[8];
static uint8_t g_event_count = 0;

static void record_reset() {
  g_recorded = Recorded{};
  g_event_count = 0;
}

static void record_stop() {
  g_recorded.stops++;
  if (g_event_count < 8) {
    g_events[g_event_count++] = Event{EventKind::STOP, kNoSound};
  }
}

static void record_play(SoundId id) {
  if (g_recorded.first == kNoSound) {
    g_recorded.first = id;
  } else if (g_recorded.second == kNoSound) {
    g_recorded.second = id;
  }
  if (g_event_count < 8) {
    g_events[g_event_count++] = Event{EventKind::PLAY, id};
  }
}

/** The fake player: records the stop/play calls in order. */
struct TestOutput : SoundOutput {
  void StopPlayback() override {
    record_stop();
  }
  void PlaySound(SoundId id) override {
    record_play(id);
  }
};

/** A machine plus a fake clock that ticks like the service loop (every 100 ms). */
struct Rig {
  Rig() {
    record_reset();
  }

  TestOutput out;
  StateMachine machine{out, StateMachine::Hooks{&policy_lookup, &dice}};
  uint32_t now = 1'000U;
  Signals signals = 0U;

  /* The tests set facts, not a struct: one call per input keeps the scenarios readable. */
  void set_link(bool on) {
    signals = on ? static_cast<Signals>(signals | HL_ALIVE) : static_cast<Signals>(signals & ~HL_ALIVE);
  }
  void set_blade(bool on) {
    signals = on ? static_cast<Signals>(signals | BLADE_RUNNING) : static_cast<Signals>(signals & ~BLADE_RUNNING);
  }
  void set_hl(Signals state) {
    signals = static_cast<Signals>((signals & ~HL_MODE_MASK) | HlMode(state));
  }
  void set_charger(ChargerState s) {
    signals = static_cast<Signals>(signals & ~(CHARGING | CHARGER_DONE));
    if (s == ChargerState::CHARGING) signals |= CHARGING;
    if (s == ChargerState::DONE) signals |= CHARGER_DONE;
  }
  void set_docked(bool on) {
    signals = on ? static_cast<Signals>(signals | DOCKED) : static_cast<Signals>(signals & ~DOCKED);
  }
  void set_gps(bool fix) {
    signals = fix ? static_cast<Signals>(signals | RTK_FIX) : static_cast<Signals>(signals & ~RTK_FIX);
  }
  void set_emergency(EmergencyKind k) {
    signals = static_cast<Signals>((signals & ~EMERGENCY_KIND_MASK) | EmergencyKindBits(k));
  }
  void set_emergency_latched(bool on) {
    signals =
        on ? static_cast<Signals>(signals | EMERGENCY_LATCHED) : static_cast<Signals>(signals & ~EMERGENCY_LATCHED);
  }

  SoundId tick() {
    record_reset();
    now += 100U;
    machine.Update(signals, now);
    return g_recorded.first;
  }

  /** Advance @p ms in 100 ms ticks; returns the first sound that was played. */
  SoundId run(uint32_t ms) {
    SoundId first = kNoSound;
    for (uint32_t t = 0; t < ms; t += 100U) {
      const SoundId s = tick();
      if (s != kNoSound && first == kNoSound) {
        first = s;
      }
    }
    return first;
  }

  /** Advance @p ms and return what the last tick recorded. */
  Recorded run_last(uint32_t ms) {
    for (uint32_t t = 0; t < ms; t += 100U) {
      record_reset();
      now += 100U;
      machine.Update(signals, now);
    }
    return g_recorded;
  }
};

int main() {
  // 1) Boot without a high level: one power-up sweep, then the first heartbeat says hello.
  {
    Rig r;
    CHECK(r.tick() == SoundId::BOOT_COMPLETE);
    CHECK(r.machine.alert() == Alert::LINK_LOST);
    CHECK(r.run(1'000) == kNoSound);  // silent until the high level is there
    r.set_link(true);
    CHECK(r.tick() == SoundId::ROS_CONNECTED);
    CHECK(r.machine.alert() == Alert::NONE);
    CHECK(r.run(1'000) == kNoSound);
  }

  // 2) Link loss: the status bit may flap at once, the sound waits 2 s.
  {
    Rig r;
    r.set_link(true);
    CHECK(r.tick() == SoundId::BOOT_COMPLETE);
    CHECK(r.tick() == kNoSound);  // BOOT_COMPLETE is the hello, no second greeting
    r.set_link(false);
    CHECK(r.run(1'500) == kNoSound);                   // a 1.5 s hiccup stays silent
    CHECK(r.run(1'000) == SoundId::ROS_DISCONNECTED);  // 2.5 s: announced
    CHECK(r.run(2'000) == kNoSound);                   // only once
    r.set_link(true);
    CHECK(r.tick() == SoundId::ROS_CONNECTED);  // back right away
  }

  // 3) Emergency: tone once per episode, cleared with a stop, an emergency at boot wins.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::OTHER);
    CHECK(r.tick() == SoundId::EMERGENCY);
    CHECK(r.run(2'000) == kNoSound);  // no repeat
    r.set_emergency(EmergencyKind::NONE);
    const Recorded clear = r.run_last(100);
    CHECK(clear.first == SoundId::EMERGENCY_CLEARED);
    CHECK(clear.stops == 1);  // the alert tone has to be cut
  }
  {
    Rig r;
    r.set_emergency(EmergencyKind::OTHER);  // already active at boot
    CHECK(r.tick() == SoundId::EMERGENCY);  // outranks BOOT_COMPLETE
  }

  // 3b) LATCH: a condition starts the alert, only the released latch ends it.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency_latched(true);  // 'LATCH' - the robot is latched, no danger
    CHECK(r.run(2'000) == kNoSound);
    CHECK(r.machine.alert() == Alert::NONE);

    r.set_emergency(EmergencyKind::OTHER);  // 'LATCH, STOP' - the real emergency
    CHECK(r.tick() == SoundId::EMERGENCY);

    r.set_emergency(EmergencyKind::NONE);  // sensor let go, still latched
    CHECK(r.run(5'000) == kNoSound);
    CHECK(r.machine.alert() == Alert::EMERGENCY);

    r.set_emergency_latched(false);  // latch released - now it is really over
    const Recorded clear = r.run_last(100);
    CHECK(clear.first == SoundId::EMERGENCY_CLEARED);
    CHECK(clear.stops == 1);
  }

  // 3c) `latch: false` in the definition: the condition alone is the whole story.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::OTHER);
    CHECK(r.tick() == SoundId::EMERGENCY);
    r.set_emergency(EmergencyKind::NONE);
    CHECK(r.run(100) == SoundId::EMERGENCY_CLEARED);
  }

  // 3d) STOP + latch: confirm in words, never the alarm, nothing else while latched.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency_latched(true);
    r.set_emergency(EmergencyKind::STOP);
    const Recorded stop = r.run_last(100);
    CHECK(stop.first == SoundId::STOP_BUTTON);
    CHECK(stop.second == kNoSound);  // no alarm after a button the user pressed
    CHECK(stop.stops == 1);

    r.set_emergency(EmergencyKind::LIFT);  // the latch is still set: nothing new
    CHECK(r.run(5'000) == kNoSound);
    r.set_emergency(EmergencyKind::NONE);
    r.set_emergency_latched(false);
    CHECK(r.run(100) == SoundId::EMERGENCY_CLEARED);
  }

  // 3e) LIFT / COLLISION / the two mower protections: what happened, then the alarm.
  {
    const struct {
      EmergencyKind kind;
      SoundId expected;
    } cases[] = {
        {EmergencyKind::LIFT, SoundId::LIFT_TRIGGERED},
        {EmergencyKind::COLLISION, SoundId::COLLISION_TRIGGERED},
        {EmergencyKind::RPM_LIMIT, SoundId::MOWER_RPM_LIMIT},
        {EmergencyKind::RPM_TIMEOUT, SoundId::MOWER_RPM_TIMEOUT},
    };
    for (const auto& c : cases) {
      Rig r;
      r.set_link(true);
      r.tick();
      r.tick();
      r.set_emergency_latched(true);
      r.set_emergency(c.kind);
      const Recorded a = r.run_last(100);
      CHECK(a.first == c.expected);
      CHECK(a.second == SoundId::EMERGENCY);
      CHECK(a.stops == 1);
      if (c.kind == EmergencyKind::LIFT) {
        CHECK(g_event_count == 3);
        CHECK(g_events[0].kind == EventKind::STOP);
        CHECK(g_events[1].id == SoundId::LIFT_TRIGGERED);
        CHECK(g_events[2].id == SoundId::EMERGENCY);
      }
    }
  }

  // 3f) Anything else audible (no specific kind) keeps the plain alarm.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency_latched(true);
    r.set_emergency(EmergencyKind::OTHER);
    const Recorded a = r.run_last(100);
    CHECK(a.first == SoundId::EMERGENCY);
    CHECK(a.second == kNoSound);
    CHECK(a.stops == 1);  // the alarm must cut whatever runs
  }

  // 4) Mowing (blade): the ambience is due every `every_s`.
  {
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_MOWING);
    r.set_blade(true);
    r.tick();
    r.tick();
    CHECK(r.run(100) == kNoSound);  // the blade runs, but no start sound
    CHECK(r.machine.blade_running());

    CHECK(r.run(59'500) == kNoSound);                 // just before `every`
    CHECK(r.run(1'000) == SoundId::MOWING_AMBIENCE);  // due and lucky
    g_dice = false;
    CHECK(r.run(60'500) == kNoSound);  // one interval, unlucky
    g_dice = true;
    CHECK(r.run(60'500) == SoundId::MOWING_AMBIENCE);  // the next interval hits
  }

  // 5) No ambience under an alert.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_hl(HL_MODE_MOWING);
    r.set_blade(true);
    r.run(700);  // MOWING
    r.set_emergency(EmergencyKind::OTHER);
    CHECK(r.tick() == SoundId::EMERGENCY);
    CHECK(r.run(70'000) == kNoSound);  // no cow under an emergency
    r.set_emergency(EmergencyKind::NONE);
    CHECK(r.run(100) == SoundId::EMERGENCY_CLEARED);
  }

  // 6) Charging: the station is announced on the dock contact, DONE when the charger finished,
  //    silence otherwise.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.run(100) == SoundId::CHARGING_START);
    CHECK(r.machine.charging());
    r.set_charger(ChargerState::DONE);  // fully charged; the phase ends
    CHECK(r.run(100) == SoundId::CHARGING_DONE);
  }
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.run(100) == SoundId::CHARGING_START);
    r.set_charger(ChargerState::IDLE);  // unplugged, never DONE
    CHECK(r.run(100) == kNoSound);
  }
  {
    // 6b) A recharge cycle in the dock: the pack sagged, the charger starts again - the robot
    //     never left the station, so neither the station nor the full pack is announced again.
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.run(100) == SoundId::CHARGING_START);
    r.set_charger(ChargerState::DONE);
    CHECK(r.run(100) == SoundId::CHARGING_DONE);

    CHECK(r.run(60'000) == kNoSound);
    r.set_charger(ChargerState::CHARGING);  // the pack sagged below the recharge threshold
    CHECK(r.run(60'000) == kNoSound);       // no second "station reached"
    r.set_charger(ChargerState::DONE);
    CHECK(r.run(100) == kNoSound);  // and no second "battery full"

    // Off the dock and back on: the visit starts over, the station and the full pack announce.
    r.set_docked(false);
    r.set_charger(ChargerState::IDLE);
    CHECK(r.run(10'000) == kNoSound);
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.run(100) == SoundId::CHARGING_START);
    r.set_charger(ChargerState::DONE);
    CHECK(r.run(100) == SoundId::CHARGING_DONE);
  }
  {
    // 6c) Docked on a full pack: the contact is still the message of reaching the station.
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_docked(true);
    r.set_charger(ChargerState::DONE);
    CHECK(r.run(100) == SoundId::CHARGING_START);
    CHECK(r.run(10'000) == kNoSound);
  }
  {
    // 6d) A fresh boot may announce one charge: the dock contact is already there at boot (no
    //     rising edge to see), the end of that charge is still announced - once.
    Rig r;
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.tick() == SoundId::BOOT_COMPLETE);
    r.set_charger(ChargerState::DONE);
    CHECK(r.tick() == SoundId::CHARGING_DONE);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.run(10'000) == kNoSound);
    r.set_charger(ChargerState::DONE);
    CHECK(r.run(10'000) == kNoSound);  // the visit was already announced
  }

  // 7) LOW_BATTERY is deliberately HL-driven: the low level has no battery heuristic.

  // 8) A definition without every/chance means no ambience at all.
  {
    Rig r;
    g_policy = AmbientPolicy{};
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_hl(HL_MODE_MOWING);
    r.set_blade(true);
    r.run(700);
    CHECK(r.run(200'000) == kNoSound);
    g_policy = AmbientPolicy{60U, 100U};
  }

  // 9) A manoeuvre starts the warning device; the definition's repeat_ms keeps the cadence.
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();

    r.set_hl(HL_MODE_UNDOCKING);
    const Recorded start = r.run_last(100);
    CHECK(start.first == SoundId::AUTONOMOUS_NOTICE);
    CHECK(start.stops == 1);
    CHECK(start.second == kNoSound);
    CHECK(g_event_count == 2);
    CHECK(g_events[0].kind == EventKind::STOP);
    CHECK(g_events[1].id == SoundId::AUTONOMOUS_NOTICE);

    // While the manoeuvre lasts the machine stays quiet - the player repeats the sound.
    CHECK(r.run(30'000) == kNoSound);

    // Back to idle: the pattern is stopped, not left to run out.
    r.set_hl(HL_MODE_IDLE);
    const Recorded stop = r.run_last(100);
    CHECK(stop.stops == 1);
    CHECK(stop.first == kNoSound);
    CHECK(stop.second == kNoSound);
    CHECK(g_event_count == 1);
    CHECK(g_events[0].kind == EventKind::STOP);
    CHECK(r.run(10'000) == kNoSound);
  }

  // 10) The high level's announcements (one sound per transition).
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();

    r.set_hl(HL_MODE_MOWING);
    CHECK(r.run(100) == SoundId::MOWING_START);
    r.set_hl(HL_MODE_PAUSED);
    CHECK(r.run(100) == SoundId::MOWING_PAUSED);
    r.set_hl(HL_MODE_MOWING);
    CHECK(r.run(100) == SoundId::MOWING_RESUMED);
    r.set_hl(HL_MODE_DOCKING);
    const Recorded done = r.run_last(100);
    CHECK(done.first == SoundId::DOCKING_START);  // mowing -> docking
    CHECK(done.second == kNoSound);
    CHECK(done.stops == 1);
    r.set_hl(HL_MODE_IDLE);
    CHECK(r.run(100) == kNoSound);  // docking -> idle is silent
    r.set_hl(HL_MODE_DOCKING);      // e.g. rain or a low battery
    const Recorded start = r.run_last(100);
    CHECK(start.first == SoundId::DOCKING_START);
    CHECK(start.second == kNoSound);
    CHECK(start.stops == 1);
  }
  {
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_hl(HL_MODE_RECORDING);
    CHECK(r.run(100) == SoundId::AREA_RECORDING_MODE);
  }

  // 12) The matrix the alert-wide mute used to swallow away.
  {
    // 12a) Charging is a local fact: a robot without ROS still announces it.
    Rig r;
    r.tick();  // boot on a lost link
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.tick() == SoundId::CHARGING_START);
    r.set_charger(ChargerState::DONE);
    CHECK(r.tick() == SoundId::CHARGING_DONE);
    CHECK(r.machine.alert() == Alert::LINK_LOST);
  }
  {
    // 12b) An RTK loss is announced although the high level is gone: it stopped sending NTRIP.
    Rig r;
    r.set_link(true);
    r.set_gps(true);
    r.tick();
    r.tick();
    r.set_link(false);
    CHECK(r.run(2'500) == SoundId::ROS_DISCONNECTED);
    r.set_gps(false);
    CHECK(r.tick() == SoundId::GPS_RTK_LOST);
  }
  {
    // 12e) The cached "IDLE" survives the disconnect: it must not keep the GPS silent, the
    //      high level's "GPS off" only means something while the link is alive.
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_IDLE);
    r.tick();
    r.tick();
    r.set_link(false);  // ROS dies while the high level sat in IDLE, receiver off
    CHECK(r.run(2'500) == SoundId::ROS_DISCONNECTED);
    r.set_gps(true);  // the receiver is back: the stale IDLE must not silence it
    CHECK(r.tick() == SoundId::GPS_RTK_FIX);
    r.set_gps(false);
    CHECK(r.tick() == SoundId::GPS_RTK_LOST);
  }
  {
    /* 12f) A fix that arrives on the all-clear tick still arms its lost: the history is the
       previous sample, so a rule that owns the speaker cannot lose it. */
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::LIFT);
    CHECK(r.tick() == SoundId::LIFT_TRIGGERED);
    r.set_gps(true);
    r.set_emergency(EmergencyKind::NONE);  // the fix and the all clear share one sample
    CHECK(r.tick() == SoundId::EMERGENCY_CLEARED);
    r.set_gps(false);
    CHECK(r.tick() == SoundId::GPS_RTK_LOST);
  }
  {
    /* 12g) Docking contact and DOCKING -> IDLE in one sample: the dock sound ends, and the
       stop does not swallow the charge announcement. */
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_DOCKING);
    r.tick();
    r.tick();
    r.set_hl(HL_MODE_IDLE);
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    const Recorded start = r.run_last(100);
    CHECK(start.first == SoundId::CHARGING_START);
    CHECK(start.stops == 1);
  }
  {
    /* 12h) An alarm owns the speaker: a behaviour change under the emergency (a lift while
       docking, then IDLE) must not stop it. */
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_DOCKING);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::LIFT);
    CHECK(r.tick() == SoundId::LIFT_TRIGGERED);
    r.set_hl(HL_MODE_IDLE);
    const Recorded idle = r.run_last(100);
    CHECK(idle.first == kNoSound);
    CHECK(idle.stops == 0);
    CHECK(r.machine.alert() == Alert::EMERGENCY);
  }
  {
    /* 12i) The same for the charging path: the dock transfer ends, but the alarm keeps the
       speaker (CHARGING_START is audible under an alert, the stop is not). */
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_DOCKING);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::LIFT);
    CHECK(r.tick() == SoundId::LIFT_TRIGGERED);
    r.set_hl(HL_MODE_IDLE);
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    const Recorded charge = r.run_last(100);
    CHECK(charge.first == SoundId::CHARGING_START);
    CHECK(charge.stops == 0);
    CHECK(r.machine.alert() == Alert::EMERGENCY);
  }
  {
    // 12c) Under an emergency the fix is tracked silently: the lost is not replayed later.
    Rig r;
    r.set_link(true);
    r.set_gps(true);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::LIFT);
    CHECK(r.tick() == SoundId::LIFT_TRIGGERED);
    r.set_gps(false);
    CHECK(r.run(1'000) == kNoSound);
    r.set_emergency(EmergencyKind::NONE);
    CHECK(r.tick() == SoundId::EMERGENCY_CLEARED);
    CHECK(r.run(1'000) == kNoSound);
  }
  {
    // 12d) The ambience belongs to the work: PAUSED is not "the work".
    Rig r;
    r.set_link(true);
    r.set_hl(HL_MODE_MOWING);
    r.set_blade(true);
    r.tick();
    r.tick();
    CHECK(r.run(60'500) == SoundId::MOWING_AMBIENCE);
    r.set_hl(HL_MODE_PAUSED);
    CHECK(r.tick() == SoundId::MOWING_PAUSED);
    CHECK(r.run(200'000) == kNoSound);
  }
  {
    // 12e) A dock contact during an emergency is announced: the alert is the message, but it
    //      does not make the robot deaf to a plug.
    Rig r;
    r.set_link(true);
    r.tick();
    r.tick();
    r.set_emergency(EmergencyKind::OTHER);
    CHECK(r.tick() == SoundId::EMERGENCY);
    r.set_docked(true);
    r.set_charger(ChargerState::CHARGING);
    CHECK(r.tick() == SoundId::CHARGING_START);
  }

  std::printf("%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
