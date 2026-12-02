// Rally de Europe (Japan, SLPS_026.79) - everything the VR layer knows about this game.
//
// Rendering (found with --pcs / --trace-pc / --watch, see README.md):
//  - 512 x 240 screen, two buffers at VRAM y 0 and 240. The game moves the GTE projection centre to the buffer
//    (OFX 256, OFY 120 / 360) and draws with drawing offset 0 -> capture "screen areas" (capture.h).
//  - H = 400; the camera matrix squashes y by 0.625 (non-square pixels) -> scene::set_camera_y_scale(0.625).
//  - The race view: 0x80021c98 calls the look-at 0x8005b1a0 with the camera struct 0x800ee0e8 (eye x y z, target
//    x y z, s32, in the car's own space: eye 0 -180 0, target 0 -160 2000 in the bumper view). The rear-view
//    mirror (0x80022ac0) uses the same struct, renders off screen at 256,480 (centre 384,496) and the game pastes
//    the picture on the screen with a 15-bit texture quad projected by 0x8005d4fc / 0x8005d528 (HUD routine, z = H).
//  - Track and scenery: RTPT 0x8005f52c / 0x8005f5a4; terrain (subdivided) 0x8005e4ec..0x8005e868.
//  - Backdrop: a 1024 x 128 panorama (texture pages 0x1b / 0x1a, CLUT 0x7800, 4 strips of 256) drawn first as
//    screen quads; it scrolls 1024 px per 180 degrees of heading. In VR it becomes a cylinder around the player.
#include "game.h"

#include "../core/psx.h"
#include "../core/capture.h"
#include "../core/pgxp.h"
#include "../vr/scene.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

using namespace psx;

