// OpenXR frontend (D3D11) for Rally de Europe VR. The headset is only the view: the game is played with the PC pad
// (DualSense over HID or an XInput pad, platform/gamepad.cpp; the VR controllers are not used).
//
// In a race the world is rebuilt in true stereo 3D from what the game draws (scene.cpp), seen from the driver's head:
// the car is the reference frame (the room = the car), the head turns freely inside it and the game draws where the
// head looks (game module: set_view). Only the game's own graphics are shown: no cockpit, hands or other objects of
// ours; the game's HUD (times, position, speedometer, rear-view mirror) is a panel in front of the seat. Menus, the
// title and movies are shown on a virtual screen. Comfort options (VR Options): horizon levelling, a shake filter,
// a vignette while the car turns fast. A desktop window shows a view from the head for videos.
//
// Pad: hold Create (Back) to open the VR Options; hold R3 (right stick click) to recentre the seat on the head.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "../core/psx.h"
#include "../core/capture.h"
#include "scene.h"
#include "../game/game.h"
#include "../platform/gamepad.h"

using namespace psx;

// provided by platform/main_win32.cpp
void frontend_get_frame(std::vector<u32> &px, int &w, int &h);
bool frontend_audio_init();
void frontend_audio_pump();
u16 frontend_poll_xinput();
std::string frontend_snapshot(const std::string &notes);

// ---------------------------------------------------------------- VR options (shared with the desktop preview tools)
// Saved to vr_options.ini next to the game. The control settings live in the game module (game::controls()).
struct VrOptions {
    int horizon = 2;     // 0 follow the car (pitch and roll as felt in the seat), 1 half levelled, 2 level horizon
    int shake = 1;       // 0 off, 1 light, 2 strong: the quick bumps of pitch / roll filtered out
    int vignette = 1;    // 0 off, 1 light, 2 strong: the view narrows while the car turns or tilts quickly
    int hud_dist = 1;    // HUD panel: 0 near (1.0 m), 1 normal (1.4 m), 2 far (2.0 m)
    int hud_size = 1;    // 0 small, 1 normal, 2 large
    int hud_height = 2;  // 0 very low ... 2 eye level ... 4 high
    int eye_height = 3;  // seat: 0 -15 cm, 1 -10, 2 -5, 3 as the game, 4 +5, 5 +10
    int wide_view = 1;   // the game's field of view: 0 as the original (edges empty), 1 wide (VR)
    int mirror3d = 1;    // the rear-view mirror: 0 flat (the game's picture), 1 in 3D
    int world_scale = 3; // 100% (as measured: 140 units = 1 m) ... 200%: see world_k
    float world_k() const {
        static const float k[14] = {1.0f, 1.05f, 1.1f, 1.15f, 1.2f, 1.25f, 1.3f, 1.4f, 1.5f, 1.6f, 1.7f, 1.8f, 1.9f, 2.0f};
        return k[std::clamp(world_scale, 0, 13)];
    }
    float level_k() const { static const float k[3] = {0.0f, 0.5f, 1.0f}; return k[std::clamp(horizon, 0, 2)]; }
    void load() {
        if (FILE *f = fopen("vr_options.ini", "r")) {
            char line[128];
            game::Controls &c = game::controls();
            while (fgets(line, sizeof line, f)) {
                int v = 0;
                auto rd = [&](const char *k, int &dst, int hi) {
                    char fmt[64];
                    snprintf(fmt, sizeof fmt, "%s=%%d", k);
                    if (sscanf(line, fmt, &v) == 1) dst = std::clamp(v, 0, hi);
                };
                rd("horizon", horizon, 2); rd("shake", shake, 2); rd("vignette", vignette, 2);
                rd("hud_dist", hud_dist, 2); rd("hud_size", hud_size, 2); rd("hud_height", hud_height, 4);
                rd("eye_height", eye_height, 5); rd("wide_view", wide_view, 1); rd("world_scale", world_scale, 13); rd("mirror3d", mirror3d, 1);
                rd("accel", c.accel, 1); rd("brake", c.brake, 1); rd("steer_curve", c.steer_curve, 2);
                rd("steer_dead", c.steer_dead, 2); rd("steer_range", c.steer_range, 2); rd("trig_point", c.trig_point, 2);
                rd("rumble", c.rumble, 2); rd("adaptive", c.adaptive, 2);
            }
            fclose(f);
        }
    }
    void save() const {
        const game::Controls &c = game::controls();
        if (FILE *f = fopen("vr_options.ini", "w")) {
            fprintf(f,
                    "horizon=%d\nshake=%d\nvignette=%d\nhud_dist=%d\nhud_size=%d\nhud_height=%d\neye_height=%d\nwide_view=%d\n"
                    "accel=%d\nbrake=%d\nsteer_curve=%d\nsteer_dead=%d\nsteer_range=%d\ntrig_point=%d\nrumble=%d\nadaptive=%d\n",
                    horizon, shake, vignette, hud_dist, hud_size, hud_height, eye_height, wide_view, c.accel, c.brake,
                    c.steer_curve, c.steer_dead, c.steer_range, c.trig_point, c.rumble, c.adaptive);
            fprintf(f, "world_scale=%d\nmirror3d=%d\n", world_scale, mirror3d);
            fclose(f);
        }
    }
};
VrOptions g_vr_opts;
void vr_options_load() { g_vr_opts.load(); }  // the desktop game uses the same control settings

// Comfort: how a captured frame (scene space = the game camera's, metres) is placed in the car's frame (the room).
// The camera looked where the head looked (cam_yaw / cam_pitch stamps); the car's pitch / roll (game_cam[4], [5],
// stored by the game module) are taken out by the horizon option (level_k) and the shake filter (shake_rp: the
// quick part of pitch / roll, radians, from the frontend's filter).
struct Attitude { float pitch = 0, roll = 0, heading = 0; bool valid = false; };
Attitude frame_attitude(const CapFrame &fr) {
    Attitude a;
    if (!fr.game_cam_valid || fr.game_cam[7] != 1) return a;
    const float k = 6.2831853f / 65536.0f;
    a.pitch = fr.game_cam[4] * k, a.roll = fr.game_cam[5] * k, a.heading = fr.game_cam[6] * k;
    a.valid = true;
    return a;
}
Mat4 vr_scene_to_car(const CapFrame &fr, float level_k, float shake_pitch, float shake_roll) {
    const float k = 6.2831853f / 65536.0f;
    Mat4 cam = mat_mul(mat_rot_y(-fr.cam_yaw * k), mat_rot_x(fr.cam_pitch * k));
    Attitude a = frame_attitude(fr);
    if (!a.valid) return cam;
    // what is taken out of the car's attitude: the levelled part plus the quick bumps of the rest
    float p = level_k * a.pitch + (1 - level_k) * shake_pitch, r = level_k * a.roll + (1 - level_k) * shake_roll;
    // car nose up by p: the world appears tilted down -> turn the scene up by p; right side down by r: the world
    // appears rolled to the left (counter-clockwise) -> turn it back clockwise (about the view axis, -z forward)
    return mat_mul(mat_mul(mat_rot_x(p), mat_rot_z(-r)), cam);
}

namespace {

void fail(const char *what, XrResult r = XR_SUCCESS) {
    char buf[512];
    snprintf(buf, sizeof buf, "OpenXR error: %s (XrResult %d)", what, (int)r);
    logf("%s", buf);
    fprintf(stderr, "%s\n", buf);
    MessageBoxA(nullptr, buf, GAME_TITLE, MB_OK | MB_ICONERROR);
}

#define XRCHECK(call)                       \
    do {                                    \
        XrResult _r = (call);               \
        if (XR_FAILED(_r)) {                \
            fail(#call, _r);                \
            return 1;                       \
        }                                   \
    } while (0)

Mat4 mul(const Mat4 &a, const Mat4 &b) { return mat_mul(a, b); }
Mat4 identity() { return mat_identity(); }
Mat4 projection(const XrFovf &fov, float n, float f) {
    return mat_frustum_rz(tanf(fov.angleLeft), tanf(fov.angleRight), tanf(fov.angleDown), tanf(fov.angleUp), n, f);
}
Mat4 pose_matrix(const XrPosef &p) {
    return mat_pose(p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w, p.position.x, p.position.y,
                    p.position.z);
}
Mat4 view_from_pose(const XrPosef &p) { return mat_rigid_inverse(pose_matrix(p)); }

constexpr float NEAR_M = 0.05f, FAR_M = 4000.0f;  // the panorama cylinder is 900 m away (x the world scale, up to 2)

// ---------------------------------------------------------------- D3D11 resources
ID3D11Device *dev;
ID3D11DeviceContext *ctx;
ID3D11VertexShader *vs;
ID3D11PixelShader *ps;
ID3D11Buffer *cbuf;
ID3D11SamplerState *sampler;
ID3D11RasterizerState *raster;
ID3D11BlendState *bs_none, *bs_alpha;
ID3D11DepthStencilState *ds_off;
ID3D11DepthStencilState *ds_mask;  // mirror window: stencil := 1, depth := the viewport's (0 = far), no colour
ID3D11BlendState *bs_nocolor;
ID3D11Texture2D *game_tex;
ID3D11ShaderResourceView *game_srv;
ID3D11ShaderResourceView *vignette_srv;
int game_w = 0, game_h = 0;
bool srgb = false;

const char *shader_src = R"(
cbuffer C : register(b0) { row_major float4x4 mvp; float4 uvr; float4 tint; };
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint id : SV_VertexID) {
    float2 c[6] = { float2(-1,-1), float2(-1,1), float2(1,1), float2(-1,-1), float2(1,1), float2(1,-1) };
    VSOut o;
    o.pos = mul(mvp, float4(c[id], 0, 1));
    o.uv = uvr.xy + float2(c[id].x * 0.5 + 0.5, 0.5 - c[id].y * 0.5) * uvr.zw;
    return o;
}
float4 ps_main(VSOut i) : SV_Target { return tex.Sample(smp, i.uv) * tint; }
)";

