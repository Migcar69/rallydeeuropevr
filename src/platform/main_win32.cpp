// Windows frontend: window + D3D11 presentation, XAudio2 sound, keyboard/XInput pad.
// Also supports a headless test mode used during development:
//   psxvr.exe --frames N [--shot file.bmp] [--vram file.bmp] [--input "frame:buttons,..."]
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <xaudio2.h>
#include <xinput.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <array>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "../core/psx.h"
#include "../core/capture.h"
#include "../core/state.h"
#include "../vr/scene.h"
#include "../game/game.h"
#include "gamepad.h"

using namespace psx;

namespace psx {
bool cdrom_read_file(const std::string &path, std::vector<u8> &out);
bool hw_take_vblank();
extern u64 g_frame_end;
extern std::map<u32, u32> g_pc_hist;
extern bool g_pc_sample;
extern std::map<u32, u32> g_gte_hist;
extern std::map<u32, u32> g_call_hist;
extern bool g_call_log;
static int g_calls_from = -1, g_calls_to = -1;
static int g_pcs_from = -1;  // --pcs-from frame: the pc histogram only from that frame on
// --trace-pc addr[,addr...]: print a0..a3 / ra each time the game executes one of these instructions (first 200)
static void trace_pc_hook() {
    static int n = 0;
    if (++n > 20000) return;
    printf("trace pc %08x: a0 %08x a1 %08x a2 %08x a3 %08x ra %08x v0 %08x s0 %08x s1 %08x s2 %08x\n", M.cpu.pc,
           M.cpu.r[4], M.cpu.r[5], M.cpu.r[6], M.cpu.r[7], M.cpu.r[31], M.cpu.r[2], M.cpu.r[16], M.cpu.r[17], M.cpu.r[18]);
}  // --calls from,to: log call targets in that frame range
extern bool g_log_bios;
}

// PsyQ PadRead bit layout (pressed = 1)
enum : u16 {
    PAD_L2 = 1 << 0, PAD_R2 = 1 << 1, PAD_L1 = 1 << 2, PAD_R1 = 1 << 3,
    PAD_TRI = 1 << 4, PAD_CIR = 1 << 5, PAD_X = 1 << 6, PAD_SQR = 1 << 7,
    PAD_SEL = 1 << 8, PAD_START = 1 << 11, PAD_UP = 1 << 12, PAD_RIGHT = 1 << 13, PAD_DOWN = 1 << 14,
    PAD_LEFT = 1 << 15,
};

static std::string exe_dir() {
    char buf[MAX_PATH];
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string s = buf;
    return s.substr(0, s.find_last_of("\\/") + 1);
}

static std::string find_cue() {
    // the first .cue image in the working folder, next to the program or up to two folders above it
    std::vector<std::string> dirs = {"", exe_dir(), exe_dir() + "..\\", exe_dir() + "..\\..\\"};
    for (auto &d : dirs) {
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA((d + "*.cue").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            FindClose(h);
            return d + fd.cFileName;
        }
    }
    return "";
}

// Multi-disc games: the image of disc n, from the one in the drive ("... (Disc 1).cue" -> "... (Disc 2).cue")
static std::string disc_cue(const std::string &cur, int n) {
    size_t p = cur.rfind("(Disc ");
    if (p == std::string::npos || p + 7 >= cur.size()) return "";
    std::string c = cur;
    c[p + 6] = (char)('0' + n);
    if (FILE *f = fopen(c.c_str(), "r")) { fclose(f); return c; }
    return "";
}
static int disc_number(const std::string &cur) {
    size_t p = cur.rfind("(Disc ");
    return p == std::string::npos || p + 6 >= cur.size() ? 1 : cur[p + 6] - '0';
}
// Put the other disc in the drive (lid open ~2 s, as a player would): for the VR Options and F9 on the desktop
bool frontend_change_disc() {
    const std::string &cur = cdrom_disc_path();
    std::string next = disc_cue(cur, disc_number(cur) == 1 ? 2 : 1);
    if (next.empty()) { logf("disc change: no other disc next to %s", cur.c_str()); return false; }
    return cdrom_change_disc(next, 2.0);
}
int frontend_disc_number() { return disc_number(cdrom_disc_path()); }
static int g_swap_disc_frame = -1;
static float g_view_abs_deg[2] = {0, 0};  // --view-abs
static bool g_view_abs_set = false;  // --swap-disc frame (headless test)

static std::string g_save_state, g_load_state;  // --save-state file@frame, --load-state file (development)
static int g_save_state_frame = -1;
static int g_port_types[2] = {PAD_DUALSHOCK, PAD_NONE};  // --port1 / --port2 (the player drives with an analog DualShock)

static bool boot(const std::string &cue) {
    M.ram = new u8[RAM_SIZE]();
    if (!cdrom_open(cue)) {
        MessageBoxA(nullptr, ("Cannot open disc image: " + cue).c_str(), GAME_TITLE, MB_OK);
        return false;
    }
    std::vector<u8> sys, exe;
    std::string boot_name = "PSX.EXE";  // replaced by SYSTEM.CNF
    if (cdrom_read_file("SYSTEM.CNF", sys)) {
        std::string s(sys.begin(), sys.end());
        size_t p = s.find("cdrom:");
        if (p != std::string::npos) {
            size_t a = s.find_first_not_of("\\", p + 6);
            size_t b = s.find_first_of(";\r\n", a);
            boot_name = s.substr(a, b - a);
        }
    }
#ifndef GAME_DISC_NAME
#define GAME_DISC_NAME GAME_DISC
#endif
#ifdef GAME_DISC
    // the game module knows one version of the game (its addresses): any other disc would not work
    {
        std::string up = boot_name;  // SYSTEM.CNF may name it in lower case (Metal Gear Solid: "slus_005.94")
        for (char &ch : up) ch = (char)toupper((unsigned char)ch);
        bool ok = up.find(GAME_DISC) != std::string::npos;
#ifdef GAME_DISC2
        ok = ok || up.find(GAME_DISC2) != std::string::npos;
#endif
        if (!ok) {
            fprintf(stderr, "wrong disc: %s\n", boot_name.c_str());
            MessageBoxA(nullptr, ("This disc (" + boot_name + ") is not the version this program is made for: " GAME_DISC_NAME ".")
                            .c_str(),
                        GAME_TITLE, MB_OK);
            return false;
        }
    }
#endif
    if (!cdrom_read_file(boot_name, exe) || exe.size() < 0x800) return false;
    u32 pc, gp, taddr, tsize, sp, spoff;
    memcpy(&pc, &exe[0x10], 4);
    memcpy(&gp, &exe[0x14], 4);
    memcpy(&taddr, &exe[0x18], 4);
    memcpy(&tsize, &exe[0x1c], 4);
    memcpy(&sp, &exe[0x30], 4);
    memcpy(&spoff, &exe[0x34], 4);
    memcpy(ram_ptr(taddr), &exe[0x800], std::min<size_t>(tsize, exe.size() - 0x800));
    gpu_init();
    spu_init();
    mdec_init();
    cdrom_init();
    pad_init();
    g_pads[0].type = g_port_types[0];
    g_pads[1].type = g_port_types[1];
    bios_init();
    hw_init();
    cpu_reset(pc, gp, sp ? sp + spoff : 0x801ffff0);
    logf("boot %s pc=%08x", boot_name.c_str(), pc);
    return true;
}

