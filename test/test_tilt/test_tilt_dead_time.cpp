// Unit tests for TiltDeadTime (src/TiltDeadTime.h): the time an integrated tilt
// motor runs before its slats turn is spent once per tilt move, no more, no less.
#include <unity.h>

#include "TiltDeadTime.h"

void setUp(void) {}
void tearDown(void) {}

// Elapsed time the position math sees, as checkMovement() computes it.
static uint32_t seen(uint32_t now, uint32_t start) { return now - start; }

static void test_off_by_default(void) {
  TiltDeadTime t;
  uint32_t start = 1000;
  t.track(1, 0, false, 1400, start);
  TEST_ASSERT_EQUAL_UINT32(1000, start);
}

static void test_slats_hold_then_turn(void) {
  TiltDeadTime t;
  uint32_t start = 1000;
  t.track(-1, 500, false, 1000, start);
  t.track(-1, 500, false, 1200, start);
  TEST_ASSERT_EQUAL_UINT32(0, seen(1200, start));
  t.track(-1, 500, false, 1499, start);
  TEST_ASSERT_EQUAL_UINT32(0, seen(1499, start));
  // A late pass only takes what is left of the dead time.
  t.track(-1, 500, false, 1650, start);
  TEST_ASSERT_EQUAL_UINT32(150, seen(1650, start));
  t.track(-1, 500, false, 1825, start);
  TEST_ASSERT_EQUAL_UINT32(325, seen(1825, start));
}

static void test_repeated_command_is_not_charged_twice(void) {
  TiltDeadTime t;
  uint32_t start = 1000;
  t.track(1, 500, false, 1300, start);
  // A frame received now restarts the clock: 200 ms are left, not 500.
  start = 1300;
  t.track(1, 500, false, 1600, start);
  TEST_ASSERT_EQUAL_UINT32(100, seen(1600, start));
  start = 1700;
  t.track(1, 500, false, 1750, start);
  TEST_ASSERT_EQUAL_UINT32(50, seen(1750, start));
}

static void test_new_move_and_reversal_are_charged_again(void) {
  TiltDeadTime t;
  uint32_t start = 1000;
  t.track(1, 500, false, 2000, start);
  start = 2000;
  t.track(-1, 500, false, 2300, start);
  TEST_ASSERT_EQUAL_UINT32(0, seen(2300, start));
  t.track(0, 500, false, 3000, start);
  start = 3000;
  t.track(-1, 500, false, 3600, start);
  TEST_ASSERT_EQUAL_UINT32(100, seen(3600, start));
}

static void test_waiting_in_the_radio_queue_spends_nothing(void) {
  TiltDeadTime t;
  uint32_t start = 1000;
  for(uint32_t now = 1001; now < 1400; now += 2) {
    start = now - 1;  // txHold() keeps the start next to now
    t.track(1, 500, true, now, start);
  }
  start = 1400;  // txAnchor(), here slightly ahead of the pass
  t.track(1, 500, false, 1398, start);
  TEST_ASSERT_EQUAL_UINT32(1400, start);
  t.track(1, 500, false, 1900, start);
  TEST_ASSERT_EQUAL_UINT32(0, seen(1900, start));
  t.track(1, 500, false, 1910, start);
  TEST_ASSERT_EQUAL_UINT32(10, seen(1910, start));
}

static void test_millis_rollover(void) {
  TiltDeadTime t;
  uint32_t start = 0xFFFFFF00u;
  t.track(1, 500, false, 0x00000010u, start);
  TEST_ASSERT_EQUAL_UINT32(0, seen(0x00000010u, start));
  t.track(1, 500, false, 0xFFFFFF00u + 600u, start);
  TEST_ASSERT_EQUAL_UINT32(100, seen(0xFFFFFF00u + 600u, start));
}

int main(int, char **) {
  UNITY_BEGIN();
  RUN_TEST(test_off_by_default);
  RUN_TEST(test_slats_hold_then_turn);
  RUN_TEST(test_repeated_command_is_not_charged_twice);
  RUN_TEST(test_new_move_and_reversal_are_charged_again);
  RUN_TEST(test_waiting_in_the_radio_queue_spends_nothing);
  RUN_TEST(test_millis_rollover);
  return UNITY_END();
}