bool create_pipeline() {
    ID3DBlob *vsb = nullptr, *psb = nullptr, *err = nullptr;
    if (FAILED(D3DCompile(shader_src, strlen(shader_src), nullptr, nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb,
                          &err)))
        return false;
    if (FAILED(D3DCompile(shader_src, strlen(shader_src), nullptr, nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb,
                          &err)))
        return false;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sizeof(Mat4) + 32;
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &cbuf);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sd, &sampler);
    D3D11_RASTERIZER_DESC rd = {};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    dev->CreateRasterizerState(&rd, &raster);
    D3D11_BLEND_DESC bld = {};
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bld, &bs_none);
    auto &rt = bld.RenderTarget[0];
    rt.BlendEnable = TRUE;
    rt.SrcBlend = D3D11_BLEND_SRC_ALPHA;
    rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOp = D3D11_BLEND_OP_ADD;
    rt.SrcBlendAlpha = D3D11_BLEND_ONE;
    rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    dev->CreateBlendState(&bld, &bs_alpha);
    D3D11_DEPTH_STENCIL_DESC dsd = {};
    dev->CreateDepthStencilState(&dsd, &ds_off);
    {
        D3D11_DEPTH_STENCIL_DESC md = {};
        md.DepthEnable = TRUE;
        md.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
        md.DepthFunc = D3D11_COMPARISON_ALWAYS;
        md.StencilEnable = TRUE;
        md.StencilReadMask = md.StencilWriteMask = 0xff;
        md.FrontFace.StencilFunc = md.BackFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
        md.FrontFace.StencilPassOp = md.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
        md.FrontFace.StencilFailOp = md.BackFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
        md.FrontFace.StencilDepthFailOp = md.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
        dev->CreateDepthStencilState(&md, &ds_mask);
        D3D11_BLEND_DESC nb = {};
        nb.RenderTarget[0].RenderTargetWriteMask = 0;
        dev->CreateBlendState(&nb, &bs_nocolor);
    }
    // vignette: black, transparent in the middle, opaque towards the edges (a view effect, not an object)
    const int VS = 256;
    std::vector<u32> px(VS * VS);
    for (int y = 0; y < VS; y++)
        for (int x = 0; x < VS; x++) {
            float dx = (x + 0.5f) / VS * 2 - 1, dy = (y + 0.5f) / VS * 2 - 1;
            float r = std::sqrt(dx * dx + dy * dy);
            float a = std::clamp((r - 0.45f) / 0.55f, 0.0f, 1.0f);
            a = a * a * (3 - 2 * a);
            px[y * VS + x] = (u32)(a * 255) << 24;
        }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = td.Height = VS;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA sub = {px.data(), VS * 4, 0};
    ID3D11Texture2D *vt = nullptr;
    if (SUCCEEDED(dev->CreateTexture2D(&td, &sub, &vt))) dev->CreateShaderResourceView(vt, nullptr, &vignette_srv);
    return true;
}

void draw_quad_uv(const Mat4 &mvp, ID3D11ShaderResourceView *srv, bool alpha, float u0, float v0, float u1, float v1,
                  float tint_a = 1.0f) {
    struct { Mat4 m; float uv[4]; float tint[4]; } cb = {mvp, {u0, v0, u1 - u0, v1 - v0}, {1, 1, 1, tint_a}};
    ctx->UpdateSubresource(cbuf, 0, nullptr, &cb, 0, 0);
    ctx->RSSetState(raster);
    ctx->OMSetBlendState(alpha ? bs_alpha : bs_none, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_off, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &sampler);
    ctx->Draw(6, 0);
    ctx->OMSetBlendState(bs_none, nullptr, 0xffffffff);
}
// The mirror's window: stencil 1 and depth "far" inside the quad (the 3D mirror scene then draws there over everything)
void draw_mask(const Mat4 &mvp, ID3D11ShaderResourceView *srv, float vw, float vh) {
    struct { Mat4 m; float uv[4]; float tint[4]; } cb = {mvp, {0, 0, 1, 1}, {1, 1, 1, 1}};
    ctx->UpdateSubresource(cbuf, 0, nullptr, &cb, 0, 0);
    D3D11_VIEWPORT vp = {0, 0, vw, vh, 0, 0};  // depth range 0..0: writes "far" (reversed depth)
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetState(raster);
    ctx->OMSetBlendState(bs_nocolor, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_mask, 1);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &cbuf);
    ctx->PSSetShaderResources(0, 1, &srv);
    ctx->PSSetSamplers(0, 1, &sampler);
    ctx->Draw(6, 0);
    vp.MaxDepth = 1;
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetBlendState(bs_none, nullptr, 0xffffffff);
    ctx->OMSetDepthStencilState(ds_off, 0);
}

void draw_quad(const Mat4 &mvp, ID3D11ShaderResourceView *srv, bool alpha, float a = 1.0f) {
    draw_quad_uv(mvp, srv, alpha, 0, 0, 1, 1, a);
}

void upload_game_frame() {
    std::vector<u32> px;
    int w, h;
    frontend_get_frame(px, w, h);
    if (w != game_w || h != game_h) {
        if (game_srv) game_srv->Release();
        if (game_tex) game_tex->Release();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dev->CreateTexture2D(&td, nullptr, &game_tex);
        dev->CreateShaderResourceView(game_tex, nullptr, &game_srv);
        game_w = w;
        game_h = h;
    }
    ctx->UpdateSubresource(game_tex, 0, nullptr, px.data(), w * 4, 0);
}

float wrap_pi(float a) {
    while (a > 3.14159265f) a -= 6.2831853f;
    while (a < -3.14159265f) a += 6.2831853f;
    return a;
}