// ------------------------------------------------------------------ image output
static void display_to_rgba(std::vector<u32> &px, int &w, int &h) {
    DisplayInfo d = gpu_display();
    w = d.w;
    h = d.h;
    px.assign((size_t)w * h, 0xff000000);
    if (!d.enabled) return;
    const u16 *vr = gpu_vram();
    for (int y = 0; y < h; y++) {
        int vy = (d.y + y) & 511;
        if (d.rgb24) {
            const u8 *row = (const u8 *)(vr + vy * 1024);
            for (int x = 0; x < w; x++) {
                size_t o = (size_t)(d.x * 2 + x * 3) % 2048;
                u8 r = row[o], g = row[(o + 1) % 2048], b = row[(o + 2) % 2048];
                px[(size_t)y * w + x] = 0xff000000 | r | (g << 8) | (b << 16);
            }
        } else {
            for (int x = 0; x < w; x++) {
                u16 p = vr[vy * 1024 + ((d.x + x) & 1023)];
                u32 r = (p & 31) << 3, g = ((p >> 5) & 31) << 3, b = ((p >> 10) & 31) << 3;
                px[(size_t)y * w + x] = 0xff000000 | r | (g << 8) | (b << 16);
            }
        }
    }
}

static void save_bmp(const char *path, const std::vector<u32> &px, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    int row = w * 3, pad = (4 - row % 4) % 4;
    u32 size = 54 + (row + pad) * h;
    u8 hdr[54] = {'B', 'M'};
    memcpy(hdr + 2, &size, 4);
    u32 off = 54, ihs = 40, planes_bpp = 1 | (24 << 16);
    memcpy(hdr + 10, &off, 4);
    memcpy(hdr + 14, &ihs, 4);
    memcpy(hdr + 18, &w, 4);
    memcpy(hdr + 22, &h, 4);
    memcpy(hdr + 26, &planes_bpp, 4);
    fwrite(hdr, 1, 54, f);
    for (int y = h - 1; y >= 0; y--) {
        for (int x = 0; x < w; x++) {
            u32 p = px[(size_t)y * w + x];
            u8 bgr[3] = {(u8)(p >> 16), (u8)(p >> 8), (u8)p};
            fwrite(bgr, 1, 3, f);
        }
        u8 z[3] = {0, 0, 0};
        fwrite(z, 1, pad, f);
    }
    fclose(f);
}

static void save_vram_bmp(const char *path) {
    std::vector<u32> px(1024 * 512);
    const u16 *vr = gpu_vram();
    for (int i = 0; i < 1024 * 512; i++) {
        u16 p = vr[i];
        px[i] = ((p & 31) << 3) | ((((p >> 5) & 31) << 3) << 8) | ((((p >> 10) & 31) << 3) << 16);
    }
    save_bmp(path, px, 1024, 512);
}

// ------------------------------------------------------------------ headless mode
// DualShock sticks in input scripts: "L128/0" left stick (x/y, 0..255, 128 = centre, 0 = left / up), "R255/128" right
// stick; they stay until the next script entry (which centres the sticks it does not name)
struct Sticks { u8 lx = 0x80, ly = 0x80, rx = 0x80, ry = 0x80; };
static std::map<int, Sticks> g_script_sticks;
static int g_script_port = 0;  // --script-port 2: the scripted buttons go to controller port 2

static std::map<int, u16> parse_input_script(const std::string &s) {
    // "120:start,300:x,301:" -> buttons held from that frame on (empty = release)
    std::map<int, u16> m;
    static const std::map<std::string, u16> names = {
        {"start", PAD_START}, {"select", PAD_SEL}, {"x", PAD_X}, {"o", PAD_CIR}, {"tri", PAD_TRI},
        {"sqr", PAD_SQR}, {"up", PAD_UP}, {"down", PAD_DOWN}, {"left", PAD_LEFT}, {"right", PAD_RIGHT},
        {"l1", PAD_L1}, {"l2", PAD_L2}, {"r1", PAD_R1}, {"r2", PAD_R2}};
    size_t i = 0;
    while (i < s.size()) {
        size_t c = s.find(',', i);
        std::string item = s.substr(i, c == std::string::npos ? std::string::npos : c - i);
        size_t colon = item.find(':');
        if (colon != std::string::npos) {
            int fr = atoi(item.substr(0, colon).c_str());
            u16 b = 0;
            Sticks st;
            std::string btns = item.substr(colon + 1);
            size_t j = 0;
            while (j < btns.size()) {
                size_t pl = btns.find('+', j);
                std::string nm = btns.substr(j, pl == std::string::npos ? std::string::npos : pl - j);
                auto it = names.find(nm);
                if (it != names.end()) b |= it->second;
                else if (nm.size() > 1 && (nm[0] == 'L' || nm[0] == 'R')) {
                    int x = 128, y = 128;
                    sscanf(nm.c_str() + 1, "%d/%d", &x, &y);
                    if (nm[0] == 'L') st.lx = (u8)std::clamp(x, 0, 255), st.ly = (u8)std::clamp(y, 0, 255);
                    else st.rx = (u8)std::clamp(x, 0, 255), st.ry = (u8)std::clamp(y, 0, 255);
                }
                if (pl == std::string::npos) break;
                j = pl + 1;
            }
            m[fr] = b;
            g_script_sticks[fr] = st;
        }
        if (c == std::string::npos) break;
        i = c + 1;
    }
    return m;
}

