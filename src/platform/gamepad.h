// The player's gamepad, read directly (no Steam Input needed): a Sony DualSense (USB or Bluetooth, HID reports: sticks,
// analog L2 / R2, buttons, touchpad click; vibration and adaptive trigger resistance), else the first XInput pad (Xbox
// and compatibles). Used by the desktop window and by the VR frontend (the headset is only for the head).
#pragma once
#include <cstdint>

namespace gamepad {

enum Kind { NONE = 0, DUALSENSE = 1, XINPUT = 2, MOTION = 3 };  // MOTION: the VR controllers (fallback)

struct State {
    Kind kind = NONE;
    bool bluetooth = false;
    float lx = 0, ly = 0, rx = 0, ry = 0;  // -1..1, x right, y up
    float l2 = 0, r2 = 0;                  // 0..1
    // face buttons by their PlayStation names (Xbox: A = cross, B = circle, X = square, Y = triangle)
    bool cross = false, circle = false, square = false, triangle = false;
    bool l1 = false, r1 = false, l3 = false, r3 = false;
    bool up = false, down = false, left = false, right = false;
    bool options = false, create = false, ps = false, touch = false, mute = false;  // Xbox: Start / Back
};

// Starts the reading thread on first use. Returns the latest state (kind NONE: no pad). With no pad connected, the
// fallback given by the VR frontend (the motion controllers read as a pad) is returned instead.
State poll();
// True when a real pad (DualSense / XInput) is connected.
bool pad_connected();
// The VR frontend's motion controllers as a pad (kind MOTION), used only while no pad is connected; on = false: none.
void set_fallback(const State &s, bool on);
// Vibration: the PS1 DualShock's motors (small: on / off, large: 0..255), sent when they change
void set_rumble(uint8_t motor_small, uint8_t motor_large);
// Adaptive triggers (DualSense only): resistance from 'start' (0..1 of the travel) with 'force' (0..1); force 0 = off
void set_trigger(bool right, float start, float force);
// Lightbar colour (DualSense only)
void set_lightbar(uint8_t r, uint8_t g, uint8_t b);
// Everything off (motors, trigger resistance) - at exit
void shutdown();
const char *describe();  // "DualSense (USB)", "XInput", "none"

}  // namespace gamepad
