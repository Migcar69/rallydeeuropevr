// DualSense over HID (USB report 0x01 / Bluetooth report 0x31; output report 0x02 / 0x31 with its CRC) and XInput.
// Report layouts as documented by the community (Linux hid-playstation, SDL): input data from byte 1 (USB) or 2 (BT):
// LX LY RX RY L2 R2 seq buttons0 (hat, square, cross, circle, triangle) buttons1 (L1 R1 L2 R2 create options L3 R3)
// buttons2 (PS, touchpad, mute). Output common block: valid flags, motors (right = small / high, left = large / low),
// right / left trigger effect (mode, parameters), lightbar.
#include "gamepad.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>

#include "../core/psx.h"

namespace gamepad {
namespace {

std::mutex mtx;
State cur;
std::atomic<bool> started{false}, quit{false};
std::thread reader;

// output wanted (the reader thread sends it when it changes)
struct Out {
    uint8_t small = 0, large = 0;
    uint8_t trig_mode[2] = {0, 0}, trig_start[2] = {0, 0}, trig_force[2] = {0, 0};  // [0] left, [1] right
    uint8_t lr = 0, lg = 0, lb = 0;
    bool light = false;
    bool operator==(const Out &o) const { return memcmp(this, &o, sizeof *this) == 0; }
};
Out want, sent;
bool out_dirty = true;
uint8_t bt_seq = 0;

uint32_t crc32(const uint8_t *p, size_t n, uint32_t c = 0xffffffffu) {
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1)));
    }
    return c;
}

struct Dev {
    HANDLE h = INVALID_HANDLE_VALUE;
    bool bt = false;
    int in_len = 0, out_len = 0;
    std::string path;
};

