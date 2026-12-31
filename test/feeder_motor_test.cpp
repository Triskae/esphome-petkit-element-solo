// Host test for feeder_motor.h:  c++ -std=c++17 -Wall -Wextra -I../components/feeder_motor feeder_motor_test.cpp && ./a.out
#include "feeder_motor.h"

#include <cstdio>
#include <cstdlib>
#include <initializer_list>

using feeder::Drive;
using feeder::MotorController;
using feeder::Result;

static int failures = 0;
#define CHECK(cond)                                              \
  do {                                                           \
    if (!(cond)) {                                               \
      std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
      failures++;                                                \
    }                                                            \
  } while (0)

// Simulated sensors around the controller, ticked every 10 ms.
struct Bench {
  MotorController m;
  uint32_t t = 0;
  bool grate_low = true;        // outlet closed by the grate
  bool outlet_covered = false;  // outlet IR beam free
  float mv = 300.0f;
  Drive last = Drive::SLEEP;

  Drive run_for(uint32_t ms) {
    for (uint32_t end = t + ms; t < end; t += 10) last = m.tick(t, mv, grate_low, outlet_covered);
    return last;
  }
  // One grate turn: the grate opens for 400 ms, food may cross the beam, then it closes.
  void turn(bool with_food = true) {
    grate_low = false;
    run_for(200);
    if (with_food) {
      outlet_covered = true;
      m.on_outlet_rise();
      run_for(50);
      outlet_covered = false;
    }
    run_for(150);
    grate_low = true;
    m.on_grate_edge(t);
    run_for(10);
  }
  Result finish() {
    Result r = Result::NONE;
    for (int i = 0; i < 20000 && r == Result::NONE; i++) {
      run_for(10);
      r = m.take_result();
    }
    return r;
  }
};

static void idle_settles_closed(Bench &b) { b.run_for(2100); }

static void normal_feed() {
  Bench b;
  idle_settles_closed(b);
  CHECK(b.m.start(2, b.t));
  CHECK(b.m.target() == 2);
  CHECK(!b.m.start(1, b.t));  // busy
  CHECK(b.run_for(100) == Drive::FORWARD);
  b.turn();
  CHECK(b.last == Drive::FORWARD);
  b.turn();
  CHECK(b.finish() == Result::OK);
  CHECK(b.m.loops_done() == 2);
  CHECK(b.m.valid_loops() == 2);
  CHECK(!b.m.outlet_blocked());
  CHECK(b.run_for(300) == Drive::SLEEP);
  CHECK(!b.m.busy());
}

static void open_outlet_adds_a_loop() {
  Bench b;
  b.grate_low = false;
  b.run_for(2100);
  CHECK(b.m.start(1, b.t));
  CHECK(b.m.target() == 2);
}

static void bounce_counts_once() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(2, b.t);
  b.turn();
  b.m.on_grate_edge(b.t);  // bounce right after a counted loop
  CHECK(b.m.loops_done() == 1);
}

static void loop_without_food_is_not_valid() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(2, b.t);
  b.turn(true);
  b.turn(false);
  CHECK(b.finish() == Result::OK);
  CHECK(b.m.valid_loops() == 1);
}

static void timeout_grate_error() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(2, b.t);
  uint32_t t0 = b.t;
  CHECK(b.run_for(34900) == Drive::FORWARD);  // (2 + 1) * 10 s + 5 s = 35 s
  Result r = b.finish();
  CHECK(r == Result::GRATE_ERROR);
  CHECK(b.t - t0 >= 35000 && b.t - t0 < 35200);
}

static void timeout_blocked() {
  Bench b;
  idle_settles_closed(b);
  b.mv = 750;  // >= 700 but never > 799
  b.m.start(1, b.t);
  CHECK(b.finish() == Result::BLOCKED);
  CHECK(b.m.attempts() == 0);
}

static void overcurrent_reverses_then_resumes() {
  Bench b;
  idle_settles_closed(b);
  b.mv = 900;
  b.m.start(1, b.t);
  CHECK(b.run_for(400) == Drive::FORWARD);  // blanking: first 500 ms ignored
  CHECK(b.run_for(250) == Drive::FORWARD);  // over since 500 ms, not yet > 150 ms
  CHECK(b.run_for(50) == Drive::BRAKE);
  CHECK(b.m.attempts() == 1);
  b.mv = 300;
  CHECK(b.run_for(520) == Drive::REVERSE);  // after the 500 ms pause
  b.turn(false);                            // one reverse loop: not a scoop
  CHECK(b.last == Drive::BRAKE);            // stops before it changes direction
  CHECK(b.run_for(520) == Drive::FORWARD);
  b.turn(false);  // back where it jammed
  CHECK(b.m.loops_done() == 0);
  b.turn();
  CHECK(b.finish() == Result::OK);
  CHECK(b.m.loops_done() == 1);
}

