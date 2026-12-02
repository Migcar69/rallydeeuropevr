// 3D scene renderer: redraws the game's captured primitives in true 3D with D3D11,
// sampling textures straight from emulated PS1 VRAM.
#pragma once
#include <d3d11.h>

#include <array>
#include <vector>

#include "../core/capture.h"
#include "xmath.h"

namespace scene {

// World units per metre: a PLACEHOLDER - CALIBRATE it for this game on something of known size (a car, a door, a
// person); many PS1 games use about 1 unit = 1 mm, but not all.
// Rally de Europe: about 140 (spectators 240 units = 1.7 m, trees 480, the Class K car 226 wide x 179 high).
constexpr float UNITS_PER_METER = 140.0f;

struct Stats {
    int world_prims = 0, sprite_prims = 0, hud_prims = 0, dropped = 0;
    int anchored = 0, fitted = 0;  // sprites placed at their exact ground point vs. estimated depth
    int hud_objects = 0;           // object-page sprites sent to the 2D overlay
};

bool init(ID3D11Device *dev, ID3D11DeviceContext *ctx);
// Build GPU buffers for a captured frame and upload VRAM. Returns true if the frame is a 3D scene.
bool update(const psx::CapFrame &frame, const uint16_t *vram);
const Stats &stats();
// Ground points (scene space, meters) of the object sprites placed in the last update (for testing)
const std::vector<std::array<float, 4>> &sprite_anchors();

// Draw the world (scene space = game camera space in meters, VR axes: +x right, +y up, -z forward)
// into the bound render target + depth buffer.
void draw_world(const Mat4 &view_proj, bool srgb_target);
// Render the 2D overlay (HUD) into an internal texture; returns its SRV (premultiplied-free RGBA, alpha=coverage)
ID3D11ShaderResourceView *render_hud(bool srgb_target);
// Flat colour the game filled the screen with behind the world in the last update (false if none)
bool backdrop_color(float rgb[3]);
int hud_width();
// Testing: save the 2D overlay texture to a BMP.
bool hud_bmp(const char *path);
// Nearest world triangle hit by the ray o + t*d (scene space: x right, y up, z backwards, metres, game eye at 0).
bool raycast(const float o[3], const float d[3], float &t);
// Screen position the game's own projection gives that scene-space point (false if behind the eye).
bool project_to_screen(const float p[3], float &sx, float &sy);
// Leave the game's red cross out of the 2D overlay (while the VR laser drives it).
void set_hide_cursor(bool hide);
int hud_height();
// How sprites built around a projected point (derived corners) are rebuilt in 3D:
//  UprightOnGround - Ultima Underworld rules (bottom-centre ground point, upright / floor decals)
//  DepthPlane      - a plane facing the game camera at the anchor's depth: from the game's viewpoint it covers
//                    exactly the original sprite (keeps the view roll), in VR it sits at the object's distance
enum class SpriteMode { UprightOnGround, DepthPlane };
void set_sprite_mode(SpriteMode m);
// Game routines (GTE instruction addresses) whose projected points are the sky backdrop.
void set_sky_pcs(const uint32_t *pcs, int n);
// Game-specific additions to the reconstructed world, called by update() for 3D frames: set hide[i] to drop captured
// primitive i, append primitives of its own (positions in the game's camera space, PS1 units) to extra.
struct ExtraPrim {
    psx::CapPrim p;
    float pos[4][3];
};
using WorldExtraFn = void (*)(const psx::CapFrame &frame, std::vector<uint8_t> &hide, std::vector<ExtraPrim> &extra);
void set_world_extra(WorldExtraFn fn);
// The game's camera space has its y scaled by s (its rotation matrix squashes y for non-square pixels, e.g. 0.625 for a
// 512 x 240 screen shown at 4:3): the world is rebuilt with y / s. Default 1.
void set_camera_y_scale(float s);
// How big the world looks: 1 = UNITS_PER_METER as measured, 1.15 = everything 15% bigger (eye height included).
void set_world_scale(float k);
// Cracks: on the PS1 neighbouring polygons whose edges do not quite meet in 3D are closed by the rasteriser's whole
// pixels; seen sharper in VR, far ground shows the gaps as flickering holes. Every fully 3D world polygon is grown
// around its centre by rad x its distance (e.g. 0.0015 = 0.6 of a 400-H game pixel). Default 0 (off).
void set_polygon_dilation(float rad);
// Distance haze over the world, in meters from the game camera (end <= 0: off); colour = the game's backdrop.
void set_fog(float start_m, float end_m);

// Rear-view mirror in 3D: the game renders its mirror off screen with a camera of its own (drawing area at x, y): those
// primitives, with their points in that camera's space, form a second scene (x mirrored, like the picture the game
// pastes). draw_mirror draws it where the stencil is 1 (the caller marks the mirror's window), depth tested.
void set_mirror_area(int x, int y);
bool has_mirror();
void draw_mirror(const Mat4 &view_proj, bool srgb);

// Desktop / test helper: render the current frame from a free camera into a BMP file.
bool preview_bmp(const char *path, int w, int h, const Mat4 &camera_pose, float fov_deg,
                 const Mat4 &model = mat_identity(), void (*extra)(const Mat4 &view_proj) = nullptr);

}  // namespace scene