namespace psx { extern bool g_log_spu; void bios_dump_events(); void spu_dump_voices(); extern bool g_log_cd; extern const char *g_log_name; }
void spu_dump_voices_pub() { psx::spu_dump_voices(); }
namespace psx { const u8 *spu_ram(); }
const u8 *spu_ram_pub() { return psx::spu_ram(); }
static FILE *g_wav = nullptr;
static int g_rwatch_frame = -1;  // --rwatch lo-hi@frame
static unsigned g_rwatch_range[2];
static const char *g_preview = nullptr;
static float g_level_k = -1;  // --level k: the previews' "_car" image placed as the VR does (horizon levelled by k)
Mat4 vr_scene_to_car(const CapFrame &fr, float level_k, float shake_pitch, float shake_roll);  // vr/vr_main.cpp
static float g_mc_view[2];
static bool g_mc_view_on = false;
namespace psx { extern u32 g_dbg_derived[4]; }
static std::vector<int> g_ramdump_frames;
struct Poke { u32 addr; u16 val; int frame; bool once; };
// --poke addr=value@frame (hex addr; value decimal or 0x-hex), applied every frame from then on, or only on that
// frame with a trailing ! (e.g. links in object lists, which the game itself keeps changing)
static std::vector<Poke> g_pokes;

// Render the last captured frame in 3D from several cameras (development check of the VR renderer)
static void preview_3d(const char *prefix) {
    ID3D11Device *d = nullptr;
    ID3D11DeviceContext *c = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &d,
                                 nullptr, &c)))
        return;
    if (!scene::init(d, c)) { printf("scene init failed\n"); return; }
    printf("derived seen %u, not-world %u, frame-mismatch %u (delta %d)\n", psx::g_dbg_derived[0], psx::g_dbg_derived[1], psx::g_dbg_derived[2], (int)psx::g_dbg_derived[3]);
    auto tu0 = std::chrono::steady_clock::now();
    bool is3d = false;
    for (int k = 0; k < 20; k++) is3d = scene::update(g_cap_done, gpu_vram());
    printf("scene update: %.2f ms\n", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tu0).count() / 20);
    {
        char hn[512];
        snprintf(hn, sizeof hn, "%s_hud.bmp", prefix);
        scene::hud_bmp(hn);
    }
    auto &stt = scene::stats();
    printf("preview: 3d=%d world=%d sprites=%d (anchored %d, fitted %d) hud=%d dropped=%d\n", is3d, stt.world_prims, stt.sprite_prims, stt.anchored, stt.fitted,
           stt.hud_prims, stt.dropped);
    struct Cam { const char *name; Mat4 pose; float fov; } cams[] = {
        {"game", mat_identity(), 64.0f},
        {"side", mat_mul(mat_translate(1.2f, 0.4f, 0.5f), mat_rot_y(0.6f)), 90.0f},
        {"low", mat_mul(mat_translate(0.6f, -1.2f, -0.5f), mat_rot_y(0.25f)), 90.0f},
        {"top", mat_mul(mat_translate(0.0f, 6.0f, -4.0f), mat_rot_x(-1.45f)), 90.0f},
        {"wide", mat_identity(), 110.0f},
        {"head", mat_mul(mat_rot_y(-g_cap_done.cam_yaw * (6.2831853f / 65536.0f)), mat_rot_x(g_cap_done.cam_pitch * (6.2831853f / 65536.0f))), 100.0f},
    };
    if (getenv("PSXVR_PREVIEW_CAM")) {  // development: exactly the game camera (its H, 4:3), to compare with --shot
        char nm[512];
        snprintf(nm, sizeof nm, "%s_cam.bmp", prefix);
        float h = (float)(g_cap_done.gte_h > 1 ? g_cap_done.gte_h : 400);  // the H the world was projected with
        float hfov = 2 * atanf((g_cap_done.disp_w / 2.0f) / h) * 57.29578f;
        int cw = getenv("PSXVR_PREVIEW_W") ? atoi(getenv("PSXVR_PREVIEW_W")) : 640;
        scene::preview_bmp(nm, cw, cw * 3 / 4, mat_identity(), hfov, mat_identity());
    }
    if (g_level_k >= 0) {  // the car's frame as the VR places it: forward view, 100 degrees
        char nm[512];
        snprintf(nm, sizeof nm, "%s_car.bmp", prefix);
        float cfov = getenv("PSXVR_PREVIEW_FOV") ? (float)atof(getenv("PSXVR_PREVIEW_FOV")) : 100.0f;  // (zoom on details)
        float cyaw = getenv("PSXVR_PREVIEW_YAW") ? (float)atof(getenv("PSXVR_PREVIEW_YAW")) * 0.0174533f : 0.0f;  // (head ahead of the game)
        float cup = getenv("PSXVR_PREVIEW_UP") ? (float)atof(getenv("PSXVR_PREVIEW_UP")) : 0.0f;          // metres up
        float cpit = getenv("PSXVR_PREVIEW_PITCH") ? (float)atof(getenv("PSXVR_PREVIEW_PITCH")) * 0.0174533f : 0.0f;
        int cw2 = getenv("PSXVR_PREVIEW_W") ? atoi(getenv("PSXVR_PREVIEW_W")) : 640;
        scene::preview_bmp(nm, cw2, cw2 * 3 / 4, mat_mul(mat_translate(0, cup, 0), mat_mul(mat_rot_y(-cyaw), mat_rot_x(cpit))), cfov,
                           vr_scene_to_car(g_cap_done, g_level_k, 0, 0));
        const CapFrame &fr = g_cap_done;
        printf("car attitude: pitch %.2f roll %.2f heading %.2f deg (valid %d), view yaw %.1f pitch %.1f\n",
               fr.game_cam[4] * 360.0 / 65536, fr.game_cam[5] * 360.0 / 65536, fr.game_cam[6] * 360.0 / 65536,
               (int)fr.game_cam_valid, fr.cam_yaw * 360.0 / 65536, fr.cam_pitch * 360.0 / 65536);
        if (fr.game_data.size() >= 36) {  // the world's up as the VR shows it (levelled: 0 1 0)
            float R[3][3];
            memcpy(R, fr.game_data.data(), 36);
            float upc[3] = {-R[0][1], -R[1][1], -R[2][1]};  // world up (y down) in camera axes
            float ups[3] = {upc[0], -upc[1], -upc[2]};      // scene axes (x right, y up, -z forward)
            Mat4 m = vr_scene_to_car(fr, g_level_k, 0, 0);
            float o[3];
            for (int r = 0; r < 3; r++) o[r] = m.m[r][0] * ups[0] + m.m[r][1] * ups[1] + m.m[r][2] * ups[2];
            printf("world up in the car view: %.3f %.3f %.3f (scene %.3f %.3f %.3f)\n", o[0], o[1], o[2], ups[0], ups[1], ups[2]);
        }
    }
    for (auto &cm : cams) {
        char nm[512];
        snprintf(nm, sizeof nm, "%s_%s.bmp", prefix, cm.name);
        float fy = g_cap_done.cam_yaw * (6.2831853f / 65536.0f), fp = g_cap_done.cam_pitch * (6.2831853f / 65536.0f);
        int pw = getenv("PSXVR_PREVIEW_W") ? atoi(getenv("PSXVR_PREVIEW_W")) : 640;  // (headset-like resolution)
        scene::preview_bmp(nm, pw, pw * 3 / 4, cm.pose, cm.fov, mat_mul(mat_rot_y(-fy), mat_rot_x(fp)));
    }
}