static void persistent_jam_blocks() {
  Bench b;
  idle_settles_closed(b);
  b.mv = 900;
  b.m.start(1, b.t);
  CHECK(b.finish() == Result::BLOCKED);
  CHECK(b.m.attempts() == 5);
}

static void reverse_timeout_is_a_fault() {
  Bench b;
  idle_settles_closed(b);
  b.mv = 900;
  b.m.start(1, b.t);
  b.run_for(700);  // over-current -> pause -> reverse
  b.mv = 300;
  b.run_for(520);
  CHECK(b.last == Drive::REVERSE);
  CHECK(b.finish() == Result::BLOCKED);  // stock: judged in any direction, on the feed-wide max (900)
}

static void cancel_with_outlet_closed() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(3, b.t);
  b.turn();
  b.run_for(400);  // grate re-latched closed
  b.m.cancel(b.t);
  CHECK(b.run_for(50) == Drive::BRAKE);
  CHECK(b.finish() == Result::CANCELLED);
  CHECK(b.m.loops_done() == 1);
}

static void cancel_with_outlet_open_closes_it() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(3, b.t);
  b.grate_low = false;
  b.run_for(400);  // latch follows the open grate
  b.m.cancel(b.t);
  CHECK(b.run_for(120) == Drive::FORWARD);  // one more loop to close the outlet
  b.grate_low = true;
  b.m.on_grate_edge(b.t);
  CHECK(b.finish() == Result::CANCELLED);
}

static void cancel_right_after_a_loop_reads_the_grate() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(3, b.t);
  b.turn();                 // loop counted, latch says closed
  b.grate_low = false;      // the grate opens again at once
  b.run_for(50);            // still inside the 300 ms re-latch window
  b.m.cancel(b.t);
  CHECK(b.run_for(120) == Drive::FORWARD);  // must close the outlet first
  b.grate_low = true;
  b.m.on_grate_edge(b.t);
  CHECK(b.finish() == Result::CANCELLED);
}

static void hold_feed_runs_while_held() {
  Bench b;
  idle_settles_closed(b);
  CHECK(b.m.start_hold(b.t));
  for (int i = 0; i < 5; i++) b.turn();
  CHECK(b.last == Drive::FORWARD);  // still held: next 5-loop run
  CHECK(b.m.target() == 10);
  b.turn();
  b.run_for(400);
  b.m.release(b.t);
  CHECK(b.finish() == Result::OK);
  CHECK(b.m.loops_done() == 6);
}

static void covered_outlet_is_blocked() {
  Bench b;
  idle_settles_closed(b);
  b.m.start(1, b.t);
  b.outlet_covered = true;  // beam blocked the whole time
  b.grate_low = false;
  b.run_for(400);
  b.grate_low = true;
  b.m.on_grate_edge(b.t);
  CHECK(b.finish() == Result::OK);
  CHECK(b.m.outlet_blocked());
  CHECK(b.m.valid_loops() == 1);  // stock: all loops count when the outlet is blocked
}

// A rotor that really moves, to follow the net travel through jams. One step is 10 ms of
// rotation; the grate is closed during the last CLOSED steps of each loop.
struct Rotor {
  static constexpr int LOOP = 530, CLOSED = 35, FOOD = 200;
  MotorController m;
  uint32_t t = 0;
  int travel = 0;        // 0 = outlet just closed, before the first scoop
  int served = 0;        // scoops that fell: a loop turned again drops nothing
  int jam_at = -1;       // forward travel that jams (-1: none)
  int jam_reversals = 0;  // reversals needed to free it
  int back_jams = 0;     // first reversals that jam too, after back_travel steps
  int back_travel = 0;
  int coast = 0;         // steps the rotor rolls on after a run
  int reversals = 0, reversed = 0, rolling = 0;
  bool direct_flip = false;  // direction changed without a stop
  Drive drive = Drive::SLEEP;

  static int loop_of(int travel) { return (travel + 10 * LOOP) / LOOP - 10; }
  static bool closed_at(int travel) { return (travel + 10 * LOOP) % LOOP >= LOOP - CLOSED; }
  bool closed() const { return closed_at(travel - 1); }

