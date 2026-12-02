// Game-specific knowledge for the 3D capture / VR layer. This is the ONLY place where a new game is described:
// the core (src/core) and the renderer (src/vr) stay generic. Start from the stub in game.cpp. Other games' modules
// (e.g. psxvr-engine/esempi/magiccarpet/mc_game.cpp) show techniques, but nothing of them is in this project.
#pragma once
#include "../core/psx.h"
#include "../platform/gamepad.h"

namespace game {

// Called once at boot when capture is on (VR / --preview3d / --capdump): install code hooks (cpu_add_hook),
// tell the capture where the world is projected (g_world_ofx/ofy), sky routines (scene::set_sky_pcs), etc.
void install_capture_hooks();
extern bool g_view_log;  // --view-log: log the camera arguments of the game's renderer

// Drawn view: yaw added to the game's own heading (radians, positive = right), absolute pitch (radians, positive
// = up), roll levelled. Frames built from now on are stamped with it (CapFrame::cam_yaw/cam_pitch).
void set_view(float yaw_right, float pitch_up, bool level_roll = true);
void clear_view();
// Absolute view (development: --view-abs, PSXVR_HEAD_SWEEP): yaw / pitch in the game's own frame.
void set_view_abs(float yaw, float pitch_up);
// Around each emulated frame (desktop, VR emulation thread, headless runs).
void pre_frame();
void post_frame();
// The player's pad -> the DualShock in port 1: digital buttons (PsyQ layout, ORed with the keyboard) and the port's
// analog sticks. The mapping is the game's (see game.cpp).
void map_pad(const gamepad::State &s, unsigned short &buttons, psx::PadPort &port);

// The player's controls (VR Options / vr_options.ini). The game must stay on its controller TYPE E (the default for a
// DualShock): left stick = steering (analog), Cross = accelerator, Square = brake, R1 / L1 = gear up / down,
// Triangle = change view, Start = pause. The game reads the accelerator and brake only as buttons (tested: pulsing
// them gives no partial throttle), so the analog triggers act as buttons with a threshold.
struct Controls {
    int accel = 0;          // accelerator: 0 R2 (+ Cross), 1 Cross only
    int brake = 0;          // brake: 0 L2 (+ Square), 1 Square only
    int steer_curve = 1;    // 0 linear, 1 progressive (finer near the centre), 2 very progressive
    int steer_dead = 1;     // dead zone: 0 none, 1 small (5%), 2 large (10%)
    int steer_range = 0;    // full lock at: 0 full deflection, 1 80% of it, 2 65%
    int trig_point = 1;     // trigger press point: 0 light (15%), 1 normal (35%), 2 deep (60%)
    int rumble = 2;         // vibration: 0 off, 1 light, 2 full
    int adaptive = 1;       // DualSense trigger resistance: 0 off, 1 light, 2 strong
};
Controls &controls();
// Number of 3D frames the game has drawn (advances only while the 3D view runs; 0 = always the virtual screen).
unsigned long long render_count();
// The game's own view of the last drawn frame: pitch (radians, up positive) and heading (0..2pi, right positive).
float game_pitch_up();
float game_heading();

// Pad layout (PsyQ PadRead bits)
enum : unsigned short {
    PAD_L2 = 1 << 0, PAD_R2 = 1 << 1, PAD_L1 = 1 << 2, PAD_R1 = 1 << 3,
    PAD_TRI = 1 << 4, PAD_CIR = 1 << 5, PAD_X = 1 << 6, PAD_SQR = 1 << 7,
    PAD_SEL = 1 << 8, PAD_START = 1 << 11, PAD_UP = 1 << 12, PAD_RIGHT = 1 << 13, PAD_DOWN = 1 << 14,
    PAD_LEFT = 1 << 15,
};

}  // namespace game