static const char *g_capdump = nullptr;

static void dump_capture(const char *path) {
    FILE *f = fopen(path, "w");
    if (!f) return;
    const CapFrame &fr = g_cap_done;
    fprintf(f, "frame %llu y_shift %d prims %zu ofx %f ofy %f h %d disp %d,%d %dx%d\n", (unsigned long long)fr.number,
            fr.y_shift, fr.prims.size(), fr.gte_ofx / 65536.0, fr.gte_ofy / 65536.0, fr.gte_h, fr.disp_x, fr.disp_y, fr.disp_w,
            fr.disp_h);
    fprintf(f, "game_cam %d %d %d %d valid %d\n", fr.game_cam[0], fr.game_cam[1], fr.game_cam[2], fr.game_cam[3],
            fr.game_cam_valid);
    if (!fr.game_data.empty()) {
        std::string bp = std::string(path) + ".map";
        if (FILE *b = fopen(bp.c_str(), "wb")) { fwrite(fr.game_data.data(), 1, fr.game_data.size(), b); fclose(b); }
    }
    for (size_t i = 0; i < fr.prims.size(); i++) {
        const CapPrim &p = fr.prims[i];
        fprintf(f, "%4zu k%d node %08x tex%d g%d semi%d/%d tp %03x clut %04x tw %05x off %d,%d clip %d,%d-%d,%d%s uv", i, p.kind,
                p.node, p.textured, p.gouraud, p.semi, p.blend, p.tpage, p.clut, p.tw, p.off_x, p.off_y, p.clip_x1,
                p.clip_y1, p.clip_x2, p.clip_y2, p.hidden ? " HIDDEN" : "");
        for (int k = 0; k < p.nv; k++) fprintf(f, " %d,%d", p.v[k].u, p.v[k].v);
        fprintf(f, " |");
        for (int k = 0; k < p.nv; k++) {
            const CapVert &v = p.v[k];
            if (v.has3d) fprintf(f, " (%d,%d)[%.0f %.0f %.0f @%x c%d]", v.sx, v.sy, v.x, v.y, v.z, v.src_pc, v.r);
            else if (v.derived) fprintf(f, " (%d,%d)<%.0f %.0f %.0f @%x>", v.sx, v.sy, v.ax, v.ay, v.az, v.src_pc);
            else if (v.hud_reproj) fprintf(f, " (%d,%d)H[%.0f %.0f %.0f @%x]", v.sx, v.sy, v.x, v.y, v.z, v.src_pc);
            else fprintf(f, " (%d,%d){%x}", v.sx, v.sy, v.addr);
        }
        fprintf(f, "\n");
    }
    fclose(f);
}