// A render target saved to a BMP (the VR picture of a "Save state for analysis"), shrunk by 'down' (box filter)
bool save_texture_bmp(ID3D11Texture2D *tex, const std::string &path, int down) {
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    sd.ArraySize = sd.MipLevels = 1;
    sd.SampleDesc.Count = 1;
    ID3D11Texture2D *st = nullptr;
    if (FAILED(dev->CreateTexture2D(&sd, nullptr, &st))) return false;
    ctx->CopySubresourceRegion(st, 0, 0, 0, 0, tex, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { st->Release(); return false; }
    bool bgra = td.Format == DXGI_FORMAT_B8G8R8A8_UNORM || td.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    int w = (int)td.Width / down, h = (int)td.Height / down, row = w * 3, pad = (4 - row % 4) % 4;
    FILE *f = fopen(path.c_str(), "wb");
    if (f) {
        uint32_t size = 54 + (row + pad) * h, off = 54, ihs = 40, planes_bpp = 1 | (24 << 16);
        uint8_t hdr[54] = {'B', 'M'};
        memcpy(hdr + 2, &size, 4), memcpy(hdr + 10, &off, 4), memcpy(hdr + 14, &ihs, 4);
        memcpy(hdr + 18, &w, 4), memcpy(hdr + 22, &h, 4), memcpy(hdr + 26, &planes_bpp, 4);
        fwrite(hdr, 1, 54, f);
        std::vector<uint8_t> line(row + pad, 0);
        for (int y = h - 1; y >= 0; y--) {
            for (int x = 0; x < w; x++) {
                int acc[3] = {0, 0, 0};
                for (int dy = 0; dy < down; dy++)
                    for (int dx = 0; dx < down; dx++) {
                        const uint8_t *p = (const uint8_t *)m.pData + (size_t)(y * down + dy) * m.RowPitch + (size_t)(x * down + dx) * 4;
                        acc[0] += p[bgra ? 2 : 0], acc[1] += p[1], acc[2] += p[bgra ? 0 : 2];
                    }
                int n = down * down;
                line[x * 3 + 0] = (uint8_t)(acc[2] / n), line[x * 3 + 1] = (uint8_t)(acc[1] / n), line[x * 3 + 2] = (uint8_t)(acc[0] / n);
            }
            fwrite(line.data(), 1, row + pad, f);
        }
        fclose(f);
    }
    ctx->Unmap(st, 0);
    st->Release();
    return f != nullptr;
}

// ---------------------------------------------------------------- text panel (GDI into a texture)
struct TextPanel {
    int w = 0, h = 0;
    ID3D11Texture2D *tex = nullptr;
    ID3D11ShaderResourceView *srv = nullptr;
    std::string shown;
    // lines: '\t' splits a label from its value; a line starting with '>' is highlighted; '#' = title; '~' = hint
    void render(const std::vector<std::string> &lines, int pw, int ph) {
        std::string key;
        for (auto &l : lines) key += l + "\n";
        if (srv && key == shown && pw == w && ph == h) return;
        shown = key;
        if (!tex || pw != w || ph != h) {
            if (srv) srv->Release(), srv = nullptr;
            if (tex) tex->Release(), tex = nullptr;
            w = pw, h = ph;
            D3D11_TEXTURE2D_DESC td = {};
            td.Width = w;
            td.Height = h;
            td.MipLevels = td.ArraySize = 1;
            td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex))) return;
            dev->CreateShaderResourceView(tex, nullptr, &srv);
        }
        BITMAPINFO bi = {};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -h;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        void *bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        HGDIOBJ old = SelectObject(dc, bmp);
        RECT all = {0, 0, w, h};
        HBRUSH bg = CreateSolidBrush(RGB(18, 24, 20));
        FillRect(dc, &all, bg);
        DeleteObject(bg);
        RECT frame = {4, 4, w - 4, h - 4};
        HBRUSH green = CreateSolidBrush(RGB(40, 150, 70));
        FrameRect(dc, &frame, green);
        DeleteObject(green);
        int lh = h / (int)std::max<size_t>(lines.size() + 1, 1);
        HFONT font = CreateFontA(-(lh * 6 / 10), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY,
                                 0, "Segoe UI");
        HGDIOBJ oldf = SelectObject(dc, font);
        SetBkMode(dc, TRANSPARENT);
        for (size_t i = 0; i < lines.size(); i++) {
            std::string l = lines[i];
            bool hi = !l.empty() && l[0] == '>', title = !l.empty() && l[0] == '#', hint = !l.empty() && l[0] == '~';
            if (hi || title || hint) l = l.substr(1);
            int y = (int)(lh / 2 + i * lh);
            if (hi) {
                RECT bar = {14, y, w - 14, y + lh};
                HBRUSH b = CreateSolidBrush(RGB(30, 90, 45));
                FillRect(dc, &bar, b);
                DeleteObject(b);
            }
            SetTextColor(dc, title ? RGB(250, 215, 40) : hint ? RGB(150, 160, 150) : hi ? RGB(255, 255, 255) : RGB(200, 205, 200));
            size_t tab = l.find('\t');
            RECT r = {30, y, w - 30, y + lh};
            if (title || hint) {
                DrawTextA(dc, l.c_str(), -1, &r, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            } else {
                DrawTextA(dc, l.substr(0, tab).c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
                if (tab != std::string::npos) {
                    SetTextColor(dc, hi ? RGB(255, 230, 120) : RGB(220, 190, 90));
                    DrawTextA(dc, l.substr(tab + 1).c_str(), -1, &r, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
                }
            }
        }
        GdiFlush();
        uint8_t *p = (uint8_t *)bits;
        for (int i = 0; i < w * h; i++) p[i * 4 + 3] = 255;
        ctx->UpdateSubresource(tex, 0, nullptr, bits, w * 4, 0);
        SelectObject(dc, oldf);
        DeleteObject(font);
        SelectObject(dc, old);
        DeleteObject(bmp);
        DeleteDC(dc);
    }
};

// The VR Options menu: its lines and what left / right does on each
struct OptItem {
    const char *label;
    int *value;
    int hi;
    std::vector<const char *> names;
};
std::vector<OptItem> option_items() {
    game::Controls &c = game::controls();
    VrOptions &o = g_vr_opts;
    return {
        {"Horizon", &o.horizon, 2, {"follow the car", "half level", "level"}},
        {"Shake filter", &o.shake, 2, {"off", "light", "strong"}},
        {"Vignette in fast turns", &o.vignette, 2, {"off", "light", "strong"}},
        {"HUD distance", &o.hud_dist, 2, {"near", "normal", "far"}},
        {"HUD size", &o.hud_size, 2, {"small", "normal", "large"}},
        {"HUD height", &o.hud_height, 4, {"very low", "low", "eye level", "high", "very high"}},
        {"Seat height", &o.eye_height, 5, {"-15 cm", "-10 cm", "-5 cm", "as the game", "+5 cm", "+10 cm"}},
        {"World scale", &o.world_scale, 13,
         {"100% (measured)", "105%", "110%", "115%", "120%", "125%", "130%", "140%", "150%", "160%", "170%", "180%", "190%",
          "200%"}},
        {"Field of view", &o.wide_view, 1, {"original (edges empty)", "wide"}},
        {"Rear-view mirror", &o.mirror3d, 1, {"flat", "3D"}},
        {"Accelerator", &c.accel, 1, {"R2 (or Cross)", "Cross"}},
        {"Brake", &c.brake, 1, {"L2 (or Square)", "Square"}},
        {"Trigger press point", &c.trig_point, 2, {"light", "normal", "deep"}},
        {"Steering response", &c.steer_curve, 2, {"linear", "progressive", "very progressive"}},
        {"Steering dead zone", &c.steer_dead, 2, {"none", "small", "large"}},
        {"Full lock at", &c.steer_range, 2, {"full stick", "80% stick", "65% stick"}},
        {"Vibration", &c.rumble, 2, {"off", "light", "full"}},
        {"Trigger resistance (DualSense)", &c.adaptive, 2, {"off", "light", "strong"}},
    };
}

// ---------------------------------------------------------------- desktop window (for videos)
// 16:9, 80% of the usable desktop height, its own view from the head as wide as both eyes together. Closing it ends
// the game. RDEVR_NO_WINDOW=1: none.
bool g_mirror_closed = false;
LRESULT CALLBACK mirror_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_CLOSE) { g_mirror_closed = true; return 0; }
    return DefWindowProcA(w, m, wp, lp);
}
struct Mirror {
    HWND wnd = nullptr;
    IDXGISwapChain1 *sc = nullptr;
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11DepthStencilView *dsv = nullptr;
    int w = 0, h = 0;
    bool srgb = false;
    bool ready() const { return sc && rtv; }
    bool create(ID3D11Device *d, IDXGIFactory1 *f1, bool srgb_rtv) {
        srgb = srgb_rtv;
        WNDCLASSA wc = {};
        wc.lpfnWndProc = mirror_proc;
        wc.hInstance = GetModuleHandleA(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        wc.lpszClassName = "rdevr_mirror";
        RegisterClassA(&wc);
        RECT work;
        SystemParametersInfoA(SPI_GETWORKAREA, 0, &work, 0);
        int uw = work.right - work.left, uh = work.bottom - work.top;
        int ch = uh * 8 / 10, cw = std::min(uw * 9 / 10, ch * 16 / 9);
        ch = cw * 9 / 16;
        DWORD style = WS_OVERLAPPEDWINDOW;
        RECT r = {0, 0, cw, ch};
        AdjustWindowRect(&r, style, FALSE);
        int ww = r.right - r.left, wh = r.bottom - r.top;
        wnd = CreateWindowA("rdevr_mirror", GAME_TITLE, style, work.left + (uw - ww) / 2, work.top + (uh - wh) / 2, ww, wh,
                            nullptr, nullptr, wc.hInstance, nullptr);
        if (!wnd) return false;
        IDXGIFactory2 *f2 = nullptr;
        if (FAILED(f1->QueryInterface(__uuidof(IDXGIFactory2), (void **)&f2))) return false;
        DXGI_SWAP_CHAIN_DESC1 sd = {};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = 2;
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        HRESULT hr = f2->CreateSwapChainForHwnd(d, wnd, &sd, nullptr, nullptr, &sc);
        f2->Release();
        if (FAILED(hr)) { sc = nullptr; return false; }
        ShowWindow(wnd, SW_SHOWNORMAL);
        fit(d);
        return ready();
    }
    void fit(ID3D11Device *d) {
        RECT r;
        GetClientRect(wnd, &r);
        int nw = std::max(1, (int)(r.right - r.left)), nh = std::max(1, (int)(r.bottom - r.top));
        if (rtv && nw == w && nh == h) return;
        if (rtv) rtv->Release(), rtv = nullptr;
        if (dsv) dsv->Release(), dsv = nullptr;
        if (FAILED(sc->ResizeBuffers(0, nw, nh, DXGI_FORMAT_UNKNOWN, 0))) return;
        w = nw, h = nh;
        ID3D11Texture2D *back = nullptr;
        if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back))) return;
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        d->CreateRenderTargetView(back, &rd, &rtv);
        back->Release();
        D3D11_TEXTURE2D_DESC dd = {};
        dd.Width = w;
        dd.Height = h;
        dd.MipLevels = dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;  // depth + stencil (the mirror window)
        dd.SampleDesc.Count = 1;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D *dtex = nullptr;
        if (SUCCEEDED(d->CreateTexture2D(&dd, nullptr, &dtex))) {
            d->CreateDepthStencilView(dtex, nullptr, &dsv);
            dtex->Release();
        }
    }
};