  void step() {
    const bool forward = drive == Drive::FORWARD, reverse = drive == Drive::REVERSE;
    const bool stuck = (forward && jam_at >= 0 && travel >= jam_at) ||
                       (reverse && reversals <= back_jams && reversed >= back_travel);
    const bool was_closed = closed();
    if (forward || reverse) {
      rolling = stuck ? 0 : forward ? coast : -coast;
      if (!stuck) travel += forward ? 1 : -1;
      if (reverse) reversed++;
    } else if (rolling != 0) {
      travel += rolling > 0 ? 1 : -1;
      rolling += rolling > 0 ? -1 : 1;
    }
    const int loop = loop_of(travel);
    if (loop == served && travel - loop * LOOP == FOOD) {
      served++;
      m.on_outlet_rise();
    }
    t += 10;
    if (closed() && !was_closed) m.on_grate_edge(t);
    const Drive next = m.tick(t, stuck ? 1000.0f : 300.0f, closed(), false);
    if ((forward && next == Drive::REVERSE) || (reverse && next == Drive::FORWARD)) direct_flip = true;
    if (next == Drive::REVERSE && !reverse) {
      reversed = 0;
      if (++reversals >= jam_reversals) jam_at = -1;
    }
    drive = next;
  }
  Result feed(uint8_t scoops) {
    for (int i = 0; i < 210; i++) step();  // idle grate state settles
    CHECK(m.start(scoops, t));
    Result r = Result::NONE;
    for (int i = 0; i < 20000 && r == Result::NONE; i++) {
      step();
      r = m.take_result();
    }
    return r;
  }
};

// Jams anywhere in a feed, freed by the first, second or third reversal, with reversals that
// jam too: the feed always makes its three loops, no more and no less.
static void jams_do_not_change_the_scoops() {
  int feeds = 0, wrong = 0;
  for (int coast : {0, 10, 30, 50})
    for (int jam_reversals : {1, 2, 3})
      for (int back_jams : {0, 1, 2})
        for (int back_travel : {60, 200, 400})
          for (int jam_at = 2; jam_at < 3 * Rotor::LOOP - Rotor::CLOSED; jam_at += 13) {
            Rotor r;
            r.coast = coast;
            r.jam_at = jam_at;
            r.jam_reversals = jam_reversals;
            r.back_jams = back_jams;
            r.back_travel = back_travel;
            const Result result = r.feed(3);
            feeds++;
            const bool in_place = r.closed() && Rotor::loop_of(r.travel - 1) == 2;
            if (result != Result::OK || !in_place || r.direct_flip || r.served != 3 || r.m.loops_done() != 3 ||
                r.m.valid_loops() != 3)
              wrong++;
          }
  std::printf("%d feeds with jams, %d wrong\n", feeds, wrong);
  CHECK(feeds > 10000 && wrong == 0);
}

static void cancel_during_unjam_closes_the_outlet() {
  for (int after = 0; after < 1500; after += 7) {  // from the jam on
    Rotor r;
    r.jam_at = Rotor::LOOP + 250;
    r.jam_reversals = 2;
    for (int i = 0; i < 210; i++) r.step();
    r.m.start(3, r.t);
    while (r.m.attempts() == 0) r.step();
    for (int i = 0; i < after; i++) r.step();
    if (!r.m.busy()) break;
    r.m.cancel(r.t);
    Result result = Result::NONE;
    for (int i = 0; i < 5000 && result == Result::NONE; i++) {
      r.step();
      result = r.m.take_result();
    }
    CHECK(result == Result::CANCELLED);
    CHECK(r.closed());
  }
}

int main() {
  normal_feed();
  open_outlet_adds_a_loop();
  bounce_counts_once();
  loop_without_food_is_not_valid();
  timeout_grate_error();
  timeout_blocked();
  overcurrent_reverses_then_resumes();
  persistent_jam_blocks();
  reverse_timeout_is_a_fault();
  cancel_with_outlet_closed();
  cancel_with_outlet_open_closes_it();
  cancel_right_after_a_loop_reads_the_grate();
  hold_feed_runs_while_held();
  covered_outlet_is_blocked();
  jams_do_not_change_the_scoops();
  cancel_during_unjam_closes_the_outlet();
  if (failures == 0) std::printf("all tests passed\n");
  return failures == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