namespace game {

bool g_view_log = false;
static unsigned long long g_render_count = 0;

// ---------------------------------------------------------------- addresses (SLPS_026.79)
constexpr u32 A_RENDER_VIEW = 0x80021c98;    // draws the race view
constexpr u32 A_RENDER_VIEW_RET = 0x80021cb4;  // ... right after its look-at call
constexpr u32 A_LOOKAT = 0x8005b1a0;         // a0 = camera: eye x y z, target x y z (s32, car space)
constexpr u32 A_CAMERA = 0x800ee0e8;
constexpr u32 A_TRACK_RTPT = 0x8005f52c;     // RTPT of the track / scenery polygons (world rotation in the GTE)
constexpr u32 A_HUD_RTPS1 = 0x8005d4fc, A_HUD_RTPS2 = 0x8005d528;  // speedometer needle, digits, mirror picture
constexpr float H_GAME = 400.0f, Y_SQUASH = 0.625f;
constexpr float PI = 3.14159265f;

// ---------------------------------------------------------------- the drawn view
static float g_head_yaw = 0, g_head_pitch = 0;  // wanted (radians, right / up positive)
static bool g_view_on = false;
static float g_used_yaw = 0, g_used_pitch = 0;  // what the game camera was last turned by (hysteresis)
static float g_cam_yaw = 0, g_cam_pitch = 0;  // the race camera's yaw / pitch relative to the car (base + head)
static s32 g_saved_target[3];
static bool g_target_saved = false;

// world -> camera rotation of the last race frame (true scale: rows = camera right, down, forward in world axes)
static float g_world_rot[3][3];
static u32 g_world_rot_frame = ~0u;

static void on_render_view() { g_render_count++; }

// The look-at of the race view: turn its target by the head (car space: x right, y down, z forward)
static void on_lookat() {
    if (M.cpu.r[31] != A_RENDER_VIEW_RET || M.cpu.r[4] != A_CAMERA) return;
    if (g_view_on) {
        // follow the head only beyond ~0.5 degree (the game's integer pixels shimmer if its camera never rests)
        const float hyst = 0.0087f;
        if (std::fabs(g_head_yaw - g_used_yaw) > hyst || std::fabs(g_head_pitch - g_used_pitch) > hyst)
            g_used_yaw = g_head_yaw, g_used_pitch = g_head_pitch;
    } else {
        g_used_yaw = g_used_pitch = 0;
    }
    s32 e[3], t[3];
    for (int i = 0; i < 3; i++) e[i] = (s32)read32(A_CAMERA + i * 4), t[i] = (s32)read32(A_CAMERA + 12 + i * 4);
    float d[3] = {(float)(t[0] - e[0]), (float)(t[1] - e[1]), (float)(t[2] - e[2])};
    float base_yaw = std::atan2(d[0], d[2]), len_h = std::sqrt(d[0] * d[0] + d[2] * d[2]);
    float base_pitch = std::atan2(-d[1], len_h);  // up positive
    float yaw = base_yaw + g_used_yaw, pitch = std::clamp(base_pitch + g_used_pitch, -1.45f, 1.45f);
    // the VR places the frame relative to the game camera's own direction (the bumper camera looks ahead; the title
    // demo's TV cameras may look back at the cars: the car's forward would put that world behind the player)
    // (reference = the car turned by the camera's own yaw: camera = ref * Ry(head yaw) * Rx(total pitch), exactly)
    g_cam_yaw = g_used_yaw, g_cam_pitch = pitch;
    if (g_used_yaw != 0 || g_used_pitch != 0) {
        const float L = 4096.0f;
        float nd[3] = {std::sin(yaw) * std::cos(pitch) * L, -std::sin(pitch) * L, std::cos(yaw) * std::cos(pitch) * L};
        memcpy(g_saved_target, t, sizeof t);
        g_target_saved = true;
        for (int i = 0; i < 3; i++) write32(A_CAMERA + 12 + i * 4, (u32)(e[i] + (s32)std::lround(nd[i])));
    }
    // the frame built now is drawn with this view (the capture stamps it when its first primitive is drawn)
    g_cam_inject[0] = (s32)std::lround(g_cam_yaw * 65536.0f / (2 * PI));
    g_cam_inject[1] = (s32)std::lround(g_cam_pitch * 65536.0f / (2 * PI));
}

static void on_lookat_done() {
    if (!g_target_saved) return;
    g_target_saved = false;
    for (int i = 0; i < 3; i++) write32(A_CAMERA + 12 + i * 4, (u32)g_saved_target[i]);
}

// ---------------------------------------------------------------- the car's attitude (comfort options)
// Pitch and roll of the car (radians) in the frame being built: the camera's world rotation with the head's turn
// taken out. Stored in the frame (game_cam[4..5], 1/65536 turn) for the VR frontend.
static void store_attitude() {
    // camera axes in world (rows of R); camera = car * Ry(yaw) * Rx(pitch) in car space -> car axes
    const float(&R)[3][3] = g_world_rot;
    float cy = std::cos(g_cam_yaw), sy = std::sin(g_cam_yaw), cp = std::cos(g_cam_pitch), sp = std::sin(g_cam_pitch);
    // M = Ry(yaw) * Rx(pitch) maps camera-space vectors to car space (PS1 axes: x right, y down, z forward)
    // Ry turns forward (0 0 1) to the right (sy 0 cy); Rx turns it up (0 -sp cp) (y is down)
    float Mx[3][3] = {{1, 0, 0}, {0, cp, -sp}, {0, sp, cp}};
    float My[3][3] = {{cy, 0, sy}, {0, 1, 0}, {-sy, 0, cy}};
    float Mm[3][3] = {};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int k = 0; k < 3; k++) Mm[i][j] += My[i][k] * Mx[k][j];
    // car axis a (in car space unit vector e_a) in world = sum over camera axes: world = R^T * cam, cam = M^T * car
    float car[3][3];  // rows: car right, down, forward in world
    for (int a = 0; a < 3; a++)
        for (int w = 0; w < 3; w++) {
            float s = 0;
            for (int c = 0; c < 3; c++) s += Mm[a][c] * R[c][w];
            car[a][w] = s;
        }
    float pitch = std::asin(std::clamp(-car[2][1], -1.0f, 1.0f));  // nose up positive (world y down)
    float roll = std::asin(std::clamp(car[0][1], -1.0f, 1.0f));     // right side down positive
    float heading = std::atan2(car[2][0], car[2][2]);
    g_game_cam_pending[0] = g_game_cam_pending[1] = g_game_cam_pending[3] = 0;
    g_game_cam_pending[2] = 0;
    g_game_cam_pending[4] = (s32)std::lround(pitch * 65536.0f / (2 * PI));
    g_game_cam_pending[5] = (s32)std::lround(roll * 65536.0f / (2 * PI));
    g_game_cam_pending[6] = (s32)std::lround(heading * 65536.0f / (2 * PI));
    g_game_cam_pending[7] = 1;
    g_game_cam_pending_valid = true;
    // the frame's camera rotation, then the car's (the camera without the head's turn: the game's panorama follows it)
    g_game_data_pending.resize(sizeof g_world_rot * 2);
    memcpy(g_game_data_pending.data(), g_world_rot, sizeof g_world_rot);
    memcpy(g_game_data_pending.data() + sizeof g_world_rot, car, sizeof car);
}

static void on_world_rtpt() {
    if (g_world_rot_frame == g_vframe) return;
    if (M.gte.ctrl[24] != g_world_ofx) return;  // only the race view, not the mirror
    g_world_rot_frame = g_vframe;
    const s32 *c = M.gte.ctrl;
    s16 m[9] = {(s16)c[0], (s16)(c[0] >> 16), (s16)c[1], (s16)(c[1] >> 16), (s16)c[2], (s16)(c[2] >> 16), (s16)c[3],
                (s16)(c[3] >> 16), (s16)c[4]};
    for (int i = 0; i < 9; i++) g_world_rot[i / 3][i % 3] = m[i] / 4096.0f / (i / 3 == 1 ? Y_SQUASH : 1.0f);
    store_attitude();
}