struct SwapImage {
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
};
struct EyeSwap {
    XrSwapchain sc;
    int w, h;
    std::vector<SwapImage> imgs;
    ID3D11DepthStencilView *dsv = nullptr;
};

// ---------------------------------------------------------------- motion controllers (fallback when no pad)
// When no pad is connected the VR controllers are read as one (gamepad::set_fallback), with the same mapping as the
// DualSense: left stick = steering (and the D-pad in menus), right trigger = accelerator, left trigger = brake,
// right / left grip = gear up / down, A / B (Cross / Circle on PS VR2) = Cross / Circle, X / Y (Square / Triangle) =
// Square / Triangle (change view), left stick click (short) or left menu = Start (pause), hold the left stick click =
// VR Options, hold the right
// stick click = recentre. The game's vibration goes to both controllers.
struct MotionPad {
    XrActionSet set = XR_NULL_HANDLE;
    XrAction stick[2], trigger[2], grip[2], click[2], btn_a, btn_b, btn_x, btn_y, menu, haptic;
    XrPath hand[2];
    bool ok = false;
    bool grip_on[2] = {false, false}, dir_on[4] = {false, false, false, false};
    // left stick click: a short click = Start (sent for a moment on release), held = VR Options (frontend's hold)
    bool lclick_was = false;
    std::chrono::steady_clock::time_point lclick_down, start_until, lclick_up;