static int run_headless(int frames, const char *shot, const char *vram_shot, const std::string &input,
                        int shot_every) {
    auto script = parse_input_script(input);
    auto t0 = std::chrono::steady_clock::now();
    for (int f = 0; f < frames && !M.quit; f++) {
        static u16 script_pad = 0;
        auto it = script.find(f);
        if (it != script.end()) {
            script_pad = it->second;
            if (g_script_port == 1) g_pads[1].buttons = script_pad;
            else g_pad_buttons = script_pad;
        }
        auto si = g_script_sticks.find(f);
        if (si != g_script_sticks.end()) {
            PadPort &sp = g_pads[g_script_port];
            sp.lx = si->second.lx; sp.ly = si->second.ly; sp.rx = si->second.rx; sp.ry = si->second.ry;
        }
        for (auto &pk : g_pokes)
            if (pk.once ? f == pk.frame : f >= pk.frame) write16(pk.addr, pk.val);
        if (g_rwatch_frame >= 0 && f == g_rwatch_frame) { extern u32 g_rwatch_pub(u32, u32); g_rwatch_pub(g_rwatch_range[0], g_rwatch_range[1]); }
        g_call_log = f >= g_calls_from && f < g_calls_to;
        if (g_pcs_from >= 0) g_pc_sample = f >= g_pcs_from;
        // development: PSXVR_HEAD_SWEEP=amp_deg,period_frames[,base_deg,pitch_deg] - the head turning left and right
        // continuously (absolute view = base + amp sin(2 pi f / period)), as in the headset
        if (const char *hs = getenv("PSXVR_HEAD_SWEEP")) {
            float amp = 40, per = 60, base = 0, pit = 0;
            sscanf(hs, "%f,%f,%f,%f", &amp, &per, &base, &pit);
            float y = base + amp * sinf(6.2831853f * f / per);
            game::set_view_abs(y * 0.0174533f, pit * 0.0174533f);
        }
        // development: PSXVR_WORLD_DUMP=file - every captured frame's stamp and its 3D primitives placed in the game
        // world with that stamp (static geometry must stay put whatever the view: see tools/sweep_check.py)
        static FILE *wdump = getenv("PSXVR_WORLD_DUMP") ? fopen(getenv("PSXVR_WORLD_DUMP"), "w") : nullptr;
        static u64 wdump_seen = 0;
        if (wdump && g_cap_done.number != wdump_seen) {
            wdump_seen = g_cap_done.number;
            const CapFrame &fr = g_cap_done;
            float h = fr.game_cam[5] * (6.2831853f / 65536.0f), p = fr.cam_pitch * (6.2831853f / 65536.0f);
            fprintf(wdump, "F %d %llu valid %d yaw %.3f pitch %.3f eye %d %d %d prims %zu\n", f,
                    (unsigned long long)fr.number, (int)fr.game_cam_valid, h * 57.2958f, p * 57.2958f, fr.game_cam[0],
                    -fr.game_cam[1], fr.game_cam[4], fr.prims.size());
            float fw[3] = {sinf(h) * cosf(p), sinf(p), -cosf(h) * cosf(p)}, rt[3] = {cosf(h), 0, sinf(h)};
            float up[3] = {rt[1] * fw[2] - rt[2] * fw[1], rt[2] * fw[0] - rt[0] * fw[2], rt[0] * fw[1] - rt[1] * fw[0]};
            float eye[3] = {(float)fr.game_cam[0], (float)-fr.game_cam[1], (float)fr.game_cam[4]};
            for (size_t i = 0; i < fr.prims.size(); i++) {
                const CapPrim &q = fr.prims[i];
                bool all = q.nv > 0;
                for (int k = 0; k < q.nv; k++) all &= q.v[k].has3d;
                int x0 = 9999, x1 = -9999, y0 = 9999, y1 = -9999;
                for (int k = 0; k < q.nv; k++)
                    x0 = std::min<int>(x0, q.v[k].sx - q.off_x), x1 = std::max<int>(x1, q.v[k].sx - q.off_x),
                    y0 = std::min<int>(y0, q.v[k].sy - q.off_y), y1 = std::max<int>(y1, q.v[k].sy - q.off_y);
                fprintf(wdump, "P %zu %d tp %03x cl %04x uv %d,%d tex %d semi %d scr %d %d %d %d |", i, all, q.tpage & 0x1ff,
                        q.clut, q.v[0].u, q.v[0].v, (int)q.textured, (int)q.semi, x0, y0, x1, y1);
                if (all && fr.game_cam_valid)
                    for (int k = 0; k < q.nv; k++) {
                        float c[3] = {q.v[k].x, -q.v[k].y, q.v[k].z};  // right, up, forward
                        fprintf(wdump, " %.0f %.0f %.0f", eye[0] + rt[0] * c[0] + up[0] * c[1] + fw[0] * c[2],
                                eye[1] + rt[1] * c[0] + up[1] * c[1] + fw[1] * c[2], eye[2] + rt[2] * c[0] + up[2] * c[1] + fw[2] * c[2]);
                    }
                fprintf(wdump, "\n");
                fprintf(wdump, "C %zu", i);  // the vertices' colours
                for (int k = 0; k < q.nv; k++) fprintf(wdump, " %d %d %d", q.v[k].r, q.v[k].g, q.v[k].b);
                fprintf(wdump, "\n");
            }
        }
        game::pre_frame();
        cpu_run_frame();
        game::post_frame();
        if (f == g_swap_disc_frame) {
            bool ok = frontend_change_disc();
            printf("disc change: %d -> now disc %d\n", (int)ok, frontend_disc_number());
        }
        if (f == g_save_state_frame) printf("save state %s: %d\n", g_save_state.c_str(), (int)state_save(g_save_state.c_str()));
        if (f + 1 == g_calls_to) {
            FILE *cf = fopen("calls.txt", "w");
            for (auto &c : g_call_hist) fprintf(cf, "%08x %u\n", c.first, c.second);
            fclose(cf);
        }
        for (int rf : g_ramdump_frames)
            if (rf == f) {
                char nm[256];
                snprintf(nm, sizeof nm, "ram_%05d.bin", f);
                FILE *rfp = fopen(nm, "wb");
                if (rfp) { fwrite(M.ram, 1, RAM_SIZE, rfp); fclose(rfp); }
            }
        s16 tmp[2048 * 2];
        int got;
        while ((got = spu_fetch(tmp, 2048)) > 0) {
            if (g_wav) fwrite(tmp, 4, got, g_wav);
            if (got < 2048) break;
        }
        if (shot_every > 0 && f % shot_every == 0 && shot) {
            std::vector<u32> px;
            int w, h;
            display_to_rgba(px, w, h);
            char nm[512];
            snprintf(nm, sizeof nm, "%s_%05d.bmp", shot, f);
            save_bmp(nm, px, w, h);
        }
    }
    auto t1 = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(t1 - t0).count();
    printf("ran %d frames in %.2fs (%.1f fps), pc=%08x\n", frames, secs, frames / secs, M.cpu.pc);
    if (shot && shot_every <= 0) {
        std::vector<u32> px;
        int w, h;
        display_to_rgba(px, w, h);
        save_bmp(shot, px, w, h);
    }
    if (vram_shot) save_vram_bmp(vram_shot);
    if (g_capdump) dump_capture(g_capdump);
    if (g_preview) preview_3d(g_preview);
    if (const char *sd = getenv("PSXVR_SPUDUMP")) {  // (development) the SPU RAM at the end of the run
        extern const u8 *spu_ram_pub();
        if (FILE *f = fopen(sd, "wb")) { fwrite(spu_ram_pub(), 1, 512 * 1024, f); fclose(f); }
    }
    extern void spu_dump_voices_pub();
    spu_dump_voices_pub();
    if (g_pc_sample || g_pcs_from >= 0) {
        std::vector<std::pair<u32, u32>> v(g_pc_hist.begin(), g_pc_hist.end());
        std::sort(v.begin(), v.end(), [](auto &a, auto &b) { return a.second > b.second; });
        for (size_t i = 0; i < v.size() && i < 25; i++) printf("  %08x %u\n", v[i].first, v[i].second);
        printf("GTE commands (address: executions):\n");
        for (auto &g : g_gte_hist) printf("  gte %08x %u\n", g.first, g.second);
    }
    return 0;
}

// ------------------------------------------------------------------ D3D11 presenter
static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static IDXGISwapChain *swap;
static ID3D11RenderTargetView *rtv;
static ID3D11Texture2D *frame_tex;
static ID3D11ShaderResourceView *frame_srv;
static ID3D11VertexShader *vs;
static ID3D11PixelShader *ps;
static ID3D11SamplerState *sampler;
static int tex_w = 0, tex_h = 0;
static HWND hwnd;

static const char *shader_src = R"(
Texture2D tex : register(t0);
SamplerState smp : register(s0);
struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VSOut vs_main(uint id : SV_VertexID) {
    VSOut o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uv;
    return o;
}
float4 ps_main(VSOut i) : SV_Target { return tex.Sample(smp, i.uv); }
)";

static bool d3d_init(HWND h) {
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = h;
    sd.SampleDesc.Count = 1;
    sd.Windowed = TRUE;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                             D3D11_SDK_VERSION, &sd, &swap, &dev, nullptr, &ctx)))
        return false;
    ID3D11Texture2D *bb;
    swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
    dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();
    ID3DBlob *vsb, *psb, *err;
    if (FAILED(D3DCompile(shader_src, strlen(shader_src), nullptr, nullptr, nullptr, "vs_main", "vs_5_0", 0, 0, &vsb,
                          &err)))
        return false;
    if (FAILED(D3DCompile(shader_src, strlen(shader_src), nullptr, nullptr, nullptr, "ps_main", "ps_5_0", 0, 0, &psb,
                          &err)))
        return false;
    dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &ps);
    D3D11_SAMPLER_DESC smp = {};
    smp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    smp.AddressU = smp.AddressV = smp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&smp, &sampler);
    return true;
}