// ---------------------------------------------------------------- near track quads (VR)
// The track routines (0x8005f4f0, 0x8005f670) reject a quad when the GTE reports an error (FLAG bit 31: a vertex behind
// the camera or too close, a screen position beyond +-1023) and when NCLIP says it faces away. On the PS1 those quads
// were off the screen; in VR, with the head turned, they are the ones beside the car (track edges, walls, banks), which
// vanished. With the capture on, a quad with a vertex in front of the eye is kept: the VR draws it from its exact 3D
// points (the garbage screen positions only reach the game's own picture, which the VR does not show; the GPU drops
// the huge ones). Its ordering-table slot is clamped to the nearest valid one (an index below the table would write
// outside it).
static bool g_forced = false;
static int g_forced_count = 0;
static bool quad_in_front() {
    static const bool off = getenv("PSXVR_NO_KEEP") != nullptr;  // development: compare with the original culling
    if (off || M.gte.ctrl[24] != g_world_ofx) return false;  // the race view only (not the mirror)
    float zmax = -1e9f, zmin = 1e9f, amax = 0;
    int n = 0;
    for (int i = 0; i < 3; i++) {
        u32 vid = g_sxy_vid[i];
        if (!vid_valid(vid)) return false;
        const Vert3 &v = vid_get(vid);
        zmax = std::max(zmax, v.z), zmin = std::min(zmin, v.z);
        amax = std::max(amax, std::max(std::fabs(v.x), std::fabs(v.y)));
        n++;
    }
    // something in front (> 20 cm), nothing far beyond the game's own range, no wild point
    return n == 3 && zmax > 30.0f && zmax < 60000.0f && amax < 60000.0f;
}
static void on_track_flag1() {  // at the bltz after the first FLAG read (v0 = FLAG)
    g_forced = false;
    if (!g_capture || (s32)M.cpu.r[2] >= 0) return;
    if (quad_in_front()) M.cpu.r[2] = 0, g_forced = true, g_forced_count++;
}
// Back faces: the game drops a quad that faces away from ITS eye (NCLIP). The headset's eyes are a few cm away from it
// (each eye +-3 cm, the real head position, the seat height option): a quad seen nearly edge-on (banks, far slopes)
// can face them while it faced away from the game's eye: a hole, showing the backdrop as a flat rectangle that came and
// went with the head. With the capture on, no quad is dropped for facing away (the VR draws both sides; true back
// faces stay hidden behind the front ones). PSXVR_KEEP_NCLIP=1: the game's culling (comparisons).
static bool vr_no_backface_cull() {
    static const bool keep = getenv("PSXVR_KEEP_NCLIP") != nullptr;
    return g_capture && !keep && M.gte.ctrl[24] == g_world_ofx;
}
static void on_track_nclip() {  // at the blez after NCLIP (v0 = MAC0)
    if (g_forced || vr_no_backface_cull()) M.cpu.r[2] = 1;
}
static void on_terrain_nclip() {  // at the bgtz after the terrain's NCLIP (0x8005e518; v0 = MAC0, > 0 = drawn)
    if (vr_no_backface_cull()) M.cpu.r[2] = 1;
}
static void on_track_flag2() {  // at the bltz after the fourth vertex's FLAG read
    if (!g_capture || (s32)M.cpu.r[2] >= 0) return;
    if (g_forced || quad_in_front()) M.cpu.r[2] = 0, g_forced = true;
}
static void on_track_otz() {  // at subu t6, t6, t1 (t6 = OTZ, t1 = the table's first depth)
    static const bool dbg = getenv("PSXVR_KEEPDBG") != nullptr;
    if (dbg && !g_forced) {
        static s32 mn = 1 << 30;
        static u32 fr = 0;
        if (fr != g_vframe) { if (mn < (1 << 30)) printf("normal quads: smallest otz %d\n", mn); mn = 1 << 30; fr = g_vframe; }
        mn = std::min(mn, (s32)M.cpu.r[14]);
    }
    if (dbg && g_forced) {
        float zs[3];
        for (int i = 0; i < 3; i++) zs[i] = vid_valid(g_sxy_vid[i]) ? vid_get(g_sxy_vid[i]).z : -99999.0f;
        printf("kept quad: otz %d t1 %d shift %d ot %08x flag %08x z %.0f %.0f %.0f\n", (s32)M.cpu.r[14], (s32)M.cpu.r[9],
               (s32)M.cpu.r[15], M.cpu.r[8], (u32)M.gte.ctrl[31], zs[0], zs[1], zs[2]);
    }
    if (dbg && !g_forced) {
        static s32 mx = 0;
        if ((s32)M.cpu.r[14] > mx) mx = (s32)M.cpu.r[14], printf("normal quads: largest otz so far %d (ot %08x)\n", mx, M.cpu.r[8]);
    }
    if (g_forced && (s32)M.cpu.r[14] < (s32)M.cpu.r[9]) M.cpu.r[14] = M.cpu.r[9];
}

// The terrain (0x8005e588) drops a quad whose four corners are all nearer than H/2 (200 units, 1.4 m): under the
// bottom of the PS1 screen, but in VR the ground right beside the car. With the capture on the limit is 0.1 m.
static void on_terrain_near() {  // at sra t8, t9, 1 (t9 = H)
    static const bool off = getenv("PSXVR_NO_KEEP") != nullptr;
    if (g_capture && !off && M.gte.ctrl[24] == g_world_ofx) M.cpu.r[25] = 28;
}

// The terrain is culled to the game's screen (0x8005e588: a quad entirely beyond one edge of the rectangle given at
// 0x80022660, 512 x 240 around the centre, is dropped). The track and objects are not culled to the screen. In VR
// the game draws one frame late and the head keeps turning: terrain at the edges of the headset's view came and went.
// With the capture on the rectangle is 3 x as large (about 79 degrees each side at the VR's H 150).
constexpr u32 A_TERRAIN_RECT = 0x80022670;  // after "sw 512, 4(v1); sw 240, 8(v1)" (v1 = the terrain's view struct)
static void on_terrain_rect() {
    static const bool off = getenv("PSXVR_NO_KEEP") != nullptr;
    if (!g_capture || off) return;
    u32 v1 = M.cpu.r[3];
    write32(v1 + 4, 512 * 3);
    write32(v1 + 8, 240 * 3);
}

