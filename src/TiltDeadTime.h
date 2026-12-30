#ifndef TiltDeadTime_h
#define TiltDeadTime_h
#include <stdint.h>

// Time an integrated tilt motor runs before the slats start to turn. It is spent once
// per tilt move, by pushing the start of the tilt forward: the position math that
// follows then sees no elapsed time until the slats really move.
//
// The remainder is kept here rather than derived from the start of the tilt because
// every received frame restarts that clock: a second press in the same direction must
// not charge the dead time again to a motor that is already driving the slats.
//
// Arduino-free: covered by test/test_tilt.
struct TiltDeadTime {
  int8_t dir = 0;      // direction the dead time was charged for, 0 = tilt at rest
  uint32_t left = 0;   // ms still to run before the slats turn

  // Call on every movement pass once the tilt direction is known. holding is true while
  // the command still waits in the radio queue: the motor is not running yet.
  void track(int8_t tiltDir, uint32_t deadTime, bool holding, uint32_t now, uint32_t &tiltStart) {
    if(tiltDir != this->dir) {
      this->dir = tiltDir;
      this->left = tiltDir != 0 ? deadTime : 0;
    }
    if(this->left == 0 || holding) return;
    // Signed: the start may be anchored slightly after the now snapshot. Rollover safe.
    const int32_t elapsed = (int32_t)(now - tiltStart);
    if(elapsed <= 0) return;
    const uint32_t spent = (uint32_t)elapsed < this->left ? (uint32_t)elapsed : this->left;
    this->left -= spent;
    tiltStart += spent;
  }
};
#endif