bool open_dualsense(Dev &d) {
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsA(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    SP_DEVICE_INTERFACE_DATA ifd = {sizeof ifd};
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailA(set, &ifd, nullptr, 0, &need, nullptr);
        std::string buf(need + 8, '\0');
        auto *det = (SP_DEVICE_INTERFACE_DETAIL_DATA_A *)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_A);
        if (!SetupDiGetDeviceInterfaceDetailA(set, &ifd, det, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileA(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES at = {sizeof at};
        // 0x0ce6 DualSense, 0x0df2 DualSense Edge (the PS VR2 Sense controllers are 0x0e45 / 0x0e46: not pads)
        if (HidD_GetAttributes(h, &at) && at.VendorID == 0x054c && (at.ProductID == 0x0ce6 || at.ProductID == 0x0df2)) {
            PHIDP_PREPARSED_DATA pp = nullptr;
            HIDP_CAPS caps = {};
            if (HidD_GetPreparsedData(h, &pp)) {
                HidP_GetCaps(pp, &caps);
                HidD_FreePreparsedData(pp);
            }
            // the gamepad collection (usage page 1, usage 5)
            if (caps.UsagePage == 1 && caps.Usage == 5 && caps.InputReportByteLength >= 10) {
                d.h = h;
                d.in_len = caps.InputReportByteLength;
                d.out_len = caps.OutputReportByteLength;
                d.bt = caps.InputReportByteLength > 64;  // USB 64, Bluetooth 78
                d.path = det->DevicePath;
                found = true;
                break;
            }
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    if (found && d.bt) {
        // over Bluetooth the pad sends short reports until a feature report (calibration, 0x05) is read
        uint8_t fr[41] = {0x05};
        HidD_GetFeature(d.h, fr, sizeof fr);
    }
    return found;
}

void send_output(Dev &d, const Out &o) {
    uint8_t common[47] = {};
    common[0] = 0x01 | 0x02 | 0x04 | 0x08;  // compatible vibration, haptics select, right / left trigger effect
    common[1] = o.light ? 0x04 : 0;         // lightbar
    common[2] = o.small;                    // motor right (small, high frequency)
    common[3] = o.large;                    // motor left (large, low frequency)
    for (int t = 0; t < 2; t++) {
        uint8_t *e = common + (t == 1 ? 10 : 21);  // right trigger effect at 10, left at 21
        e[0] = o.trig_mode[t];
        if (o.trig_mode[t] == 0x01) e[1] = o.trig_start[t], e[2] = o.trig_force[t];
    }
    common[37] = 0x04;  // valid_flag2: compatible vibration v2 (newer firmware)
    common[44] = o.lr, common[45] = o.lg, common[46] = o.lb;
    DWORD wr = 0;
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!d.bt) {
        uint8_t rep[64] = {0x02};
        memcpy(rep + 1, common, sizeof common);
        int len = std::max(48, std::min<int>(64, d.out_len));
        if (!WriteFile(d.h, rep, len, &wr, &ov) && GetLastError() == ERROR_IO_PENDING) WaitForSingleObject(ov.hEvent, 100);
    } else {
        uint8_t rep[78] = {0x31};
        rep[1] = (uint8_t)(bt_seq << 4);
        bt_seq = (bt_seq + 1) & 15;
        rep[2] = 0x10;
        memcpy(rep + 3, common, sizeof common);
        uint8_t hdr = 0xa2;
        uint32_t c = crc32(&hdr, 1);
        c = ~crc32(rep, 74, c);
        rep[74] = (uint8_t)c, rep[75] = (uint8_t)(c >> 8), rep[76] = (uint8_t)(c >> 16), rep[77] = (uint8_t)(c >> 24);
        if (!WriteFile(d.h, rep, 78, &wr, &ov) && GetLastError() == ERROR_IO_PENDING) WaitForSingleObject(ov.hEvent, 100);
    }
    CloseHandle(ov.hEvent);
}

float axis(uint8_t v) {
    float f = ((int)v - 128) / 127.0f;
    return std::max(-1.0f, std::min(1.0f, f));
}

void parse(const uint8_t *r, int n, bool bt, State &s) {
    s = State();
    s.kind = DUALSENSE;
    s.bluetooth = bt;
    const uint8_t *p;
    if (r[0] == 0x01 && n >= 64) p = r + 1;                       // USB
    else if (r[0] == 0x31 && n >= 12) p = r + 2;                  // Bluetooth, full report
    else if (r[0] == 0x01 && n >= 10) {                           // Bluetooth, short report
        s.lx = axis(r[1]), s.ly = -axis(r[2]), s.rx = axis(r[3]), s.ry = -axis(r[4]);
        uint8_t b0 = r[5], b1 = r[6], b2 = r[7];
        s.l2 = r[8] / 255.0f, s.r2 = r[9] / 255.0f;
        int hat = b0 & 15;
        s.up = hat == 7 || hat == 0 || hat == 1, s.right = hat >= 1 && hat <= 3;
        s.down = hat >= 3 && hat <= 5, s.left = hat >= 5 && hat <= 7;
        s.square = b0 & 0x10, s.cross = b0 & 0x20, s.circle = b0 & 0x40, s.triangle = b0 & 0x80;
        s.l1 = b1 & 1, s.r1 = b1 & 2, s.create = b1 & 0x10, s.options = b1 & 0x20, s.l3 = b1 & 0x40, s.r3 = b1 & 0x80;
        s.ps = b2 & 1, s.touch = b2 & 2;
        return;
    } else { s.kind = DUALSENSE; return; }
    s.lx = axis(p[0]), s.ly = -axis(p[1]), s.rx = axis(p[2]), s.ry = -axis(p[3]);
    s.l2 = p[4] / 255.0f, s.r2 = p[5] / 255.0f;
    uint8_t b0 = p[7], b1 = p[8], b2 = p[9];
    int hat = b0 & 15;
    s.up = hat == 7 || hat == 0 || hat == 1, s.right = hat >= 1 && hat <= 3;
    s.down = hat >= 3 && hat <= 5, s.left = hat >= 5 && hat <= 7;
    s.square = b0 & 0x10, s.cross = b0 & 0x20, s.circle = b0 & 0x40, s.triangle = b0 & 0x80;
    s.l1 = b1 & 1, s.r1 = b1 & 2, s.create = b1 & 0x10, s.options = b1 & 0x20, s.l3 = b1 & 0x40, s.r3 = b1 & 0x80;
    s.ps = b2 & 1, s.touch = b2 & 2, s.mute = b2 & 4;
}

bool read_xinput(State &s) {
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE xs = {};
        if (XInputGetState(i, &xs) != ERROR_SUCCESS) continue;
        const XINPUT_GAMEPAD &g = xs.Gamepad;
        s = State();
        s.kind = XINPUT;
        auto ax = [](SHORT v) { return std::max(-1.0f, std::min(1.0f, v / 32767.0f)); };
        s.lx = ax(g.sThumbLX), s.ly = ax(g.sThumbLY), s.rx = ax(g.sThumbRX), s.ry = ax(g.sThumbRY);
        s.l2 = g.bLeftTrigger / 255.0f, s.r2 = g.bRightTrigger / 255.0f;
        WORD w = g.wButtons;
        s.cross = w & XINPUT_GAMEPAD_A, s.circle = w & XINPUT_GAMEPAD_B, s.square = w & XINPUT_GAMEPAD_X;
        s.triangle = w & XINPUT_GAMEPAD_Y, s.l1 = w & XINPUT_GAMEPAD_LEFT_SHOULDER, s.r1 = w & XINPUT_GAMEPAD_RIGHT_SHOULDER;
        s.l3 = w & XINPUT_GAMEPAD_LEFT_THUMB, s.r3 = w & XINPUT_GAMEPAD_RIGHT_THUMB;
        s.up = w & XINPUT_GAMEPAD_DPAD_UP, s.down = w & XINPUT_GAMEPAD_DPAD_DOWN;
        s.left = w & XINPUT_GAMEPAD_DPAD_LEFT, s.right = w & XINPUT_GAMEPAD_DPAD_RIGHT;
        s.options = w & XINPUT_GAMEPAD_START, s.create = w & XINPUT_GAMEPAD_BACK;
        static uint8_t ls = 255, ll = 255;
        Out o;
        {
            std::lock_guard<std::mutex> lk(mtx);
            o = want;
        }
        if (o.small != ls || o.large != ll) {
            XINPUT_VIBRATION v = {(WORD)(o.large * 257), (WORD)(o.small * 257)};
            XInputSetState(i, &v);
            ls = o.small, ll = o.large;
        }
        return true;
    }
    return false;
}

void reader_main() {
    Dev d;
    auto next_try = std::chrono::steady_clock::now();
    uint8_t buf[128];
    OVERLAPPED ov = {};
    ov.hEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    bool pending = false;
    while (!quit) {
        if (d.h == INVALID_HANDLE_VALUE) {
            if (std::chrono::steady_clock::now() >= next_try) {
                if (open_dualsense(d)) {
                    psx::logf("gamepad: DualSense (%s)", d.bt ? "Bluetooth" : "USB");
                    std::lock_guard<std::mutex> lk(mtx);
                    out_dirty = true;
                }
                next_try = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            }
            if (d.h == INVALID_HANDLE_VALUE) {
                State s;
                bool x = read_xinput(s);
                {
                    std::lock_guard<std::mutex> lk(mtx);
                    cur = x ? s : State();
                }
                Sleep(4);
                continue;
            }
        }
        // output when it changed (or every 2 s: the pad forgets the trigger effects after a reconnect)
        {
            static auto last_out = std::chrono::steady_clock::now();
            Out o;
            bool send;
            {
                std::lock_guard<std::mutex> lk(mtx);
                o = want;
                send = out_dirty || !(o == sent) || std::chrono::steady_clock::now() - last_out > std::chrono::seconds(2);
                out_dirty = false;
                sent = o;
            }
            if (send) {
                send_output(d, o);
                last_out = std::chrono::steady_clock::now();
            }
        }
        DWORD got = 0;
        if (!pending) {
            ResetEvent(ov.hEvent);
            if (ReadFile(d.h, buf, std::min<int>(sizeof buf, d.in_len), &got, &ov)) {
                pending = false;
            } else if (GetLastError() == ERROR_IO_PENDING) {
                pending = true;
            } else {
                psx::logf("gamepad: DualSense lost");
                CloseHandle(d.h);
                d = Dev();
                continue;
            }
        }
        if (pending) {
            DWORD w = WaitForSingleObject(ov.hEvent, 8);
            if (w == WAIT_TIMEOUT) continue;
            if (!GetOverlappedResult(d.h, &ov, &got, FALSE)) {
                psx::logf("gamepad: DualSense lost");
                CancelIo(d.h);
                CloseHandle(d.h);
                d = Dev();
                pending = false;
                continue;
            }
            pending = false;
        }
        if (got > 0) {
            State s;
            parse(buf, (int)got, d.bt, s);
            std::lock_guard<std::mutex> lk(mtx);
            cur = s;
        }
    }
    if (d.h != INVALID_HANDLE_VALUE) {
        Out off;
        send_output(d, off);
        CancelIo(d.h);
        CloseHandle(d.h);
    }
    CloseHandle(ov.hEvent);
}

void start() {
    bool f = false;
    if (started.compare_exchange_strong(f, true)) reader = std::thread(reader_main);
}

}  // namespace

State fallback;
bool fallback_on = false;

State poll() {
    start();
    std::lock_guard<std::mutex> lk(mtx);
    if (cur.kind == NONE && fallback_on) return fallback;
    return cur;
}

bool pad_connected() {
    start();
    std::lock_guard<std::mutex> lk(mtx);
    return cur.kind != NONE;
}

void set_fallback(const State &s, bool on) {
    std::lock_guard<std::mutex> lk(mtx);
    fallback = s;
    fallback.kind = MOTION;
    fallback_on = on;
}

void set_rumble(uint8_t motor_small, uint8_t motor_large) {
    start();
    std::lock_guard<std::mutex> lk(mtx);
    want.small = motor_small ? 255 : 0;  // the DualShock's small motor is on / off
    want.large = motor_large;
}

void set_trigger(bool right, float start_pos, float force) {
    std::lock_guard<std::mutex> lk(mtx);
    int t = right ? 1 : 0;
    if (force <= 0.01f) {
        want.trig_mode[t] = 0;
        want.trig_start[t] = want.trig_force[t] = 0;
    } else {
        want.trig_mode[t] = 0x01;  // continuous resistance from a position
        want.trig_start[t] = (uint8_t)std::lround(std::max(0.0f, std::min(1.0f, start_pos)) * 255);
        want.trig_force[t] = (uint8_t)std::lround(std::max(0.0f, std::min(1.0f, force)) * 255);
    }
}

void set_lightbar(uint8_t r, uint8_t g, uint8_t b) {
    std::lock_guard<std::mutex> lk(mtx);
    want.light = true;
    want.lr = r, want.lg = g, want.lb = b;
}

void shutdown() {
    if (!started) return;
    {
        std::lock_guard<std::mutex> lk(mtx);
        want = Out();
    }
    quit = true;
    if (reader.joinable()) reader.join();
    XINPUT_VIBRATION v = {0, 0};
    for (DWORD i = 0; i < 4; i++) XInputSetState(i, &v);
}

const char *describe() {
    State s = poll();
    return s.kind == DUALSENSE ? (s.bluetooth ? "DualSense (Bluetooth)" : "DualSense (USB)") : s.kind == XINPUT ? "XInput" : s.kind == MOTION ? "VR controllers" : "none";
}

}  // namespace gamepad