// GPU packet buffers: two of 0x11500 bytes (0x800cb248, 0x800dc748), picked at each frame's start (0x80021d7c calls the
// pointer setter 0x8005b180); the track drawing stops when one is nearly full (used vs [0x800a2440] - 8192). The VR's
// wider terrain needs ~96% of it on the first stage: with the capture on, the game gets two buffers of 256 KB in the
// core's extra memory (XRAM, physical 0x600000: no PS1 RAM) so far sections are never cut for lack of room.
constexpr u32 A_PACKET_SET = 0x8005b180, A_PACKET_RESET_RET = 0x80021d84, A_PACKET_SIZE = 0x800a2440;
constexpr u32 XRAM_PACKETS = 0x80600000, XRAM_PACKET_SIZE = 0x40000;
static void on_packet_reset() {
    static const bool off = getenv("PSXVR_NO_XRAM") != nullptr;
    if (!g_capture || off || M.cpu.r[31] != A_PACKET_RESET_RET) return;
    u32 a0 = M.cpu.r[4];
    if (a0 != 0x800cb248 && a0 != 0x800dc748) return;
    M.cpu.r[4] = XRAM_PACKETS + (a0 == 0x800cb248 ? 0 : XRAM_PACKET_SIZE);
    write32(A_PACKET_SIZE, XRAM_PACKET_SIZE);
}

// ---------------------------------------------------------------- backdrop panorama -> cylinder
// The game draws the panorama as screen quads for its camera. Each frame they tell where the panorama is: the
// texture column U (0..1023) seen in world direction az (azimuth, right positive) satisfies U = off + az * K, and
// rows v 0..127 lie between two elevations. The cylinder is rebuilt from these (averaged, so it does not shimmer).
static bool is_backdrop(const CapPrim &p) {
    int tp = p.tpage & 0x1ff;
    return p.clut == 0x7800 && (tp == 0x1b || tp == 0x1a) && p.textured && p.nv == 4;
}
static float g_bd_off = 0, g_bd_k = 1024.0f / PI, g_bd_el_top = 0.5f, g_bd_el_bot = 0.0f;
static bool g_bd_known = false;
static int g_bd_samples = 0;

// camera-space direction (true scale, PS1 axes) of a screen point of the game's own projection
static void screen_dir(float sx, float sy, float d[3]) {
    d[0] = (sx - 256.0f) / H_GAME;
    d[1] = (sy - 120.0f) / (H_GAME * Y_SQUASH);
    d[2] = 1.0f;
}

// the world rotation the frame was drawn with (recorded with it, see store_attitude)
static bool frame_rot(const CapFrame &fr, float R[3][3]) {
    if (!fr.game_cam_valid || fr.game_data.size() != sizeof(float) * 18) return false;
    memcpy(R, fr.game_data.data(), sizeof(float) * 9);
    return true;
}
// the car's rotation in that frame (rows: right, down, forward in world): the camera without the head's turn
static bool frame_car_rot(const CapFrame &fr, float R[3][3]) {
    if (!fr.game_cam_valid || fr.game_data.size() != sizeof(float) * 18) return false;
    memcpy(R, fr.game_data.data() + sizeof(float) * 9, sizeof(float) * 9);
    return true;
}

static void learn_backdrop(const CapFrame &fr) {
    // the game draws its panorama for the CAR's direction (the head's turn does not move it: tested), so its screen
    // positions are read with the car's rotation and the game's own H
    float R[3][3];
    if (!frame_car_rot(fr, R)) return;
    double so = 0, co = 0, top = 0, bot = 0;
    int n = 0, nt = 0, nb = 0;
    for (const CapPrim &p : fr.prims) {
        if (!is_backdrop(p)) continue;
        int seg = ((p.tpage & 0x1ff) == 0x1b ? 0 : 2);
        for (int k = 0; k < 4; k++) {
            const CapVert &v = p.v[k];
            float sx = (float)(v.sx - p.off_x), sy = (float)(v.sy - p.off_y);
            if (sx < -8 || sx > 520) continue;
            float U = (float)(seg * 256 + (v.v >= 128 ? 256 : 0) + v.u);
            int row = v.v & 127;
            float dc[3], dw[3];
            screen_dir(sx, sy, dc);
            for (int w = 0; w < 3; w++) dw[w] = R[0][w] * dc[0] + R[1][w] * dc[1] + R[2][w] * dc[2];
            float az = std::atan2(dw[0], dw[2]);
            float el = std::atan2(-dw[1], std::sqrt(dw[0] * dw[0] + dw[2] * dw[2]));
            float off = U - az * g_bd_k;  // circular mean over 1024
            float ang = off * (2 * PI / 1024.0f);
            so += std::sin(ang), co += std::cos(ang), n++;
            if (row == 0) top += el, nt++;
            if (row == 127) bot += el + (1.0f / 128) * 0, nb++;
        }
    }
    if (n < 4) return;
    float off = (float)std::atan2(so, co) * (1024.0f / (2 * PI));
    float el_t = nt ? (float)(top / nt) : g_bd_el_top, el_b = nb ? (float)(bot / nb) : g_bd_el_bot;
    if (!g_bd_known) {
        g_bd_off = off, g_bd_el_top = el_t, g_bd_el_bot = el_b, g_bd_known = true;
    } else {
        float d = std::remainder(off - g_bd_off, 1024.0f);
        float a = g_bd_samples < 30 ? 0.2f : 0.02f;
        g_bd_off = std::fmod(g_bd_off + d * a + 1024.0f, 1024.0f);
        g_bd_el_top += (el_t - g_bd_el_top) * a;
        g_bd_el_bot += (el_b - g_bd_el_bot) * a;
    }
    g_bd_samples++;
    static const bool log = getenv("PSXVR_BGLOG") != nullptr;
    if (log)
        printf("backdrop f%llu: off %.1f (now %.1f) top %.2f bot %.2f deg (now %.2f %.2f)\n", (unsigned long long)fr.number,
               g_bd_off, off, g_bd_el_top * 57.2958f, g_bd_el_bot * 57.2958f, el_t * 57.2958f, el_b * 57.2958f);
}