static void d3d_resize() {
    if (!swap) return;
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    rtv->Release();
    swap->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, 0);
    ID3D11Texture2D *bb;
    swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb);
    dev->CreateRenderTargetView(bb, nullptr, &rtv);
    bb->Release();
}

static void d3d_present_frame() {
    std::vector<u32> px;
    int w, h;
    display_to_rgba(px, w, h);
    if (w != tex_w || h != tex_h) {
        if (frame_srv) frame_srv->Release();
        if (frame_tex) frame_tex->Release();
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        dev->CreateTexture2D(&td, nullptr, &frame_tex);
        dev->CreateShaderResourceView(frame_tex, nullptr, &frame_srv);
        tex_w = w;
        tex_h = h;
    }
    ctx->UpdateSubresource(frame_tex, 0, nullptr, px.data(), w * 4, 0);
    RECT rc;
    GetClientRect(hwnd, &rc);
    float cw = (float)(rc.right - rc.left), ch = (float)(rc.bottom - rc.top);
    // 4:3 letterbox
    float vw = cw, vh = cw * 3.0f / 4.0f;
    if (vh > ch) { vh = ch; vw = ch * 4.0f / 3.0f; }
    D3D11_VIEWPORT vp = {(cw - vw) / 2, (ch - vh) / 2, vw, vh, 0, 1};
    float black[4] = {0, 0, 0, 1};
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->ClearRenderTargetView(rtv, black);
    ctx->RSSetViewports(1, &vp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &frame_srv);
    ctx->PSSetSamplers(0, 1, &sampler);
    ctx->Draw(3, 0);
    swap->Present(0, 0);
}

// ------------------------------------------------------------------ audio
// Audio output device: --audio "<name part>" picks a device; in VR mode we prefer the headset.
std::string g_audio_filter;
bool g_audio_prefer_vr = false;

static std::wstring pick_audio_device() {
    IMMDeviceEnumerator *en = nullptr;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                (void **)&en)))
        return L"";
    auto name_of = [](IMMDevice *d) {
        std::wstring name;
        IPropertyStore *ps;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
            PROPVARIANT v;
            PropVariantInit(&v);
            if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.pwszVal) name = v.pwszVal;
            PropVariantClear(&v);
            ps->Release();
        }
        return name;
    };
    IMMDevice *def = nullptr;
    if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &def))) {
        logf("audio: default device: %ls", name_of(def).c_str());
        def->Release();
    }
    std::wstring chosen, chosen_name;
    IMMDeviceCollection *col = nullptr;
    if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) {
        UINT n = 0;
        col->GetCount(&n);
        static const wchar_t *vr_words[] = {L"Index", L"Rift", L"Oculus", L"Quest", L"Meta", L"Steam Streaming",
                                            L"Virtual Desktop", L"Pico", L"Vive", L"HMD", L"Reverb", L"Bigscreen",
                                            L"Pimax", L"VR"};
        std::wstring filt(g_audio_filter.begin(), g_audio_filter.end());
        for (UINT i = 0; i < n; i++) {
            IMMDevice *d;
            if (FAILED(col->Item(i, &d))) continue;
            LPWSTR id = nullptr;
            d->GetId(&id);
            std::wstring name = name_of(d);
            logf("audio: device %u: %ls", i, name.c_str());
            bool match = false;
            if (!filt.empty()) match = name.find(filt) != std::wstring::npos;
            else if (g_audio_prefer_vr)
                for (auto w : vr_words) match |= name.find(w) != std::wstring::npos;
            if (match && chosen.empty() && id) { chosen = id; chosen_name = name; }
            if (id) CoTaskMemFree(id);
            d->Release();
        }
        col->Release();
    }
    en->Release();
    if (!chosen.empty()) logf("audio: using %ls", chosen_name.c_str());
    else logf("audio: using the Windows default device");
    return chosen;
}

struct AudioOut : IXAudio2VoiceCallback {
    IXAudio2 *xa = nullptr;
    IXAudio2MasteringVoice *master = nullptr;
    IXAudio2SourceVoice *voice = nullptr;
    std::vector<std::vector<s16>> bufs;
    int next = 0;
    bool init() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        HRESULT hr = XAudio2Create(&xa, 0, XAUDIO2_DEFAULT_PROCESSOR);
        if (FAILED(hr)) { logf("audio: XAudio2Create failed %08x", (unsigned)hr); return false; }
        std::wstring dev = pick_audio_device();
        hr = xa->CreateMasteringVoice(&master, 0, 0, 0, dev.empty() ? nullptr : dev.c_str());
        if (FAILED(hr) && !dev.empty()) hr = xa->CreateMasteringVoice(&master);
        if (FAILED(hr)) { logf("audio: CreateMasteringVoice failed %08x", (unsigned)hr); return false; }
        WAVEFORMATEX wf = {};
        wf.wFormatTag = WAVE_FORMAT_PCM;
        wf.nChannels = 2;
        wf.nSamplesPerSec = 44100;
        wf.wBitsPerSample = 16;
        wf.nBlockAlign = 4;
        wf.nAvgBytesPerSec = 44100 * 4;
        if (FAILED(xa->CreateSourceVoice(&voice, &wf, 0, 2.0f, this))) return false;
        bufs.resize(8);
        voice->Start();
        return true;
    }
    void pump() {
        // the sound waiting beyond what is queued kept at most 100 ms (cut back to 33 ms)
        int pend = spu_pending();
        if (pend > 4410) spu_drop(pend - 1470);
        XAUDIO2_VOICE_STATE st;
        voice->GetState(&st);
        while (st.BuffersQueued < 4) {
            auto &b = bufs[next];
            b.resize(735 * 2);
            spu_fetch(b.data(), 735);
            XAUDIO2_BUFFER xb = {};
            xb.AudioBytes = (UINT32)(b.size() * 2);
            xb.pAudioData = (const BYTE *)b.data();
            voice->SubmitSourceBuffer(&xb);
            next = (next + 1) % (int)bufs.size();
            st.BuffersQueued++;
        }
    }
    void STDMETHODCALLTYPE OnVoiceProcessingPassStart(UINT32) override {}
    void STDMETHODCALLTYPE OnVoiceProcessingPassEnd() override {}
    void STDMETHODCALLTYPE OnStreamEnd() override {}
    void STDMETHODCALLTYPE OnBufferStart(void *) override {}
    void STDMETHODCALLTYPE OnBufferEnd(void *) override {}
    void STDMETHODCALLTYPE OnLoopEnd(void *) override {}
    void STDMETHODCALLTYPE OnVoiceError(void *, HRESULT) override {}
};