    XrAction make(XrInstance inst, const char *name, const char *loc, XrActionType type, bool both) {
        XrActionCreateInfo ai = {XR_TYPE_ACTION_CREATE_INFO};
        ai.actionType = type;
        strcpy(ai.actionName, name);
        strcpy(ai.localizedActionName, loc);
        if (both) ai.countSubactionPaths = 2, ai.subactionPaths = hand;
        XrAction a = XR_NULL_HANDLE;
        xrCreateAction(set, &ai, &a);
        return a;
    }
    bool create(XrInstance inst, XrSession sess) {
        XrActionSetCreateInfo si = {XR_TYPE_ACTION_SET_CREATE_INFO};
        strcpy(si.actionSetName, "driving");
        strcpy(si.localizedActionSetName, "Driving");
        if (XR_FAILED(xrCreateActionSet(inst, &si, &set))) return false;
        xrStringToPath(inst, "/user/hand/left", &hand[0]);
        xrStringToPath(inst, "/user/hand/right", &hand[1]);
        const char *side[2] = {"left", "right"};
        for (int h = 0; h < 2; h++) {
            char n[64], l[64];
            snprintf(n, sizeof n, "stick_%s", side[h]), snprintf(l, sizeof l, "Stick %s", side[h]);
            stick[h] = make(inst, n, l, XR_ACTION_TYPE_VECTOR2F_INPUT, false);
            snprintf(n, sizeof n, "trigger_%s", side[h]), snprintf(l, sizeof l, "Trigger %s", side[h]);
            trigger[h] = make(inst, n, l, XR_ACTION_TYPE_FLOAT_INPUT, false);
            snprintf(n, sizeof n, "grip_%s", side[h]), snprintf(l, sizeof l, "Grip %s", side[h]);
            grip[h] = make(inst, n, l, XR_ACTION_TYPE_FLOAT_INPUT, false);
            snprintf(n, sizeof n, "stickclick_%s", side[h]), snprintf(l, sizeof l, "Stick click %s", side[h]);
            click[h] = make(inst, n, l, XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        }
        btn_a = make(inst, "button_a", "Cross / A", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        btn_b = make(inst, "button_b", "Circle / B", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        btn_x = make(inst, "button_x", "Square / X", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        btn_y = make(inst, "button_y", "Triangle / Y", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        menu = make(inst, "pause", "Pause (Start)", XR_ACTION_TYPE_BOOLEAN_INPUT, false);
        haptic = make(inst, "vibration", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT, true);
        auto suggest = [&](const char *profile, std::vector<std::pair<XrAction, const char *>> b) {
            std::vector<XrActionSuggestedBinding> v;
            for (auto &p : b) {
                XrPath path;
                if (XR_SUCCEEDED(xrStringToPath(inst, p.second, &path))) v.push_back({p.first, path});
            }
            XrPath prof;
            xrStringToPath(inst, profile, &prof);
            XrInteractionProfileSuggestedBinding sb = {XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            sb.interactionProfile = prof;
            sb.countSuggestedBindings = (uint32_t)v.size();
            sb.suggestedBindings = v.data();
            XrResult r = xrSuggestInteractionProfileBindings(inst, &sb);
            logf("VR controllers: bindings for %s: %d", profile, (int)r);
        };
        suggest("/interaction_profiles/oculus/touch_controller",
                {{stick[0], "/user/hand/left/input/thumbstick"}, {stick[1], "/user/hand/right/input/thumbstick"},
                 {trigger[0], "/user/hand/left/input/trigger/value"}, {trigger[1], "/user/hand/right/input/trigger/value"},
                 {grip[0], "/user/hand/left/input/squeeze/value"}, {grip[1], "/user/hand/right/input/squeeze/value"},
                 {click[0], "/user/hand/left/input/thumbstick/click"}, {click[1], "/user/hand/right/input/thumbstick/click"},
                 {btn_a, "/user/hand/right/input/a/click"}, {btn_b, "/user/hand/right/input/b/click"},
                 {btn_x, "/user/hand/left/input/x/click"}, {btn_y, "/user/hand/left/input/y/click"},
                 {menu, "/user/hand/left/input/menu/click"},
                 {haptic, "/user/hand/left/output/haptic"}, {haptic, "/user/hand/right/output/haptic"}});
        suggest("/interaction_profiles/valve/index_controller",
                {{stick[0], "/user/hand/left/input/thumbstick"}, {stick[1], "/user/hand/right/input/thumbstick"},
                 {trigger[0], "/user/hand/left/input/trigger/value"}, {trigger[1], "/user/hand/right/input/trigger/value"},
                 {grip[0], "/user/hand/left/input/squeeze/value"}, {grip[1], "/user/hand/right/input/squeeze/value"},
                 {click[0], "/user/hand/left/input/thumbstick/click"}, {click[1], "/user/hand/right/input/thumbstick/click"},
                 {btn_a, "/user/hand/right/input/a/click"}, {btn_b, "/user/hand/right/input/b/click"},
                 {btn_x, "/user/hand/left/input/a/click"}, {btn_y, "/user/hand/left/input/b/click"},
                 {menu, "/user/hand/left/input/trackpad/force"},
                 {haptic, "/user/hand/left/output/haptic"}, {haptic, "/user/hand/right/output/haptic"}});
        suggest("/interaction_profiles/htc/vive_controller",
                {{stick[0], "/user/hand/left/input/trackpad"}, {stick[1], "/user/hand/right/input/trackpad"},
                 {trigger[0], "/user/hand/left/input/trigger/value"}, {trigger[1], "/user/hand/right/input/trigger/value"},
                 {grip[0], "/user/hand/left/input/squeeze/click"}, {grip[1], "/user/hand/right/input/squeeze/click"},
                 {click[0], "/user/hand/left/input/trackpad/click"}, {click[1], "/user/hand/right/input/trackpad/click"},
                 {menu, "/user/hand/left/input/menu/click"}, {btn_y, "/user/hand/right/input/menu/click"},
                 {haptic, "/user/hand/left/output/haptic"}, {haptic, "/user/hand/right/output/haptic"}});
        suggest("/interaction_profiles/khr/simple_controller",
                {{btn_a, "/user/hand/right/input/select/click"}, {menu, "/user/hand/left/input/menu/click"},
                 {btn_b, "/user/hand/right/input/menu/click"},
                 {haptic, "/user/hand/left/output/haptic"}, {haptic, "/user/hand/right/output/haptic"}});
        XrSessionActionSetsAttachInfo at = {XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        at.countActionSets = 1;
        at.actionSets = &set;
        ok = XR_SUCCEEDED(xrAttachSessionActionSets(sess, &at));
        logf("VR controllers: actions %s", ok ? "ready" : "NOT attached");
        return ok;
    }
    float f(XrSession s, XrAction a) {
        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = a;
        XrActionStateFloat st = {XR_TYPE_ACTION_STATE_FLOAT};
        return XR_SUCCEEDED(xrGetActionStateFloat(s, &gi, &st)) && st.isActive ? st.currentState : 0.0f;
    }
    bool b(XrSession s, XrAction a) {
        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = a;
        XrActionStateBoolean st = {XR_TYPE_ACTION_STATE_BOOLEAN};
        return XR_SUCCEEDED(xrGetActionStateBoolean(s, &gi, &st)) && st.isActive && st.currentState;
    }
    bool v2(XrSession s, XrAction a, float &x, float &y) {
        XrActionStateGetInfo gi = {XR_TYPE_ACTION_STATE_GET_INFO};
        gi.action = a;
        XrActionStateVector2f st = {XR_TYPE_ACTION_STATE_VECTOR2F};
        x = y = 0;
        if (XR_FAILED(xrGetActionStateVector2f(s, &gi, &st)) || !st.isActive) return false;
        x = st.currentState.x, y = st.currentState.y;
        return true;
    }
    // read them (after xrSyncActions) into a pad state; false if no controller is active
    bool read(XrSession s, gamepad::State &g) {
        if (!ok) return false;
        XrActiveActionSet as = {set, XR_NULL_PATH};
        XrActionsSyncInfo si = {XR_TYPE_ACTIONS_SYNC_INFO};
        si.countActiveActionSets = 1;
        si.activeActionSets = &as;
        if (XR_FAILED(xrSyncActions(s, &si))) return false;
        g = gamepad::State();
        g.kind = gamepad::MOTION;
        bool any = v2(s, stick[0], g.lx, g.ly);
        float rx, ry;
        any |= v2(s, stick[1], rx, ry);
        g.rx = rx, g.ry = ry;
        g.l2 = f(s, trigger[0]), g.r2 = f(s, trigger[1]);
        float gl = f(s, grip[0]), gr = f(s, grip[1]);
        grip_on[0] = grip_on[0] ? gl > 0.45f : gl > 0.65f;  // hysteresis (a half squeeze is neither)
        grip_on[1] = grip_on[1] ? gr > 0.45f : gr > 0.65f;
        g.l1 = grip_on[0], g.r1 = grip_on[1];
        g.l3 = b(s, click[0]), g.r3 = b(s, click[1]);
        auto now = std::chrono::steady_clock::now();
        if (g.l3 && !lclick_was) lclick_down = now;
        if (!g.l3 && lclick_was && now - lclick_down < std::chrono::milliseconds(450))
            start_until = now + std::chrono::milliseconds(150), logf("VR controllers: left stick click -> Start");
        if (!g.l3 && lclick_was) lclick_up = now;
        lclick_was = g.l3;
        g.create = g.l3;  // held 0.7 s: VR Options
        g.cross = b(s, btn_a), g.circle = b(s, btn_b), g.square = b(s, btn_x), g.triangle = b(s, btn_y);
        g.options = b(s, menu) || now < start_until;  // Start: the left menu button or a short left stick click
        // the left stick also works the D-pad (menus), with hysteresis; not while it is being clicked (and just after):
        // pressing it nudges it, and in the pause menu the cursor moved to RESTART, where Start restarts the race
        float d[4] = {g.ly, -g.ly, -g.lx, g.lx};  // up, down, left, right
        bool clicking = g.l3 || now - lclick_up < std::chrono::milliseconds(400);
        for (int i = 0; i < 4; i++) dir_on[i] = !clicking && (dir_on[i] ? d[i] > 0.6f : d[i] > 0.85f);
        g.up = dir_on[0], g.down = dir_on[1], g.left = dir_on[2], g.right = dir_on[3];
        return any;
    }
    void vibrate(XrSession s, float amp) {
        if (!ok) return;
        for (int h = 0; h < 2; h++) {
            XrHapticActionInfo hi = {XR_TYPE_HAPTIC_ACTION_INFO};
            hi.action = haptic;
            hi.subactionPath = hand[h];
            if (amp <= 0.01f) {
                xrStopHapticFeedback(s, &hi);
                continue;
            }
            XrHapticVibration v = {XR_TYPE_HAPTIC_VIBRATION};
            v.amplitude = std::min(1.0f, amp);
            v.duration = 60000000;  // 60 ms, renewed each frame while the game's motors run
            v.frequency = XR_FREQUENCY_UNSPECIFIED;
            xrApplyHapticFeedback(s, &hi, (XrHapticBaseHeader *)&v);
        }
    }
};

// A button held for a while (VR Options, recentre): fires once per hold
struct Hold {
    std::chrono::steady_clock::time_point since;
    bool down = false, fired = false;
    bool step(bool pressed, double secs = 0.7) {
        auto now = std::chrono::steady_clock::now();
        if (!pressed) { down = fired = false; return false; }
        if (!down) { down = true; since = now; }
        if (!fired && std::chrono::duration<double>(now - since).count() >= secs) { fired = true; return true; }
        return false;
    }
};

// Edge of a pad button / stick direction (menu navigation), with auto-repeat
struct Edge {
    bool was = false;
    std::chrono::steady_clock::time_point next;
    bool step(bool now_pressed, bool repeat = false) {
        auto t = std::chrono::steady_clock::now();
        bool fire = false;
        if (now_pressed && !was) { fire = true; next = t + std::chrono::milliseconds(400); }
        else if (now_pressed && repeat && t >= next) { fire = true; next = t + std::chrono::milliseconds(120); }
        was = now_pressed;
        return fire;
    }
};

}  // namespace

int vr_main(int, char **) {
    g_vr_opts.load();
    // ---- instance
    const char *exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo ci = {XR_TYPE_INSTANCE_CREATE_INFO};
    strcpy(ci.applicationInfo.applicationName, GAME_TITLE);
    ci.applicationInfo.applicationVersion = 1;
    strcpy(ci.applicationInfo.engineName, "psxvr");
    ci.applicationInfo.apiVersion = XR_API_VERSION_1_0;
    ci.enabledExtensionCount = 1;
    ci.enabledExtensionNames = exts;
    XrInstance inst;
    XRCHECK(xrCreateInstance(&ci, &inst));
    {
        XrInstanceProperties ip = {XR_TYPE_INSTANCE_PROPERTIES};
        xrGetInstanceProperties(inst, &ip);
        logf("OpenXR runtime: %s %u.%u.%u", ip.runtimeName, XR_VERSION_MAJOR(ip.runtimeVersion),
             XR_VERSION_MINOR(ip.runtimeVersion), XR_VERSION_PATCH(ip.runtimeVersion));
    }
    XrSystemGetInfo sgi = {XR_TYPE_SYSTEM_GET_INFO};
    sgi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId sys;
    XRCHECK(xrGetSystem(inst, &sgi, &sys));

    // ---- D3D11 device on the headset's adapter
    PFN_xrGetD3D11GraphicsRequirementsKHR getReq = nullptr;
    XRCHECK(xrGetInstanceProcAddr(inst, "xrGetD3D11GraphicsRequirementsKHR", (PFN_xrVoidFunction *)&getReq));
    XrGraphicsRequirementsD3D11KHR req = {XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
    XRCHECK(getReq(inst, sys, &req));
    IDXGIFactory1 *factory;
    CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void **)&factory);
    IDXGIAdapter1 *adapter = nullptr, *a;
    for (UINT i = 0; factory->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d;
        a->GetDesc1(&d);
        if (memcmp(&d.AdapterLuid, &req.adapterLuid, sizeof(LUID)) == 0) { adapter = a; break; }
        a->Release();
    }
    D3D_FEATURE_LEVEL fl = std::max(req.minFeatureLevel, D3D_FEATURE_LEVEL_11_0);
    if (FAILED(D3D11CreateDevice(adapter, adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                 &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        fail("D3D11CreateDevice");
        return 1;
    }

    // ---- session
    XrGraphicsBindingD3D11KHR gb = {XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
    gb.device = dev;
    XrSessionCreateInfo sci = {XR_TYPE_SESSION_CREATE_INFO};
    sci.next = &gb;
    sci.systemId = sys;
    XrSession sess;
    XRCHECK(xrCreateSession(inst, &sci, &sess));

    XrReferenceSpaceCreateInfo rs = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    rs.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    rs.poseInReferenceSpace.orientation.w = 1;
    XrSpace space;
    XRCHECK(xrCreateReferenceSpace(sess, &rs, &space));
    MotionPad motion;  // the VR controllers, used as the pad when no pad is connected
    motion.create(inst, sess);

    // ---- swapchains
    uint32_t nfmt;
    xrEnumerateSwapchainFormats(sess, 0, &nfmt, nullptr);
    std::vector<int64_t> fmts(nfmt);
    xrEnumerateSwapchainFormats(sess, nfmt, &nfmt, fmts.data());
    int64_t fmt = fmts.empty() ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : fmts[0];
    for (int64_t f : fmts)
        if (f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) { fmt = f; break; }
    srgb = fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;

    uint32_t nviews;
    xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &nviews, nullptr);
    std::vector<XrViewConfigurationView> vcv(nviews, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(inst, sys, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, nviews, &nviews, vcv.data());
    std::vector<EyeSwap> eyes(nviews);
    for (uint32_t e = 0; e < nviews; e++) {
        XrSwapchainCreateInfo sc = {XR_TYPE_SWAPCHAIN_CREATE_INFO};
        sc.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        sc.format = fmt;
        sc.sampleCount = 1;
        sc.width = vcv[e].recommendedImageRectWidth;
        sc.height = vcv[e].recommendedImageRectHeight;
        sc.faceCount = sc.arraySize = sc.mipCount = 1;
        XRCHECK(xrCreateSwapchain(sess, &sc, &eyes[e].sc));
        eyes[e].w = sc.width;
        eyes[e].h = sc.height;
        uint32_t n;
        xrEnumerateSwapchainImages(eyes[e].sc, 0, &n, nullptr);
        std::vector<XrSwapchainImageD3D11KHR> imgs(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        xrEnumerateSwapchainImages(eyes[e].sc, n, &n, (XrSwapchainImageBaseHeader *)imgs.data());
        for (auto &im : imgs) {
            D3D11_RENDER_TARGET_VIEW_DESC rd = {};
            rd.Format = (DXGI_FORMAT)fmt;
            rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
            ID3D11RenderTargetView *rtv;
            dev->CreateRenderTargetView(im.texture, &rd, &rtv);
            eyes[e].imgs.push_back({im.texture, rtv});
        }
        D3D11_TEXTURE2D_DESC dd = {};
        dd.Width = eyes[e].w;
        dd.Height = eyes[e].h;
        dd.MipLevels = dd.ArraySize = 1;
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;  // depth + stencil (the mirror window)
        dd.SampleDesc.Count = 1;
        dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D *dtex;
        dev->CreateTexture2D(&dd, nullptr, &dtex);
        dev->CreateDepthStencilView(dtex, nullptr, &eyes[e].dsv);
    }
    logf("VR: %u views %dx%d, format %lld", nviews, eyes[0].w, eyes[0].h, (long long)fmt);

    if (!create_pipeline()) { fail("shader compile"); return 1; }
    if (!scene::init(dev, ctx)) { fail("scene shader compile"); return 1; }
    Mirror mirror;
    if (!getenv("RDEVR_NO_WINDOW") && mirror.create(dev, factory, srgb)) logf("desktop window: %dx%d", mirror.w, mirror.h);
    TextPanel menu_panel;

    // True 3D: track vertices, capture primitives, widen the game's field of view, drive its view.
    g_pgxp = g_capture = true;
    const u16 user_h = g_gte_h_override;  // --gte-h wins over the option
    XrReferenceSpaceCreateInfo vsi = {XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    vsi.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
    vsi.poseInReferenceSpace.orientation.w = 1;
    XrSpace view_space;
    XRCHECK(xrCreateReferenceSpace(sess, &vsi, &view_space));
    u64 last_cap = 0, last_cap_emu = 0, last_render = 0, last_render_emu = 0;
    float head_yaw = 0, head_pitch = 0;
    // The seat: LOCAL yaw of the car's forward and the head position the scene's eye is placed at (set by the recentre)
    float seat_yaw = 0, seat_pos[3] = {0, 0, 0};
    bool need_recentre = true;
    Mat4 head_mat = identity();
    XrPosef head_pose = {{0, 0, 0, 1}, {0, 0, 0}};
    bool is3d = false;
    ID3D11ShaderResourceView *hud_srv = nullptr;
    bool have_audio = frontend_audio_init();
    // comfort state
    float lp_pitch = 0, lp_roll = 0, vig_level = 0, last_heading = 0, last_pitch_a = 0, last_roll_a = 0;
    bool att_init = false;
    Mat4 frame_scene_to_car = identity();
    // pad / menu
    Hold hold_menu, hold_recentre;
    Edge e_up, e_down, e_left, e_right, e_ok, e_back;
    bool menu_open = false;
    int menu_sel = 0;
    bool menu_wait_release = false;
    bool pad_block = false;
    std::string snap_name;  // the last state saved from the VR Options
    std::string vr_shot_base;  // pending: save the VR pictures of this frame (states/<snap>_eye.bmp, _view.bmp)
    std::chrono::steady_clock::time_point snap_until;  // after the menu: the pad reaches the game again once every button is released

    // ---- main loop
    using clk = std::chrono::steady_clock;
    auto t0 = clk::now();
    auto last_loop = clk::now();
    u64 emu_frames = 0;
    bool running = false, quit = false;
    while (!quit && !M.quit) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        if (g_mirror_closed) break;
        XrEventDataBuffer ev = {XR_TYPE_EVENT_DATA_BUFFER};
        while (xrPollEvent(inst, &ev) == XR_SUCCESS) {
            if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
                auto *sc = (XrEventDataSessionStateChanged *)&ev;
                logf("VR: session state %d", (int)sc->state);
                if (sc->state == XR_SESSION_STATE_READY) {
                    XrSessionBeginInfo bi = {XR_TYPE_SESSION_BEGIN_INFO};
                    bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    xrBeginSession(sess, &bi);
                    running = true;
                    t0 = clk::now();
                    emu_frames = 0;
                } else if (sc->state == XR_SESSION_STATE_STOPPING) {
                    xrEndSession(sess);
                    running = false;
                } else if (sc->state == XR_SESSION_STATE_EXITING || sc->state == XR_SESSION_STATE_LOSS_PENDING) {
                    quit = true;
                }
            } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
                quit = true;
            }
            ev = {XR_TYPE_EVENT_DATA_BUFFER};
        }
        if (!running) {
            Sleep(10);
            continue;
        }

        XrFrameState fs = {XR_TYPE_FRAME_STATE};
        if (XR_FAILED(xrWaitFrame(sess, nullptr, &fs))) break;
        xrBeginFrame(sess, nullptr);
        auto now = clk::now();
        float dt = std::clamp(std::chrono::duration<float>(now - last_loop).count(), 0.001f, 0.1f);
        last_loop = now;

        // Head pose in LOCAL space
        {
            XrSpaceLocation loc = {XR_TYPE_SPACE_LOCATION};
            if (XR_SUCCEEDED(xrLocateSpace(view_space, space, fs.predictedDisplayTime, &loc)) &&
                (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
                const XrQuaternionf &q = loc.pose.orientation;
                float fx = -2 * (q.x * q.z + q.y * q.w), fy = -2 * (q.y * q.z - q.x * q.w);
                float fz = -(1 - 2 * (q.x * q.x + q.y * q.y));
                head_yaw = atan2f(fx, -fz);
                head_pitch = asinf(std::max(-1.0f, std::min(1.0f, fy)));
                head_mat = pose_matrix(loc.pose);
                head_pose = loc.pose;
            }
        }

        // ---- pad: hold Create = VR Options, hold R3 = recentre; the menu takes the pad while open
        bool use_motion = !gamepad::pad_connected();
        {
            gamepad::State ms;
            bool active = use_motion && motion.read(sess, ms);
            gamepad::set_fallback(ms, active);
            static bool was = false;
            if (active != was) logf("VR controllers %s as the pad", active ? "in use" : "no longer used"), was = active;
        }
        gamepad::State gp = gamepad::poll();
        if (hold_recentre.step(gp.r3)) need_recentre = true;
        if (hold_menu.step(gp.create)) {
            menu_open = !menu_open;
            menu_wait_release = true;
            if (!menu_open) g_vr_opts.save();
        }
        if (need_recentre) {
            seat_yaw = head_yaw;
            seat_pos[0] = head_pose.position.x, seat_pos[1] = head_pose.position.y, seat_pos[2] = head_pose.position.z;
            need_recentre = false;
            logf("VR: recentred (yaw %.1f)", seat_yaw * 57.2958f);
        }
        std::vector<OptItem> items = option_items();
        if (menu_open) {
            if (menu_wait_release && !gp.create) menu_wait_release = false;
            int n = (int)items.size();
            bool up = gp.up || gp.ly > 0.6f, down = gp.down || gp.ly < -0.6f;
            bool left = gp.left || gp.lx < -0.6f, right = gp.right || gp.lx > 0.6f;
            // lines: the n options, then "Save state for analysis" (n), "Recentre and close" (n + 1)
            if (e_up.step(up, true)) menu_sel = (menu_sel + n + 1) % (n + 2);
            if (e_down.step(down, true)) menu_sel = (menu_sel + 1) % (n + 2);
            bool lft = e_left.step(left, true), rgt = e_right.step(right, true), ok = e_ok.step(gp.cross || gp.circle);
            if (menu_sel < n) {
                OptItem &it = items[menu_sel];
                if (lft) *it.value = (*it.value + it.hi) % (it.hi + 1);
                if (rgt || ok) *it.value = (*it.value + 1) % (it.hi + 1);
            } else if (ok && menu_sel == n) {  // "Save state for analysis": states\snap_<date>.* (state, picture, capture)
                char notes[256];
                snprintf(notes, sizeof notes, "vr\npad %s\nhead_yaw_deg %.1f head_pitch_deg %.1f\nshow3d_last %d",
                         gamepad::describe(), wrap_pi(head_yaw - seat_yaw) * 57.2958f, head_pitch * 57.2958f, (int)is3d);
                snap_name = frontend_snapshot(notes);
                vr_shot_base = "states/" + snap_name;  // + the VR pictures (left eye, desktop view), without the menu
                snap_until = clk::now() + std::chrono::seconds(3);
            } else if (ok) {  // "Recentre and close"
                need_recentre = true;
                menu_open = false;
                g_vr_opts.save();
            }
            if (e_back.step(gp.triangle || gp.square) && menu_open) {
                menu_open = false;
                g_vr_opts.save();
            }
            pad_block = true;
        }
        if (pad_block && !menu_open) {
            bool any = gp.cross || gp.circle || gp.square || gp.triangle || gp.l1 || gp.r1 || gp.l2 > 0.1f || gp.r2 > 0.1f ||
                       gp.up || gp.down || gp.left || gp.right || gp.options || gp.create || std::fabs(gp.lx) > 0.3f ||
                       std::fabs(gp.ly) > 0.3f;
            if (!any) pad_block = false;
        }

        // ---- the game's view follows the head (relative to the car's forward)
        float view_yaw = wrap_pi(head_yaw - seat_yaw);
        // The game draws one or two frames late (30 Hz): it draws where the head will look ~50 ms from now, so the edge
        // that comes into view while turning is already drawn (each frame is placed by the angles it was really drawn
        // with, so a wrong guess only moves what is covered)
        {
            static float last_yaw = view_yaw, last_pitch = head_pitch, rate_y = 0, rate_p = 0;
            float ry = wrap_pi(view_yaw - last_yaw) / dt, rp = (head_pitch - last_pitch) / dt;
            rate_y += (ry - rate_y) * std::min(1.0f, dt * 20), rate_p += (rp - rate_p) * std::min(1.0f, dt * 20);
            last_yaw = view_yaw, last_pitch = head_pitch;
            const float lead = 0.05f, max_lead = 0.35f;  // seconds; at most 20 degrees ahead
            float py = view_yaw + std::clamp(rate_y * lead, -max_lead, max_lead);
            float pp = std::clamp(head_pitch + std::clamp(rate_p * lead, -max_lead, max_lead), -1.45f, 1.45f);
            game::set_view(wrap_pi(py), pp);
        }
        g_gte_h_override = user_h ? user_h : g_vr_opts.wide_view ? 150 : 0;
        scene::set_world_scale(g_vr_opts.world_k());

        // ---- emulation at the console's cadence (FRAME_HZ); paused while the VR Options are open
        double elapsed = std::chrono::duration<double>(clk::now() - t0).count();
        u64 due = (u64)(elapsed * FRAME_HZ);
        if (menu_open) { t0 = clk::now() - std::chrono::nanoseconds((long long)(emu_frames * 1e9 / FRAME_HZ)); due = emu_frames; }
        if (due > emu_frames + 4) emu_frames = due - 4;
        bool ran = false;
        while (emu_frames < due) {
            g_pad_buttons = frontend_poll_xinput();  // keyboard part inactive (no focused window): the pad
            if (pad_block) g_pad_buttons = 0, g_pads[0].lx = g_pads[0].ly = g_pads[0].rx = g_pads[0].ry = 0x80;
            game::pre_frame();
            cpu_run_frame();
            game::post_frame();
            emu_frames++;
            if (game::render_count() != last_render) {
                last_render = game::render_count();
                last_render_emu = emu_frames;
            }
            ran = true;
        }
        if (menu_open) gamepad::set_rumble(0, 0);
        {  // with the motion controllers as the pad: the game's vibration on both of them
            static float last = 0;
            static const float rk[3] = {0.0f, 0.5f, 1.0f};
            float amp = 0;
            if (gp.kind == gamepad::MOTION && !menu_open)
                amp = (g_pads[0].rumble_large / 255.0f * 0.8f + (g_pads[0].rumble_small ? 0.35f : 0.0f)) *
                      rk[std::clamp(game::controls().rumble, 0, 2)];
            if (amp > 0.01f || last > 0.01f) motion.vibrate(sess, amp);
            last = amp;
        }
        if (ran) {
            upload_game_frame();
            if (have_audio) frontend_audio_pump();
        }
        if (g_cap_done.number != last_cap) {
            last_cap = g_cap_done.number;
            last_cap_emu = emu_frames;
            is3d = scene::update(g_cap_done, gpu_vram());
            hud_srv = scene::render_hud(srgb);
            // comfort: the car's attitude, its quick part (shake filter) and how fast it turns (vignette)
            Attitude at = frame_attitude(g_cap_done);
            float sp = 0, sr = 0;
            if (at.valid) {
                if (!att_init) { lp_pitch = at.pitch, lp_roll = at.roll, last_heading = at.heading, att_init = true; }
                static const float tau[3] = {0, 0.25f, 0.6f};  // seconds of the low-pass (what is kept)
                float tc = tau[std::clamp(g_vr_opts.shake, 0, 2)];
                float fdt = 2.0f / FRAME_HZ;  // the game draws at 30 Hz
                float al = tc > 0 ? fdt / (tc + fdt) : 1.0f;
                lp_pitch += (at.pitch - lp_pitch) * al;
                lp_roll += (at.roll - lp_roll) * al;
                sp = at.pitch - lp_pitch, sr = at.roll - lp_roll;
                float yaw_rate = std::fabs(wrap_pi(at.heading - last_heading)) / fdt;
                float tilt_rate = (std::fabs(at.pitch - last_pitch_a) + std::fabs(at.roll - last_roll_a)) / fdt *
                                  (1 - g_vr_opts.level_k());
                last_heading = at.heading, last_pitch_a = at.pitch, last_roll_a = at.roll;
                // vignette target: from ~40 deg/s of turning, full at ~150 deg/s
                float target = std::clamp((yaw_rate + tilt_rate - 0.7f) / 1.9f, 0.0f, 1.0f);
                vig_level += (target - vig_level) * std::min(1.0f, (target > vig_level ? 6.0f : 2.0f) * fdt);
            } else {
                att_init = false;
                vig_level = 0;
            }
            frame_scene_to_car = vr_scene_to_car(g_cap_done, g_vr_opts.level_k(), sp, sr);
        }
        // Menus, the title and movies are not 3D views: the game's screen instead. The 3D world stays while paused.
        bool show3d = is3d && ((emu_frames - last_cap_emu < 20 && emu_frames - last_render_emu < 25) || menu_open);

        // ---- placement in LOCAL: the car frame = the seat (recentred head position and yaw)
        static const float eye_dy[6] = {-0.15f, -0.10f, -0.05f, 0.0f, 0.05f, 0.10f};
        Mat4 car_to_local = mul(mat_translate(seat_pos[0], seat_pos[1], seat_pos[2]), mat_rot_y(-seat_yaw));
        Mat4 scene_to_local = mul(car_to_local, mul(mat_translate(0, -eye_dy[std::clamp(g_vr_opts.eye_height, 0, 5)], 0),
                                                    frame_scene_to_car));
        // HUD: the game's overlay (512 x 240 shown at 4:3) on a panel in front of the seat, fixed in the car
        static const float hud_d[3] = {1.0f, 1.4f, 2.0f}, hud_w[3] = {0.55f, 0.72f, 0.9f};
        static const float hud_y[5] = {-0.35f, -0.17f, 0.0f, 0.12f, 0.25f};
        float hd = hud_d[std::clamp(g_vr_opts.hud_dist, 0, 2)];
        float hw = hd * hud_w[std::clamp(g_vr_opts.hud_size, 0, 2)];
        Mat4 hud_model = mul(car_to_local, mul(mat_translate(0, hud_y[std::clamp(g_vr_opts.hud_height, 0, 4)] * hd, -hd),
                                               mat_scale(hw, hw * 0.75f, 1)));
        // The mirror's window on the HUD panel: the game pastes its mirror picture at HUD pixels 128..384 x 20..52 (of
        // 512 x 240). The 3D mirror scene (its camera's space, x mirrored) is placed as a real mirror shows it: behind
        // the panel plane, seen from the eye reflected through it (2 x the panel distance ahead of the seat).
        const float mu0 = 128 / 512.0f * 2 - 1, mu1 = 384 / 512.0f * 2 - 1, mv0 = 1 - 20 / 240.0f * 2, mv1 = 1 - 52 / 240.0f * 2;
        Mat4 mirror_window = mul(hud_model, mul(mat_translate((mu0 + mu1) / 2, (mv0 + mv1) / 2, 0),
                                                mat_scale((mu1 - mu0) / 2, (mv0 - mv1) / 2, 1)));
        Mat4 mirror_model = mul(car_to_local, mat_translate(0, -eye_dy[std::clamp(g_vr_opts.eye_height, 0, 5)], -2 * hd));
        // virtual screen for menus / movies: 3.2 m x 2.4 m, 2.6 m ahead of the seat
        Mat4 screen_model = mul(car_to_local, mul(mat_translate(0, 0, -2.6f), mat_scale(1.6f, 1.2f, 1)));
        // VR Options panel: 1.2 m ahead, in front of everything
        Mat4 menu_model = mul(car_to_local, mul(mat_translate(0, -0.05f, -1.2f), mat_scale(0.5f, 0.5f * 0.72f, 1)));
        if (menu_open) {
            std::vector<std::string> lines = {"#VR Options"};
            for (int i = 0; i < (int)items.size(); i++)
                lines.push_back(std::string(i == menu_sel ? ">" : "") + items[i].label + "\t" +
                                items[i].names[std::clamp(*items[i].value, 0, items[i].hi)]);
            lines.push_back(std::string((int)items.size() == menu_sel ? ">" : "") + "Save state for analysis" +
                            (clk::now() < snap_until ? "	saved: " + snap_name : std::string()));
            lines.push_back(std::string((int)items.size() + 1 == menu_sel ? ">" : "") + "Recentre the seat and close");
            lines.push_back(gp.kind == gamepad::MOTION ? "~VR controllers: left stick choose / change, A change, Y close  (game paused)"
                                                       : "~Up/Down choose  Left/Right or Cross change  Triangle close  (game paused)");
            menu_panel.render(lines, 1100, 792);
        }
        float vig_strength[3] = {0.0f, 0.55f, 0.9f};
        float vig = show3d && !menu_open ? vig_level * vig_strength[std::clamp(g_vr_opts.vignette, 0, 2)] : 0.0f;

        // everything one view sees (eyes, desktop window)
        auto draw_view = [&](ID3D11RenderTargetView *rtv, ID3D11DepthStencilView *dsv, int w, int h, const Mat4 &view_proj) {
            float clear[4] = {0, 0, 0, 1};
            ctx->ClearRenderTargetView(rtv, clear);
            ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.0f, 0);  // reversed depth
            ctx->OMSetRenderTargets(1, &rtv, dsv);
            D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
            ctx->RSSetViewports(1, &vp);
            if (show3d) {
                scene::draw_world(mul(view_proj, scene_to_local), srgb);
                if (hud_srv) draw_quad(mul(view_proj, hud_model), hud_srv, true);
                // the rear-view mirror in 3D, seen through its frame on the HUD panel as in a real mirror
                if (hud_srv && g_vr_opts.mirror3d && scene::has_mirror()) {
                    draw_mask(mul(view_proj, mirror_window), hud_srv, (float)w, (float)h);
                    scene::draw_mirror(mul(view_proj, mirror_model), srgb);
                }
            } else if (game_srv) {
                draw_quad(mul(view_proj, screen_model), game_srv, false);
            }
            if (menu_open && menu_panel.srv && vr_shot_base.empty()) draw_quad(mul(view_proj, menu_model), menu_panel.srv, false);
            // vignette: a view effect over the whole picture (identity transform = the full viewport)
            if (vig > 0.01f && vignette_srv) {
                float s = 1.0f + 0.9f * (1 - vig);  // weaker = the dark ring pushed outwards
                draw_quad(mat_scale(s, s, 1), vignette_srv, true, std::min(1.0f, vig * 1.3f));
            }
        };

        std::vector<XrCompositionLayerProjectionView> pviews(nviews, {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW});
        XrCompositionLayerProjection layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        bool rendered = false;
        if (fs.shouldRender) {
            XrViewLocateInfo li = {XR_TYPE_VIEW_LOCATE_INFO};
            li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
            li.displayTime = fs.predictedDisplayTime;
            li.space = space;
            XrViewState vstate = {XR_TYPE_VIEW_STATE};
            std::vector<XrView> views(nviews, {XR_TYPE_VIEW});
            uint32_t nv;
            xrLocateViews(sess, &li, &vstate, nviews, &nv, views.data());
            if (vstate.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) {
                for (uint32_t e = 0; e < nviews; e++) {
                    uint32_t idx;
                    XrSwapchainImageAcquireInfo ai = {XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
                    xrAcquireSwapchainImage(eyes[e].sc, &ai, &idx);
                    XrSwapchainImageWaitInfo wi = {XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
                    wi.timeout = XR_INFINITE_DURATION;
                    xrWaitSwapchainImage(eyes[e].sc, &wi);
                    Mat4 view_proj = mul(projection(views[e].fov, NEAR_M, FAR_M), view_from_pose(views[e].pose));
                    draw_view(eyes[e].imgs[idx].rtv, eyes[e].dsv, eyes[e].w, eyes[e].h, view_proj);
                    if (e == 0 && !vr_shot_base.empty())
                        logf("VR picture %s_eye.bmp: %d", vr_shot_base.c_str(),
                             (int)save_texture_bmp(eyes[e].imgs[idx].tex, vr_shot_base + "_eye.bmp", 2));
                    XrSwapchainImageReleaseInfo ri = {XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
                    xrReleaseSwapchainImage(eyes[e].sc, &ri);
                    pviews[e].pose = views[e].pose;
                    pviews[e].fov = views[e].fov;
                    pviews[e].subImage.swapchain = eyes[e].sc;
                    pviews[e].subImage.imageRect = {{0, 0}, {eyes[e].w, eyes[e].h}};
                }
                layer.space = space;
                layer.viewCount = nviews;
                layer.views = pviews.data();
                rendered = true;
                // the desktop window: a view from the head as wide as both eyes together, 16:9
                if (mirror.ready() && !IsIconic(mirror.wnd)) {
                    mirror.fit(dev);
                    float l = 0, r = 0, mid = 0;
                    for (uint32_t e = 0; e < nviews; e++) {
                        l = std::min(l, tanf(views[e].fov.angleLeft));
                        r = std::max(r, tanf(views[e].fov.angleRight));
                        mid += (tanf(views[e].fov.angleUp) + tanf(views[e].fov.angleDown)) / (2.0f * nviews);
                    }
                    if (r - l < 0.1f) l = -1, r = 1;
                    float half = (r - l) / 2 * mirror.h / (float)mirror.w;
                    XrFovf fov = {atanf(l), atanf(r), atanf(mid + half), atanf(mid - half)};
                    draw_view(mirror.rtv, mirror.dsv, mirror.w, mirror.h,
                              mul(projection(fov, NEAR_M, FAR_M), mat_rigid_inverse(head_mat)));
                    if (!vr_shot_base.empty()) {
                        ID3D11Texture2D *back = nullptr;
                        if (SUCCEEDED(mirror.sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&back))) {
                            logf("VR picture %s_view.bmp: %d", vr_shot_base.c_str(),
                                 (int)save_texture_bmp(back, vr_shot_base + "_view.bmp", 1));
                            back->Release();
                        }
                    }
                    mirror.sc->Present(0, 0);
                }
            }
        }
        if (rendered) vr_shot_base.clear();
        const XrCompositionLayerBaseHeader *layers[1] = {(XrCompositionLayerBaseHeader *)&layer};
        XrFrameEndInfo fe = {XR_TYPE_FRAME_END_INFO};
        fe.displayTime = fs.predictedDisplayTime;
        fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        fe.layerCount = rendered ? 1 : 0;
        fe.layers = layers;
        xrEndFrame(sess, &fe);
    }
    g_vr_opts.save();
    gamepad::shutdown();
    xrDestroySession(sess);
    xrDestroyInstance(inst);
    return 0;
}