// a texel of the panorama (4-bit page, CLUT 0x7800) as the GPU would shade it at neutral colour: 0..255 RGB
static void backdrop_texel(const CapPrim &p, int u, int v, u8 out[3]) {
    const u16 *vram = gpu_vram();
    int tx = (p.tpage & 0xf) * 64, ty = ((p.tpage >> 4) & 1) * 256;
    int cx = (p.clut & 0x3f) * 16, cy = (p.clut >> 6) & 0x1ff;
    u16 w = vram[((ty + v) & 511) * 1024 + ((tx + u / 4) & 1023)];
    u16 t = vram[cy * 1024 + ((cx + ((w >> ((u & 3) * 4)) & 15)) & 1023)];
    out[0] = (u8)((t & 31) << 3), out[1] = (u8)(((t >> 5) & 31) << 3), out[2] = (u8)(((t >> 10) & 31) << 3);
}

// The colour of the far ground as the game drew it this frame: a few rows of its own picture just under the bottom of
// its panorama (where the farthest terrain meets the mountains), median per channel, smoothed over time. The band of
// the cylinder under the horizon takes it, so that gaps between far track sections (and the end of the drawn track)
// show ground, not the panorama's light bottom row.
static float g_ground_rgb[3] = {-1, -1, -1};
static void learn_ground_color(const CapFrame &fr) {
    int ybot = -1, oy = 0;
    for (const CapPrim &p : fr.prims)
        if (is_backdrop(p))
            for (int k = 0; k < p.nv; k++) ybot = std::max(ybot, p.v[k].sy - p.off_y), oy = p.off_y;
    if (ybot < 0 || ybot > 200) return;
    const u16 *vram = gpu_vram();
    std::vector<int> c[3];
    for (int y = ybot + 3; y <= ybot + 12 && y < 240; y += 3)
        for (int x = 8; x < 504; x += 6) {
            u16 t = vram[((oy + y) & 511) * 1024 + x];
            c[0].push_back((t & 31) << 3), c[1].push_back(((t >> 5) & 31) << 3), c[2].push_back(((t >> 10) & 31) << 3);
        }
    if (c[0].size() < 20) return;
    for (int i = 0; i < 3; i++) {
        std::nth_element(c[i].begin(), c[i].begin() + c[i].size() / 2, c[i].end());
        float m = (float)c[i][c[i].size() / 2];
        g_ground_rgb[i] = g_ground_rgb[i] < 0 ? m : g_ground_rgb[i] + (m - g_ground_rgb[i]) * 0.05f;
    }
}