// ------------------------------------------------------------------ input
// The player's pad (DualSense read directly over HID, else XInput: gamepad.cpp) becomes the DualShock in port 1 through
// the game module's mapping (game::map_pad, editable in the VR Options); the keyboard adds the digital buttons.
// Keyboard: arrows = D-pad, Enter = Start, Backspace = Select, X / Z / C / V = Cross / Circle / Square / Triangle,
// Q / E = L1 / R1, 1 / 3 = L2 / R2.
static u16 poll_input() {
    u16 b = 0;
    auto key = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    if (GetForegroundWindow() == hwnd) {
        if (key(VK_UP)) b |= PAD_UP;
        if (key(VK_DOWN)) b |= PAD_DOWN;
        if (key(VK_LEFT)) b |= PAD_LEFT;
        if (key(VK_RIGHT)) b |= PAD_RIGHT;
        if (key(VK_RETURN)) b |= PAD_START;
        if (key(VK_BACK)) b |= PAD_SEL;
        if (key('X')) b |= PAD_X;
        if (key('Z')) b |= PAD_CIR;
        if (key('C')) b |= PAD_SQR;
        if (key('V')) b |= PAD_TRI;
        if (key('Q')) b |= PAD_L1;
        if (key('E')) b |= PAD_R1;
        if (key('1')) b |= PAD_L2;
        if (key('3')) b |= PAD_R2;
    }
    gamepad::State gs = gamepad::poll();
    u16 pb = 0;
    game::map_pad(gs, pb, g_pads[0]);  // also the vibration and the trigger resistance
    return b | pb;
}

static LRESULT CALLBACK wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_DESTROY: PostQuitMessage(0); return 0;
    case WM_SIZE: d3d_resize(); return 0;
    default: return DefWindowProcA(h, msg, wp, lp);
    }
}

// ------------------------------------------------------------------ services for the VR frontend
static AudioOut g_audio;
void frontend_get_frame(std::vector<u32> &px, int &w, int &h) { display_to_rgba(px, w, h); }
bool frontend_audio_init() { return g_audio.init(); }
void frontend_audio_pump() { g_audio.pump(); }
u16 frontend_poll_xinput() { return poll_input(); }  // keyboard part is inactive without a focused window