static void world_extra(const CapFrame &fr, std::vector<uint8_t> &hide, std::vector<scene::ExtraPrim> &extra) {
    const CapPrim *tmpl[2] = {nullptr, nullptr};  // a backdrop quad of each texture page, as template
    for (size_t i = 0; i < fr.prims.size(); i++) {
        const CapPrim &p = fr.prims[i];
        if (is_backdrop(p)) {
            hide[i] = 1;
            tmpl[(p.tpage & 0x1ff) == 0x1b ? 0 : 1] = &p;
        }
        // two flat full-width bands the game draws first, under the backdrop (never visible on the PS1)
        if (p.kind == CapPrim::RECT && !p.textured && std::abs(p.v[1].sx - p.v[0].sx) >= 512) hide[i] = 1;
    }
    learn_backdrop(fr);
    learn_ground_color(fr);
    if (getenv("PSXVR_NO_BACKDROP")) return;  // development: the world alone (holes show the clear colour)
    float R[3][3];
    if (!g_bd_known || !tmpl[0] || !tmpl[1] || !frame_rot(fr, R)) return;
    // the cylinder in world directions -> this frame's camera space (true scale; PS1 units, far away)
    const float dist = 900.0f * scene::UNITS_PER_METER;
    auto to_cam = [&](float az, float el, float out[3]) {
        float w[3] = {std::sin(az) * std::cos(el), -std::sin(el), std::cos(az) * std::cos(el)};
        for (int r = 0; r < 3; r++) out[r] = (R[r][0] * w[0] + R[r][1] * w[1] + R[r][2] * w[2]) * dist;
    };
    const int STEP = 32;  // texture columns per slice
    for (int U0 = 0; U0 < 1024 * 2; U0 += STEP) {  // 1024 px = 180 degrees: twice around
        int u = U0 % 1024;
        int seg = u / 256, cu = u % 256;
        scene::ExtraPrim e;
        e.p = *tmpl[seg < 2 ? 0 : 1];
        e.p.hidden = false;
        e.p.baked = false;
        e.p.kind = CapPrim::QUAD;
        int vbase = (seg & 1) ? 128 : 0;
        float az0 = (U0 - g_bd_off) / g_bd_k, az1 = (U0 + STEP - g_bd_off) / g_bd_k;
        // corners: 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right
        float azs[4] = {az0, az1, az0, az1}, els[4] = {g_bd_el_top, g_bd_el_top, g_bd_el_bot, g_bd_el_bot};
        u8 us[4] = {(u8)cu, (u8)std::min(255, cu + STEP), (u8)cu, (u8)std::min(255, cu + STEP)};
        if (cu + STEP > 255) us[1] = us[3] = 255;
        u8 vs[4] = {(u8)vbase, (u8)vbase, (u8)(vbase + 127), (u8)(vbase + 127)};
        for (int k = 0; k < 4; k++) {
            to_cam(azs[k], els[k], e.pos[k]);
            e.p.v[k].u = us[k], e.p.v[k].v = vs[k];
            e.p.v[k].r = e.p.v[k].g = e.p.v[k].b = 128;
            e.p.v[k].has3d = true;
            e.p.v[k].hud3d = e.p.v[k].derived = e.p.v[k].hud_reproj = false;
        }
        extra.push_back(e);
        // above the panorama: sky up to the zenith in the colour of its top row; below it: its bottom row's colour
        // down to 25 degrees under the horizon (behind the terrain, where the game draws no ground)
        u8 ct[2][3], cb[2][3];
        backdrop_texel(e.p, us[0], vbase, ct[0]), backdrop_texel(e.p, us[1], vbase, ct[1]);
        backdrop_texel(e.p, us[0], vbase + 127, cb[0]), backdrop_texel(e.p, us[1], vbase + 127, cb[1]);
        if (g_ground_rgb[0] >= 0)  // under the horizon: the far ground's colour (see learn_ground_color)
            for (int k = 0; k < 2; k++)
                for (int i = 0; i < 3; i++) cb[k][i] = (u8)std::lround(g_ground_rgb[i]);
        scene::ExtraPrim cap;
        cap.p = e.p;
        cap.p.textured = false;
        cap.p.gouraud = true;
        float el_cap[2] = {g_bd_el_top, 1.5707f}, el_foot[2] = {g_bd_el_bot, -0.44f};
        for (int part = 0; part < 2; part++) {
            const float *el = part == 0 ? el_cap : el_foot;
            u8(*c)[3] = part == 0 ? ct : cb;
            float ea[4] = {el[1], el[1], el[0], el[0]};
            for (int k = 0; k < 4; k++) {
                float az = (k & 1) ? az1 : az0;
                to_cam(az, part == 0 ? ea[k] : ea[3 - k], cap.pos[k]);
                const u8 *col = c[k & 1];
                cap.p.v[k].r = col[0], cap.p.v[k].g = col[1], cap.p.v[k].b = col[2];
            }
            extra.push_back(cap);
        }
    }
}

// ---------------------------------------------------------------- development helpers
// PSXVR_GTELOG=pc,pc,...: the projection settings and the rotation / translation at those GTE instructions
static void gte_log_hook() {
    static int n = 0;
    if (++n > 40000) return;
    const s32 *c = M.gte.ctrl;
    printf("gte @%08x f%u: ofx %.1f ofy %.1f h %d  tr %d %d %d  rt %04x %04x %04x %04x %04x\n", M.cpu.pc, (unsigned)g_vframe,
           c[24] / 65536.0, c[25] / 65536.0, c[26] & 0xffff, c[5], c[6], c[7], c[0] & 0xffff, (u32)c[0] >> 16, c[1] & 0xffff,
           (u32)c[1] >> 16, c[2] & 0xffff);
}
// PSXVR_DUMPAT=pc:addr:words[;...]: the words at addr (s32) each time the game reaches pc (first 300)
struct DumpAt { u32 pc, addr, n; };
static std::vector<DumpAt> g_dumpat;
static void dumpat_hook() {
    static int n = 0;
    if (++n > 300) return;
    for (auto &d : g_dumpat)
        if (d.pc == M.cpu.pc) {
            printf("dump @%08x f%u %08x:", d.pc, (unsigned)g_vframe, d.addr);
            for (u32 i = 0; i < d.n; i++) printf(" %d", (s32)read32(d.addr + i * 4));
            printf("\n");
        }
}
// PSXVR_CULLLOG: per drawn frame, the track quads the game rejects on GTE errors (FLAG bit 31) and why
static int g_cull_n[4];  // [0] flagged, [1] of them with a vertex at z <= 0 (behind), [2] SX/SY saturated only
static void cull_log_hook() {
    if (!((s32)M.cpu.r[2] < 0)) return;
    u32 flag = (u32)M.gte.ctrl[31];
    g_cull_n[0]++;
    bool behind = false;
    for (int i = 17; i <= 19; i++) behind |= (M.gte.data[i] & 0xffff) == 0;
    if (flag & (1u << 18)) behind = true;  // SZ3 / OTZ saturated
    if (behind) g_cull_n[1]++;
    else if (flag & ((1u << 14) | (1u << 13))) g_cull_n[2]++;
    static u32 last = 0;
    if (g_vframe != last) {
        last = g_vframe;
        if (g_cull_n[0]) printf("cull f%u: flagged %d (z<=0 %d, screen limits %d)\n", (unsigned)g_vframe, g_cull_n[0], g_cull_n[1], g_cull_n[2]);
        memset(g_cull_n, 0, sizeof g_cull_n);
    }
}