// Snapshot for analysis (desktop: F5; VR: from the VR Options): the whole machine state (loadable with --load-state),
// the 3D capture of the last frame, a screenshot and the caller's notes, as states/<name>.*  Returns the name.
std::string frontend_snapshot(const std::string &notes) {
    CreateDirectoryA("states", nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[64];
    snprintf(name, sizeof name, "states/snap_%04d%02d%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    std::string base = name;
    bool ok = state_save((base + ".st").c_str());
    if (g_capture) dump_capture((base + "_cap.txt").c_str());
    std::vector<u32> px;
    int w, h;
    display_to_rgba(px, w, h);
    save_bmp((base + ".bmp").c_str(), px, w, h);
    if (FILE *f = fopen((base + ".txt").c_str(), "w")) {
        fprintf(f, "state %s\nport1 %d\ngte_h_override %d\n%s\n", ok ? "ok" : "FAILED", g_pads[0].type, g_gte_h_override,
                notes.c_str());
        fclose(f);
    }
    logf("snapshot %s (%s)", base.c_str(), ok ? "ok" : "failed");
    return base.substr(7);
}

int vr_main(int argc, char **argv);  // vr/vr_main.cpp

int main(int argc, char **argv) {
    int frames = -1, shot_every = 0;
    const char *shot = nullptr, *vram_shot = nullptr;
    std::string input, cue;
    int disc_wanted = 0;
    bool vr = false;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--frames" && i + 1 < argc) {
            frames = atoi(argv[++i]);
            psx::g_log_name = "psxvr_test.log";  // test runs keep the game's own log
        }
        else if (a == "--shot" && i + 1 < argc) shot = argv[++i];
        else if (a == "--shot-every" && i + 1 < argc) shot_every = atoi(argv[++i]);
        else if (a == "--vram" && i + 1 < argc) vram_shot = argv[++i];
        else if (a == "--rawaudio" && i + 1 < argc) g_wav = fopen(argv[++i], "wb");
        else if (a == "--logcd") psx::g_log_cd = true;
        else if (a == "--input" && i + 1 < argc) input = argv[++i];
        else if (a == "--input-file" && i + 1 < argc) {  // the input script from a file (long scripts exceed the command line)
            if (FILE *inf = fopen(argv[++i], "rb")) {
                char buf[4096];
                size_t got;
                while ((got = fread(buf, 1, sizeof buf, inf)) > 0) input.append(buf, got);
                fclose(inf);
                while (!input.empty() && (unsigned char)input.back() < 32) input.pop_back();
            }
        }
        else if (a == "--cue" && i + 1 < argc) cue = argv[++i];
        else if (a == "--trace") g_trace = true;
        else if (a == "--pcs") g_pc_sample = true;
        else if (a == "--pcs-from" && i + 1 < argc) g_pcs_from = atoi(argv[++i]);
        else if (a == "--trace-pc" && i + 1 < argc) {
            for (char *t = strtok(argv[++i], ","); t; t = strtok(nullptr, ",")) cpu_add_hook((u32)strtoul(t, nullptr, 16), trace_pc_hook);
        }
        else if (a == "--calls" && i + 1 < argc) sscanf(argv[++i], "%d,%d", &g_calls_from, &g_calls_to);
        else if (a == "--rwatch" && i + 1 < argc) {
            sscanf(argv[++i], "%x-%x@%d", &g_rwatch_range[0], &g_rwatch_range[1], &g_rwatch_frame);
            g_rwatch_range[0] &= 0x1fffffff;
            g_rwatch_range[1] &= 0x1fffffff;
        }
        else if (a == "--watch" && i + 1 < argc) {
            extern u32 g_watch_lo_pub(u32, u32);
            unsigned lo, hi;
            if (sscanf(argv[++i], "%x-%x", &lo, &hi) == 2) g_watch_lo_pub(lo & 0x1fffffff, hi & 0x1fffffff);
        }
        else if (a == "--poke" && i + 1 < argc) {
            unsigned ad, val;
            int fr = 0;
            const char *arg = argv[++i];
            if (sscanf(arg, "%x=%i@%d", &ad, (int *)&val, &fr) >= 2) g_pokes.push_back({ad, (u16)val, fr, strchr(arg, '!') != nullptr});
        }
        else if (a == "--ramdump" && i + 1 < argc) {
            for (char *t = strtok(argv[++i], ","); t; t = strtok(nullptr, ",")) g_ramdump_frames.push_back(atoi(t));
        }
        else if (a == "--gte-h" && i + 1 < argc) g_gte_h_override = (u16)atoi(argv[++i]);
        else if (a == "--view-log") game::g_view_log = true;
        else if (a == "--view-abs" && i + 1 < argc) {  // yaw_deg,pitch_deg: absolute head (game heading, as in a snapshot's
            float y = 0, p = 0;                           // view_game_yaw_deg / head_pitch_deg)
            sscanf(argv[++i], "%f,%f", &y, &p);
            g_view_abs_deg[0] = y, g_view_abs_deg[1] = p, g_view_abs_set = true;
        }
        else if (a == "--view" && i + 1 < argc) {  // yaw_deg,pitch_deg: fixed head orientation (testing)
            float y = 0, p = 0;
            sscanf(argv[++i], "%f,%f", &y, &p);
            g_mc_view[0] = y * 0.0174533f; g_mc_view[1] = p * 0.0174533f; g_mc_view_on = true;
        }
        else if (a == "--preview3d" && i + 1 < argc) g_preview = argv[++i], g_pgxp = g_capture = true;
        else if (a == "--capdump" && i + 1 < argc) g_capdump = argv[++i], g_pgxp = g_capture = true;
        else if (a == "--logbios") g_log_bios = true;
        else if (a == "--level" && i + 1 < argc) g_level_k = (float)atof(argv[++i]);
        else if (a == "--logspu") psx::g_log_spu = true;  // development: every sound started
        else if (a == "--cpu-cycles" && i + 1 < argc) g_cpu_instr_cycles = (u32)std::max(1, atoi(argv[++i]));
        else if (a == "--cpu-cpi" && i + 1 < argc) g_cpu_cpi_q8 = (u32)std::max(64.0, atof(argv[++i]) * 256.0);  // e.g. 1.5
        else if ((a == "--port1" || a == "--port2") && i + 1 < argc) {  // none | digital | dualshock | guncon
            std::string t = argv[++i];
            int type = t == "none" ? PAD_NONE : t == "digital" ? PAD_DIGITAL : t == "guncon" ? PAD_GUNCON : PAD_DUALSHOCK;
            g_port_types[a == "--port1" ? 0 : 1] = type;
        }
        else if (a == "--save-state" && i + 1 < argc) {  // file@frame (headless): the whole machine state
            std::string v = argv[++i];
            size_t at = v.rfind('@');
            g_save_state = v.substr(0, at);
            g_save_state_frame = at == std::string::npos ? 0 : atoi(v.c_str() + at + 1);
        }
        else if (a == "--load-state" && i + 1 < argc) g_load_state = argv[++i];
        else if (a == "--disc" && i + 1 < argc) disc_wanted = atoi(argv[++i]);  // 1 | 2: boot from that disc
        else if (a == "--swap-disc" && i + 1 < argc) g_swap_disc_frame = atoi(argv[++i]);
        else if (a == "--script-port" && i + 1 < argc) g_script_port = atoi(argv[++i]) == 2 ? 1 : 0;
        else if (a == "--vr") vr = true;
        else if (a == "--audio" && i + 1 < argc) g_audio_filter = argv[++i];
    }
    if (cue.empty()) cue = find_cue();
    if (disc_wanted > 0 && !cue.empty()) {
        std::string c = disc_cue(cue, disc_wanted);
        if (c.empty()) { fprintf(stderr, "disc %d not found next to %s\n", disc_wanted, cue.c_str()); return 1; }
        cue = c;
    }
    if (cue.empty()) {
        MessageBoxA(nullptr,
                    "Disc image not found: put your own copy of the game (.cue + .bin) next to the program.",
                    GAME_TITLE, MB_OK);
        return 1;
    }
    if (!boot(cue)) {
        fprintf(stderr, "boot failed (cue: %s)\n", cue.c_str());
        return 1;
    }
    if (!g_load_state.empty() && !state_load(g_load_state.c_str())) {
        fprintf(stderr, "cannot load state %s\n", g_load_state.c_str());
        return 1;
    }
    if (getenv("PSXVR_EVLOG")) psx::bios_dump_events();
    if (getenv("PSXVR_WORLD_DUMP")) g_pgxp = g_capture = true;  // (development) the dump needs the capture
    game::install_capture_hooks();
    if (g_mc_view_on) game::set_view(g_mc_view[0], g_mc_view[1]);
    if (g_view_abs_set) game::set_view_abs(g_view_abs_deg[0] * 0.0174533f, g_view_abs_deg[1] * 0.0174533f);
    if (frames >= 0) return run_headless(frames, shot, vram_shot, input, shot_every);
    if (vr) return vr_main(argc, argv);
    {
        void vr_options_load();
        vr_options_load();  // vr_options.ini: the pad settings
    }

    WNDCLASSA wc = {};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = "RDEVR";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassA(&wc);
    RECT r = {0, 0, 960, 720};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    hwnd = CreateWindowA("RDEVR", GAME_TITLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                         CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                         wc.hInstance, nullptr);
    if (!d3d_init(hwnd)) {
        MessageBoxA(hwnd, "Direct3D 11 init failed", GAME_TITLE, MB_OK);
        return 1;
    }
    AudioOut audio;
    bool have_audio = audio.init();

    using clk = std::chrono::steady_clock;
    const auto frame_dur = std::chrono::nanoseconds(1000000000 / FRAME_HZ);
    auto next = clk::now();
    MSG msg;
    while (!M.quit) {
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) M.quit = true;
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }
        g_pad_buttons = poll_input();
        game::pre_frame();
        cpu_run_frame();
        game::post_frame();
        if (have_audio) audio.pump();
        d3d_present_frame();
        {
            static bool f5_was = false;
            bool f5 = GetForegroundWindow() == hwnd && (GetAsyncKeyState(VK_F5) & 0x8000);
            if (f5 && !f5_was) frontend_snapshot("desktop");
            f5_was = f5;
            static bool f9_was = false;  // F9: put the other disc in
            bool f9 = GetForegroundWindow() == hwnd && (GetAsyncKeyState(VK_F9) & 0x8000);
            if (f9 && !f9_was) frontend_change_disc();
            f9_was = f9;
        }
        next += frame_dur;
        auto now = clk::now();
        if (next > now) std::this_thread::sleep_until(next);
        else if (now - next > std::chrono::milliseconds(100)) next = now;
    }
    return 0;
}