static void install_dev_hooks() {
    if (getenv("PSXVR_CULLLOG"))
        for (u32 pc : {0x8005f570u, 0x8005f5fcu, 0x8005f734u, 0x8005f798u}) cpu_add_hook(pc, cull_log_hook);
    if (const char *da = getenv("PSXVR_DUMPAT")) {
        std::string s = da;
        for (size_t i = 0; i < s.size();) {
            size_t c = s.find(';', i);
            DumpAt d = {};
            if (sscanf(s.substr(i, c - i).c_str(), "%x:%x:%u", &d.pc, &d.addr, &d.n) == 3) {
                g_dumpat.push_back(d);
                cpu_add_hook(d.pc, dumpat_hook);
            }
            if (c == std::string::npos) break;
            i = c + 1;
        }
    }
    if (const char *gl = getenv("PSXVR_GTELOG")) {
        std::string s = gl;
        for (size_t i = 0; i < s.size();) {
            size_t c = s.find(',', i);
            cpu_add_hook((u32)strtoul(s.substr(i, c - i).c_str(), nullptr, 16), gte_log_hook);
            if (c == std::string::npos) break;
            i = c + 1;
        }
    }
}

// ---------------------------------------------------------------- public
void install_capture_hooks() {
    install_dev_hooks();
    g_world_ofx = 256 << 16;  // 512 x 240 screen, H 400
    g_world_ofy = 120 << 16;
    g_screen_areas[0] = {0, 0};
    g_screen_areas[1] = {0, 240};
    g_screen_area_count = 2;
    g_hud_rtps_pc[0] = A_HUD_RTPS1;
    g_hud_rtps_pc[1] = A_HUD_RTPS2;
    scene::set_camera_y_scale(Y_SQUASH);
    scene::set_mirror_area(256, 480);  // the rear-view mirror: rendered off screen there (centre 384, 496)
    if (const char *ws = getenv("PSXVR_WORLD_SCALE")) scene::set_world_scale((float)atof(ws));  // (previews; the VR sets its own)
    // far ground: track strips and terrain blocks whose edges do not quite meet (hidden on the PS1 by whole pixels)
    scene::set_polygon_dilation(getenv("PSXVR_NO_DILATE") ? 0.0f : 0.0025f);  // one game pixel (H 400)
    scene::set_world_extra(world_extra);
    cpu_add_hook(A_RENDER_VIEW, on_render_view);
    cpu_add_hook(A_LOOKAT, on_lookat);
    cpu_add_hook(A_RENDER_VIEW_RET, on_lookat_done);
    cpu_add_hook(A_TRACK_RTPT, on_world_rtpt);
    // near track quads kept in VR (see quad_in_front): both track routines
    cpu_add_hook(0x8005e5ac, on_terrain_near);
    cpu_add_hook(0x8005e518, on_terrain_nclip);
    cpu_add_hook(A_TERRAIN_RECT, on_terrain_rect);
    g_xram_on = true;  // the extra memory for the packet buffers (the game never uses that RAM mirror)
    cpu_add_hook(A_PACKET_SET, on_packet_reset);
    cpu_add_hook(0x8005f570, on_track_flag1);
    cpu_add_hook(0x8005f58c, on_track_nclip);
    cpu_add_hook(0x8005f5fc, on_track_flag2);
    cpu_add_hook(0x8005f610, on_track_otz);
    cpu_add_hook(0x8005f734, on_track_flag1);
    cpu_add_hook(0x8005f750, on_track_nclip);
    cpu_add_hook(0x8005f798, on_track_flag2);
    cpu_add_hook(0x8005f7b8, on_track_otz);
}

void set_view(float yaw_right, float pitch_up, bool) {
    g_head_yaw = yaw_right;
    g_head_pitch = pitch_up;
    g_view_on = true;
}
void clear_view() { g_view_on = false; }
void set_view_abs(float yaw, float pitch_up) { set_view(yaw, pitch_up); }
unsigned long long render_count() { return g_render_count; }
float game_pitch_up() { return g_used_pitch; }
float game_heading() { return 0; }  // the car is the reference frame (the head turns inside it)

void pre_frame() {}
// development: PSXVR_FRAMECHK - every captured frame: world-page primitives (track / terrain / objects) that reach the
// GPU without a 3D point for every corner (the VR drops them or places them wrongly: flickering polygons)
static void frame_check() {
    static u64 seen = 0;
    if (g_cap_done.number == seen) return;
    seen = g_cap_done.number;
    int n = 0, partial = 0, none = 0, derived = 0, hud = 0;
    const CapPrim *ex = nullptr;
    for (const CapPrim &p : g_cap_done.prims) {
        if (p.hidden || p.kind == CapPrim::LINE || p.kind == CapPrim::RECT || !p.textured) continue;
        int tp = p.tpage & 0x1ff;
        if (tp != 0x0c && tp != 0x0d && tp != 0x0e && tp != 0x0f && tp != 0x0b && tp != 0x08 && tp != 0x18) continue;
        n++;
        int k = 0, d = 0, h = 0;
        for (int i = 0; i < p.nv; i++) k += p.v[i].has3d, d += p.v[i].derived, h += p.v[i].hud3d;
        if (k == p.nv) continue;
        if (h) hud++;
        else if (d) derived++;
        else if (k) partial++;
        else none++;
        if (!ex) ex = &p;
    }
    if (partial + none + derived + hud)
        printf("framechk %llu: world prims %d, partial %d, none %d, derived %d, hud-tagged %d  e.g. tp %03x v0 (%d,%d)\n",
               (unsigned long long)seen, n, partial, none, derived, hud, ex->tpage & 0x1ff, ex->v[0].sx, ex->v[0].sy);
}

void post_frame() {
    static const bool fchk = getenv("PSXVR_FRAMECHK") != nullptr;
    if (fchk) frame_check();
    // development: PSXVR_STATELOG=n - every n frames: 3D frames drawn, the DualShock motors
    static const int every = getenv("PSXVR_STATELOG") ? atoi(getenv("PSXVR_STATELOG")) : 0;
    static int f = 0;
    if (every > 0 && ++f % every == 0)
        printf("frame %d: renders %llu rumble %d %d kept quads %d\n", f, g_render_count, g_pads[0].rumble_small,
               g_pads[0].rumble_large, g_forced_count);
}

Controls &controls() {
    static Controls c;
    return c;
}

// threshold with hysteresis (pressed beyond on, released under off)
static bool hyst(bool &state, float v, float on) {
    state = state ? v > on * 0.7f : v > on;
    return state;
}

void map_pad(const gamepad::State &s, unsigned short &b, psx::PadPort &port) {
    const Controls &c = controls();
    b = 0;
    if (s.kind == gamepad::NONE) {
        port.lx = port.ly = port.rx = port.ry = 0x80;
        gamepad::set_rumble(0, 0);
        return;
    }
    if (s.up) b |= PAD_UP;
    if (s.down) b |= PAD_DOWN;
    if (s.left) b |= PAD_LEFT;
    if (s.right) b |= PAD_RIGHT;
    if (s.cross) b |= PAD_X;
    if (s.circle) b |= PAD_CIR;
    if (s.square) b |= PAD_SQR;
    if (s.triangle) b |= PAD_TRI;  // change view (bumper / chase)
    if (s.l1) b |= PAD_L1;         // gear down
    if (s.r1) b |= PAD_R1;         // gear up
    if (s.options) b |= PAD_START;
    if (s.create && s.kind != gamepad::MOTION) b |= PAD_SEL;  // (VR controllers: their "create" is the stick click held for the VR Options; the game ignores a Start pressed together with Select)
    static bool acc_on = false, brk_on = false;
    static const float points[3] = {0.15f, 0.35f, 0.6f};
    float pt = points[std::clamp(c.trig_point, 0, 2)];
    if (c.accel == 0 && hyst(acc_on, s.r2, pt)) b |= PAD_X;
    if (c.brake == 0 && hyst(brk_on, s.l2, pt)) b |= PAD_SQR;
    // steering: dead zone, range, response curve
    static const float deads[3] = {0.0f, 0.05f, 0.10f}, ranges[3] = {1.0f, 0.8f, 0.65f}, expo[3] = {1.0f, 1.5f, 2.0f};
    float x = s.lx, ax = std::fabs(x);
    float dz = deads[std::clamp(c.steer_dead, 0, 2)], rg = ranges[std::clamp(c.steer_range, 0, 2)];
    float t = ax <= dz ? 0.0f : std::min(1.0f, (ax - dz) / std::max(0.05f, rg - dz));
    t = std::pow(t, expo[std::clamp(c.steer_curve, 0, 2)]);
    float st = x < 0 ? -t : t;
    auto ax8 = [](float v) { int i = (int)std::lround(128 + v * 127.5f); return (u8)std::clamp(i, 0, 255); };
    port.lx = ax8(st), port.ly = ax8(-s.ly), port.rx = ax8(s.rx), port.ry = ax8(-s.ry);
    // the game's vibration (DualShock motors) on the pad
    static const float rumble_k[3] = {0.0f, 0.5f, 1.0f};
    float rk = rumble_k[std::clamp(c.rumble, 0, 2)];
    gamepad::set_rumble(rk > 0 ? port.rumble_small : 0, (u8)std::lround(port.rumble_large * rk));
    // DualSense adaptive triggers: resistance on the trigger pedals
    static int applied = -1;
    int key = c.adaptive * 100 + c.accel * 10 + c.brake + c.trig_point * 1000;
    if (key != applied) {
        applied = key;
        static const float force[3] = {0.0f, 0.35f, 0.8f};
        float f = force[std::clamp(c.adaptive, 0, 2)];
        gamepad::set_trigger(true, c.accel == 0 ? pt * 0.8f : 0, c.accel == 0 ? f * 0.6f : 0);   // accelerator: lighter
        gamepad::set_trigger(false, c.brake == 0 ? pt * 0.8f : 0, c.brake == 0 ? f : 0);          // brake: firmer
    }
}

}  // namespace game
