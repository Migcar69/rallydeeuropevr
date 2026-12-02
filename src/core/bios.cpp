// High-level emulation of the PS1 kernel (BIOS) services used by the game.
#include "psx.h"
#include "state.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <string>
#include <vector>
#include <cstring>

namespace psx {
bool g_log_bios = false;

// (declared in psx.h)
void memcard_init(const std::string &path);
int mc_open(const std::string &name, u32 mode);
int mc_read(int fd, u32 dst, u32 len);
int mc_write(int fd, u32 src, u32 len);
int mc_seek(int fd, s32 off, int whence);
int mc_close(int fd);
bool mc_is_async(int fd);
u32 mc_firstfile(const std::string &pattern, u32 dirent);
u32 mc_nextfile(u32 dirent);
bool mc_erase(const std::string &name);
bool mc_rename(const std::string &a, const std::string &b);
void mc_format();
void mc_raw_read(int sector, u32 dst);
void mc_raw_write(int sector, u32 src);
void pad_bios_vblank(u32 dest);
void pad_bios_initpad_vblank(u32 buf1, u32 buf2);
bool cdrom_read_file(const std::string &path, std::vector<u8> &out);

#define R M.cpu.r
enum { V0 = 2, V1, A0, A1, A2, A3, T0 = 8, T1 = 9, SP = 29, RA = 31 };

static std::string guest_str(u32 a, size_t max = 256) {
    std::string s;
    for (size_t i = 0; i < max; i++) {
        char ch = (char)read8(a + (u32)i);
        if (!ch) break;
        s += ch;
    }
    return s;
}

// ---------------------------------------------------------------- tables
// The kernel function tables live in RAM in a real system and some libraries patch them.
// We fill them with sentinels; a patched entry makes us jump to guest code instead.
constexpr u32 TBL_A = 0x200, TBL_B = 0x874, TBL_C = 0x674;
static u32 sentinel(int t, int n) { return 0xbfc10000u + (u32)t * 0x400 + (u32)n * 4; }

// ---------------------------------------------------------------- events
struct Event {
    u32 cls, spec, mode, func;
    u32 status;  // 0 = free, 0x1000 disabled, 0x2000 enabled, 0x4000 ready
};
static Event events[64];

static u32 open_event(u32 cls, u32 spec, u32 mode, u32 func) {
    for (int i = 0; i < 64; i++) {
        if (events[i].status == 0) {
            events[i] = {cls, spec, mode, func, 0x1000};
            return 0xf1000000u | i;
        }
    }
    return 0xffffffff;
}

static Event *ev(u32 h) {
    u32 i = h & 0xffff;
    if ((h & 0xffff0000u) != 0xf1000000u || i >= 64 || events[i].status == 0) return nullptr;
    return &events[i];
}

// Returns whether an enabled event took it.
bool deliver_event(u32 cls, u32 spec) {
    bool taken = false;
    for (auto &e : events) {
        if (e.status != 0x2000 || e.cls != cls || e.spec != spec) continue;
        taken = true;
        if (e.mode == 0x2000) e.status = 0x4000;
        else if (e.mode == 0x1000 && e.func) cpu_call(e.func, 0, 0);
    }
    return taken;
}

// Events requested by asynchronous operations (the memory card's), delivered at a VBlank after the one in which they
// were requested - never in the same interrupt: a game that asks the card from its VBlank callback and clears its "done"
// flags afterwards in the main loop (Medal of Honor's save screen) saw the answer before the clear and waited forever
// ("Checking MEMORY CARD..."); on the console the card answers milliseconds later. An event nobody has enabled yet
// is kept for up to 30 VBlanks instead of being lost.
struct Deferred { u32 cls, spec, vbl, tries; };
static std::vector<Deferred> deferred_events;
static u32 vblank_count = 0;
void defer_event(u32 cls, u32 spec) { deferred_events.push_back({cls, spec, vblank_count, 0}); }
static void card_done_events() { defer_event(0xf0000011, 4); defer_event(0xf4000001, 4); }

// ---------------------------------------------------------------- heap
static u32 heap_base = 0, heap_size = 0;
static std::map<u32, u32> heap_used;  // addr -> size

static u32 do_malloc(u32 size) {
    size = (size + 7) & ~7u;
    u32 a = heap_base;
    for (auto &kv : heap_used) {
        if (kv.first >= a + size) break;
        a = std::max(a, kv.first + kv.second);
    }
    if (a + size > heap_base + heap_size) {
        logf("malloc(%u) failed", size);
        return 0;
    }
    heap_used[a] = size;
    return a;
}

static void do_free(u32 a) { heap_used.erase(a); }

// The kernel's own small heap (C(08) SysInitMemory, B(00) alloc_kernel_memory, B(01) free_kernel_memory): libapi's
// SetConf (Metal Gear Solid at start) re-creates the kernel's event and thread tables in it. Unimplemented, the
// allocation returned garbage and the game cleared and filled its "tables" over the A-function table at 0x200 (thread
// status 0x1000 every 192 bytes): the next A() call jumped to 0x1000 and the game ran into nothing. Bump allocation
// (the kernel never gives it back in practice), by default 0xe000..0xffff as the real kernel's.
static u32 kheap_base = 0xa000e000, kheap_size = 0x2000, kheap_used = 0;
static u32 kernel_alloc(u32 size) {
    size = (size + 3) & ~3u;
    if (kheap_used + size > kheap_size) {
        logf("alloc_kernel_memory(%u) failed", size);
        return 0;
    }
    u32 a = kheap_base + kheap_used;
    kheap_used += size;
    for (u32 i = 0; i < size; i += 4) write32(a + i, 0);
    return a;
}

// ---------------------------------------------------------------- interrupt state
static u32 hook_jmpbuf = 0;   // SetCustomExitFromException
static bool clear_pad = true;
static bool clear_rcnt[4] = {true, true, true, true};
static u32 pad_dest = 0;      // OutdatedPadInitAndStart buffer
static u32 initpad_buf[2] = {0, 0};  // InitPad(buf1, siz1, buf2, siz2): raw controller replies per port
static bool pad_started = false;
static Cpu saved_ctx;          // unused (kept for the savestate layout)
static bool in_exception = false;

// ---------------------------------------------------------------- threads, in RAM as in the real kernel
// The kernel keeps the threads in RAM (psx-spx "Kernel (BIOS)"): [0x108] -> TCBH, whose first word points to the
// current TCB; [0x110] -> the TCB array ([0x114] = its size), 0xc0 bytes each: +0 status (0x1000 free, 0x4000 used),
// +8 r0..r31, +0x88 epc (where the thread resumes), +0x8c hi, +0x90 lo, +0x94 sr, +0x98 cause. An exception saves the
// interrupted registers in the current TCB and ReturnFromException restores the current TCB: a game can switch
// thread inside its interrupt handler by writing [TCBH] and the TCB fields (Metal Gear Solid's multitasking), so the
// HLE kernel uses those same structures (keeping the threads in the program, the switch never happened and MGS stood
// still on a black screen in its idle thread). OpenThread / ChangeThread / CloseThread work on them too.
constexpr u32 TCB_SIZE = 0xc0;
static u32 tcb_current() {
    u32 h = read32(0x108);
    return h ? read32(h) : 0;
}
static void tcb_store(u32 t, const Cpu &c, u32 resume_pc) {
    for (int i = 1; i < 32; i++) write32(t + 8 + i * 4, c.r[i]);
    write32(t + 8, 0);
    write32(t + 0x88, resume_pc);
    write32(t + 0x8c, c.hi);
    write32(t + 0x90, c.lo);
    write32(t + 0x94, c.sr);
    write32(t + 0x98, c.cause);
}
static void tcb_restore(u32 t, Cpu &c) {
    for (int i = 1; i < 32; i++) c.r[i] = read32(t + 8 + i * 4);
    c.r[0] = 0;
    c.hi = read32(t + 0x8c);
    c.lo = read32(t + 0x90);
    u32 sr = read32(t + 0x94);
    c.sr = (sr & ~0xfu) | ((sr >> 2) & 0xf);  // rfe
    c.pc = read32(t + 0x88);
}
// The kernel's default tables (boot, SYSTEM.CNF TCB = 4): TCB 0 is the running boot thread. Games calling SetConf
// make their own (in the kernel heap) and point 0x108 / 0x110 to them.
static void make_thread_tables(u32 tcbh, u32 tcbs, u32 n) {
    write32(tcbh, tcbs);
    write32(tcbh + 4, 0);
    for (u32 i = 0; i < n * TCB_SIZE; i += 4) write32(tcbs + i, 0);
    for (u32 i = 0; i < n; i++) write32(tcbs + i * TCB_SIZE, i ? 0x1000 : 0x4000);
    write32(0x108, 0x80000000u | (tcbh & 0x1fffffff));
    write32(0x10c, 8);
    write32(0x110, 0x80000000u | (tcbs & 0x1fffffff));
    write32(0x114, n * TCB_SIZE);
}

static void return_from_exception() {
    Cpu &c = M.cpu;
    if (u32 t = tcb_current()) tcb_restore(t, c);
    else {  // no thread table (should not happen): the copy taken at the exception
        u32 sr = saved_ctx.sr;
        c = saved_ctx;
        c.sr = (sr & ~0xfu) | ((sr >> 2) & 0xf);
        c.pc = saved_ctx.epc;
    }
    in_exception = false;
}

static void run_intrp_chains();
void bios_exception() {
    Cpu &c = M.cpu;
    u32 code = (c.cause >> 2) & 31;
    if (code == 8) {  // syscall
        u32 fn = c.r[A0];
        u32 sr = (c.sr & ~0xfu) | ((c.sr >> 2) & 0xf);  // as after rfe
        if (fn == 1) {  // EnterCriticalSection
            c.r[V0] = (sr & 0x401) == 0x401;
            sr &= ~0x401u;
        } else if (fn == 2) {  // ExitCriticalSection
            sr |= 0x401;
        } else if (fn != 0) {
            logf("syscall %u", fn);
        }
        c.sr = sr;
        c.pc = c.epc + 4;
        return;
    }
    if (code != 0) {
        logf("exception %u at %08x", code, c.epc);
        c.sr = (c.sr & ~0xfu) | ((c.sr >> 2) & 0xf);
        c.pc = c.epc + 4;
        return;
    }
    // Hardware interrupt: the interrupted registers go to the current thread's TCB (RAM)
    saved_ctx = c;
    if (u32 t = tcb_current()) tcb_store(t, c, c.epc);
    in_exception = true;
    // The real kernel runs its interrupt handling on its own stack. The interrupted code's stack may be in the
    // scratchpad (Alien Resurrection draws with sp = 0x1f8003xx): handlers called on it overwrote the game's
    // scratchpad data (its subdivision grid -> polygons with a corner at (-1, 255)). Handlers get a kernel stack;
    // return_from_exception / the hook buffer restore the interrupted sp.
    constexpr u32 KERNEL_IRQ_SP = 0x8000e000;
    c.r[SP] = KERNEL_IRQ_SP;
    u32 pend = M.i_stat & M.i_mask;
    run_intrp_chains();

    if (pend & (1u << IRQ_VBLANK)) {
        if (pad_started && pad_dest) pad_bios_vblank(pad_dest);
        if (pad_started && initpad_buf[0]) pad_bios_initpad_vblank(initpad_buf[0], initpad_buf[1]);
        deliver_event(0xf2000003, 2);
        if (clear_pad) M.i_stat &= ~(1u << IRQ_VBLANK);
        vblank_count++;
        auto evs = deferred_events;
        deferred_events.clear();
        for (auto &e : evs) {
            if (e.vbl + 1 >= vblank_count) { deferred_events.push_back(e); continue; }  // asked in this VBlank: the next
            bool took = deliver_event(e.cls, e.spec);
            static const bool evlog = getenv("PSXVR_EVLOG") != nullptr;
            if (evlog) logf("vblank %u: event %08x %04x (asked at %u) %s", vblank_count, e.cls, e.spec, e.vbl, took ? "delivered" : "kept");
            if (!took && ++e.tries < 30) deferred_events.push_back(e);
        }
    }
    for (int t = 0; t < 3; t++) {
        if (pend & (1u << (IRQ_TMR0 + t))) {
            deliver_event(0xf2000000u + t, 2);
            if (clear_rcnt[t]) M.i_stat &= ~(1u << (IRQ_TMR0 + t));
        }
    }

    if (hook_jmpbuf) {
        // longjmp into the hook buffer; the handler ends with ReturnFromException
        u32 b = hook_jmpbuf;
        c.pc = read32(b + 0);
        c.r[SP] = read32(b + 4);
        c.r[30] = read32(b + 8);
        for (int i = 0; i < 8; i++) c.r[16 + i] = read32(b + 12 + i * 4);
        c.r[28] = read32(b + 44);
        c.r[V0] = 1;
        return;
    }
    return_from_exception();
}

// ---------------------------------------------------------------- printf
static std::string guest_printf(u32 fmt_addr, int first_arg) {
    std::string fmt = guest_str(fmt_addr, 1024), out;
    int argn = first_arg;
    auto arg = [&]() -> u32 {
        u32 v = argn < 4 ? R[A0 + argn] : read32(R[SP] + argn * 4);
        argn++;
        return v;
    };
    for (size_t i = 0; i < fmt.size(); i++) {
        if (fmt[i] != '%') { out += fmt[i]; continue; }
        std::string spec = "%";
        i++;
        while (i < fmt.size() && strchr("-+ #0123456789.lh", fmt[i])) {
            if (fmt[i] != 'l' && fmt[i] != 'h') spec += fmt[i];
            i++;
        }
        if (i >= fmt.size()) break;
        char cv = fmt[i];
        char buf[512];
        if (cv == 's') { spec += 's'; snprintf(buf, sizeof buf, spec.c_str(), guest_str(arg()).c_str()); }
        else if (cv == '%') { buf[0] = '%'; buf[1] = 0; }
        else { spec += cv; snprintf(buf, sizeof buf, spec.c_str(), arg()); }
        out += buf;
    }
    return out;
}

// ---------------------------------------------------------------- dispatch
static void ret(u32 v) { R[V0] = v; }

// Exec: the executable returns to a small trampoline in kernel RAM that calls A(0xFE) (internal: back to Exec's caller)
constexpr u32 EXEC_RETURN = 0x80000600;
static std::vector<u32> exec_stack;
static void exec_return() {
    if (exec_stack.empty()) { logf("Exec return without Exec"); return; }
    u32 h = exec_stack.back();
    exec_stack.pop_back();
    R[RA] = read32(h + 0x28); R[SP] = read32(h + 0x2c); R[30] = read32(h + 0x30);
    R[28] = read32(h + 0x34); R[16] = read32(h + 0x38);
    R[V0] = 1;
    M.cpu.pc = R[RA];
}

// Threads (OpenThread / ChangeThread / CloseThread) on the TCBs in RAM (see tcb_current). Handles are 0xff000000 + index.
struct Thread { bool used; Cpu regs; };
static Thread threads[16];   // unused (kept for the savestate layout)
static int cur_thread = 0;   // unused
static u32 tcb_count() { return read32(0x114) / TCB_SIZE; }
static u32 tcb_at(u32 i) { return read32(0x110) + i * TCB_SIZE; }
static void change_thread(u32 h) {
    Cpu &c = M.cpu;
    u32 i = h & 0xffff;
    u32 cur = tcb_current();
    if ((h & 0xffff0000u) != 0xff000000u || i >= tcb_count() || read32(tcb_at(i)) != 0x4000 || !cur) {
        R[V0] = 0; c.pc = R[RA]; return;
    }
    // as the real ChangeThread (a syscall): the caller resumes after the call with v0 = 1, its sr as an exception
    // would have pushed it (restored by rfe)
    Cpu saved = c;
    saved.r[V0] = 1;
    saved.sr = (c.sr & ~0x3fu) | ((c.sr << 2) & 0x3f);
    tcb_store(cur, saved, c.r[RA]);
    write32(read32(0x108), tcb_at(i));
    tcb_restore(tcb_at(i), c);
}

// Interrupt handler chains (SysEnqIntRP): {next, func2, func1, pad}; func1 tests, func2 handles.
static u32 intrp_head[4] = {0, 0, 0, 0};
static void run_intrp_chains() {
    for (int p = 0; p < 4; p++) {
        int guard = 0;
        for (u32 e = intrp_head[p]; e && guard < 32; e = read32(e), guard++) {
            u32 f1 = read32(e + 8), f2 = read32(e + 4);
            u32 r = 1;
            if (f1) { cpu_call(f1, 0, 0); r = R[V0]; }
            if (r && f2) cpu_call(f2, r, 0);
        }
    }
}

// Exec(headerbuf, param1, param2): run a loaded executable; it returns 1 to the caller when the program returns
static void do_exec(u32 h) {
    u32 pc0 = read32(h + 0x00), gp0 = read32(h + 0x04);
    u32 b_addr = read32(h + 0x18), b_size = read32(h + 0x1c);
    u32 s_addr = read32(h + 0x20), s_size = read32(h + 0x24);
    for (u32 i = 0; i < b_size; i += 4) write32(b_addr + i, 0);
    // saved context, as the real kernel does (ra, sp, fp, gp, s0 at +0x28)
    write32(h + 0x28, R[RA]); write32(h + 0x2c, R[SP]); write32(h + 0x30, R[30]);
    write32(h + 0x34, R[28]); write32(h + 0x38, R[16]);
    exec_stack.push_back(h);
    if (s_addr) { R[SP] = s_addr + s_size; R[30] = R[SP]; }
    R[28] = gp0;
    R[A0] = R[A1];
    R[A1] = R[A2];
    R[RA] = EXEC_RETURN;
    logf("Exec pc=%08x gp=%08x sp=%08x", pc0, gp0, R[SP]);
    M.cpu.pc = pc0;
}

static u32 rand_seed = 0x24040001;

static void bios_a(u32 n) {
    switch (n) {
    case 0x13: {  // setjmp
        u32 b = R[A0];
        write32(b, R[RA]); write32(b + 4, R[SP]); write32(b + 8, R[30]);
        for (int i = 0; i < 8; i++) write32(b + 12 + i * 4, R[16 + i]);
        write32(b + 44, R[28]);
        ret(0);
        break;
    }
    case 0x14: {  // longjmp
        u32 b = R[A0];
        R[RA] = read32(b); R[SP] = read32(b + 4); R[30] = read32(b + 8);
        for (int i = 0; i < 8; i++) R[16 + i] = read32(b + 12 + i * 4);
        R[28] = read32(b + 44);
        ret(R[A1]);
        break;
    }
    case 0x17: {  // strcmp
        std::string a = guest_str(R[A0], 4096), b = guest_str(R[A1], 4096);
        int r = strcmp(a.c_str(), b.c_str());
        ret((u32)(r < 0 ? -1 : r > 0 ? 1 : 0));
        break;
    }
    case 0x18: {  // strncmp (libcd checks the "CD001" volume descriptor with it)
        int r = 0;
        for (u32 i = 0; i < R[A2]; i++) {
            u8 a = read8(R[A0] + i), b = read8(R[A1] + i);
            if (a != b) { r = a < b ? -1 : 1; break; }
            if (!a) break;
        }
        ret((u32)r);
        break;
    }
    case 0x16: {  // strncat
        u32 d = R[A0], e = d;
        while (read8(e)) e++;
        u32 i = 0;
        for (; i < R[A2]; i++) { u8 ch = read8(R[A1] + i); if (!ch) break; write8(e + i, ch); }
        write8(e + i, 0);
        ret(d);
        break;
    }
    case 0x1a: {  // strncpy
        u32 d = R[A0], s = R[A1];
        bool end = false;
        for (u32 i = 0; i < R[A2]; i++) { u8 ch = end ? 0 : read8(s + i); if (!ch) end = true; write8(d + i, ch); }
        ret(d);
        break;
    }
    case 0x1d:    // rindex
    case 0x1f: {  // strrchr (the game takes file names apart with it)
        u32 s = R[A0], r = 0;
        u8 c = (u8)R[A1], ch;
        while (true) { ch = read8(s); if (ch == c) r = s; if (!ch) break; s++; }
        ret(r);
        break;
    }
    case 0x20: {  // strpbrk
        std::string set = guest_str(R[A1]);
        u32 s = R[A0], r = 0;
        for (u8 ch; (ch = read8(s)) != 0; s++) if (set.find((char)ch) != std::string::npos) { r = s; break; }
        ret(r);
        break;
    }
    case 0x21:    // strspn
    case 0x22: {  // strcspn
        std::string set = guest_str(R[A1]);
        u32 s = R[A0], k = 0;
        for (u8 ch; (ch = read8(s + k)) != 0; k++)
            if ((set.find((char)ch) != std::string::npos) != (n == 0x21)) break;
        ret(k);
        break;
    }
    case 0x24: {  // strstr
        std::string a = guest_str(R[A0], 1 << 16), b = guest_str(R[A1], 4096);
        size_t at = a.find(b);
        ret(at == std::string::npos ? 0 : R[A0] + (u32)at);
        break;
    }
    case 0x1c:    // index
    case 0x1e: {  // strchr
        u32 s = R[A0];
        u8 c = (u8)R[A1], ch;
        u32 r = 0;
        while (true) { ch = read8(s); if (ch == c) { r = s; break; } if (!ch) break; s++; }
        ret(r);
        break;
    }
    case 0x2c: {  // memcmp
        int r = 0;
        for (u32 i = 0; i < R[A2]; i++) {
            u8 a = read8(R[A0] + i), b = read8(R[A1] + i);
            if (a != b) { r = (int)a - (int)b; break; }
        }
        ret((u32)r);
        break;
    }
    case 0x2d: {  // memchr
        u32 r = 0;
        for (u32 i = 0; i < R[A2]; i++) if (read8(R[A0] + i) == (u8)R[A1]) { r = R[A0] + i; break; }
        ret(r);
        break;
    }
    case 0x2e: {  // memmove
        u32 d = R[A0], s = R[A1], n = R[A2];
        if (d < s) for (u32 i = 0; i < n; i++) write8(d + i, read8(s + i));
        else for (u32 i = n; i-- > 0;) write8(d + i, read8(s + i));
        ret(d);
        break;
    }
    case 0x19: {  // strcpy
        u32 d = R[A0], s = R[A1];
        u8 ch;
        do { ch = read8(s++); write8(d++, ch); } while (ch);
        ret(R[A0]);
        break;
    }
    case 0x1b: ret((u32)guest_str(R[A0], 1 << 20).size()); break;  // strlen
    case 0x25: ret((u32)toupper((int)(R[A0] & 0xff))); break;
    case 0x26: ret((u32)tolower((int)(R[A0] & 0xff))); break;
    case 0x28: for (u32 i = 0; i < R[A1]; i++) write8(R[A0] + i, 0); ret(R[A0]); break;  // bzero
    case 0x2a: for (u32 i = 0; i < R[A2]; i++) write8(R[A0] + i, read8(R[A1] + i)); ret(R[A0]); break;
    case 0x2b: for (u32 i = 0; i < R[A2]; i++) write8(R[A0] + i, (u8)R[A1]); ret(R[A0]); break;
    case 0x33: ret(do_malloc(R[A0])); break;
    case 0x34: do_free(R[A0]); break;
    case 0x37: {  // calloc
        u32 sz = R[A0] * R[A1];
        u32 p = do_malloc(sz);
        for (u32 i = 0; i < sz; i++) write8(p + i, 0);
        ret(p);
        break;
    }
    case 0x38: {  // realloc
        u32 old = R[A0], sz = R[A1];
        u32 osz = heap_used.count(old) ? heap_used[old] : 0;
        u32 p = do_malloc(sz);
        for (u32 i = 0; i < std::min(sz, osz); i++) write8(p + i, read8(old + i));
        if (old) do_free(old);
        ret(p);
        break;
    }
    case 0x39:  // InitHeap
        heap_base = R[A0];
        heap_size = R[A1];
        heap_used.clear();
        break;
    case 0x3f: logf("printf: %s", guest_printf(R[A0], 1).c_str()); break;
    case 0x43: do_exec(R[A0]); return;  // Exec(headerbuf, param1, param2): run a loaded executable
    case 0x51: {  // LoadExec(filename, stackbase, stackoffset): load a PS-X EXE from the CD and run it
        std::string name = guest_str(R[A0]);
        std::string path = name;
        size_t c = path.find(':');
        if (c != std::string::npos) path = path.substr(c + 1);
        while (!path.empty() && (path[0] == '\\' || path[0] == '/')) path.erase(0, 1);
        size_t sc = path.find(';');
        if (sc != std::string::npos) path = path.substr(0, sc);
        std::vector<u8> exe;
        if (!cdrom_read_file(path, exe) || exe.size() < 0x800 || memcmp(exe.data(), "PS-X EXE", 8) != 0) {
            logf("LoadExec(%s): cannot load", name.c_str());
            ret(0);
            M.cpu.pc = R[RA];
            return;
        }
        // the kernel keeps the header in its own memory; 0x80000620.. is free in the HLE kernel area
        constexpr u32 H = 0x80000620;
        for (u32 i = 0; i < 0x3c; i += 4) { u32 w; memcpy(&w, exe.data() + 0x10 + i, 4); write32(H + i, w); }
        u32 t_addr = read32(H + 0x08), t_size = read32(H + 0x0c);
        for (u32 i = 0; i < t_size && 0x800 + i < exe.size(); i++) write8(t_addr + i, exe[0x800 + i]);
        write32(H + 0x20, R[A1]);  // stack base / offset from the arguments
        write32(H + 0x24, R[A2]);
        logf("LoadExec(%s): %u bytes at %08x", name.c_str(), t_size, t_addr);
        R[A0] = H; R[A1] = 1; R[A2] = 0;
        do_exec(H);
        return;
    }
    case 0x71: break;  // _96_init (CD re-initialisation for the kernel's own file access)
    case 0x44: break;  // FlushCache
    case 0x2f: rand_seed = rand_seed * 0x41c64e6d + 0x3039; ret((rand_seed >> 16) & 0x7fff); break;  // rand
    case 0x30: rand_seed = R[A0]; break;  // srand
    case 0x9f: break;  // SetMemSize
    case 0xad: break;  // set_card_auto_format
    case 0x15: {  // strcat
        u32 d = R[A0], e = d;
        while (read8(e)) e++;
        for (u32 i = 0;; i++) { u8 ch = read8(R[A1] + i); write8(e + i, ch); if (!ch) break; }
        ret(d);
        break;
    }
    case 0x49: gpu_write_gp1(0x04000000); gpu_write_gp0(R[A0]); break;  // GPU_cw
    // bcopy(src, dst, len): memcpy with the arguments the other way round (from Resident Evil Survivor's core)
    case 0x27: for (u32 i = 0; i < R[A2]; i++) write8(R[A1] + i, read8(R[A0] + i)); ret(R[A1]); break;
    case 0x29: {  // bcmp(a, b, len): 0 if equal, else the difference of the first different bytes
        u32 r = 0;
        for (u32 i = 0; i < R[A2] && !r; i++) r = (u32)((int)read8(R[A0] + i) - (int)read8(R[A1] + i));
        ret(r);
        break;
    }
    // _card_status(slot) / _card_wait(slot): 1 = ready (reads and writes are done at once here)
    case 0x5c: case 0x5d: ret(1); break;
    case 0x70: break;  // _bu_init
    case 0x72: break;  // CdRemove
    case 0xab:  // _card_info
    case 0xac:  // _card_load
        defer_event(0xf4000001, 4);
        defer_event(0xf0000011, 4);
        ret(1);
        break;
    default: logf("BIOS A(%02x) unimplemented, ra=%08x", n, R[RA]); break;
    }
}

static void bios_b(u32 n) {
    switch (n) {
    case 0x00: ret(kernel_alloc(R[A0])); break;  // alloc_kernel_memory(size)
    case 0x01: ret(1); break;                    // free_kernel_memory(p): kept
    case 0x07: deliver_event(R[A0], R[A1]); break;  // DeliverEvent
    case 0x0e: {  // OpenThread(pc, sp, gp)
        u32 h = 0xffffffff;
        for (u32 i = 0, n = tcb_count(); i < n; i++) {
            u32 t = tcb_at(i);
            if (read32(t) != 0x1000) continue;
            for (u32 k = 0; k < TCB_SIZE; k += 4) write32(t + k, 0);
            write32(t, 0x4000);
            write32(t + 8 + 28 * 4, R[A2]);   // gp
            write32(t + 8 + 29 * 4, R[A1]);   // sp
            write32(t + 8 + 30 * 4, R[A1]);   // fp
            write32(t + 0x88, R[A0]);          // pc
            write32(t + 0x94, 0x404);          // sr: interrupts on after rfe, as the real kernel
            h = 0xff000000u | i;
            break;
        }
        ret(h);
        break;
    }
    case 0x0f: {  // CloseThread
        u32 i = R[A0] & 0xffff;
        if (i < tcb_count()) write32(tcb_at(i), 0x1000);
        ret(1);
        break;
    }
    case 0x10: if (g_log_bios) logf("ChangeThread %08x ra=%08x", R[A0], R[RA]); change_thread(R[A0]); return;  // ChangeThread
    case 0x08: ret(open_event(R[A0], R[A1], R[A2], R[A3])); break;
    case 0x09: if (Event *e = ev(R[A0])) e->status = 0; ret(1); break;
    case 0x0a: {  // WaitEvent
        Event *e = ev(R[A0]);
        if (e && e->status == 0x4000) { e->status = 0x2000; ret(1); }
        else ret(0);
        break;
    }
    case 0x0b: {  // TestEvent
        Event *e = ev(R[A0]);
        if (e && e->status == 0x4000) { e->status = 0x2000; ret(1); }
        else ret(0);
        break;
    }
    case 0x0c: if (Event *e = ev(R[A0])) e->status = 0x2000; ret(1); break;
    case 0x0d: if (Event *e = ev(R[A0])) e->status = 0x1000; ret(1); break;
    case 0x12:  // InitPad(buf1, siz1, buf2, siz2)
        initpad_buf[0] = R[A0];
        initpad_buf[1] = R[A2];
        logf("InitPad buf1=%08x/%u buf2=%08x/%u", R[A0], R[A1], R[A2], R[A3]);
        pad_started = true;  // this game never calls StartPad through the B table
        ret(1);
        break;
    case 0x13: pad_started = true; logf("StartPad"); ret(1); break;
    case 0x14: pad_started = false; break;
    case 0x15:  // OutdatedPadInitAndStart(type, dest, ...)
        pad_dest = R[A1];
        pad_started = true;
        ret(2);
        break;
    case 0x16: ret(pad_dest ? ~read32(pad_dest) : 0); break;
    case 0x17: return_from_exception(); return;  // no "jr ra"
    case 0x18: hook_jmpbuf = 0; break;
    case 0x19: hook_jmpbuf = R[A0]; break;
    case 0x32: ret((u32)mc_open(guest_str(R[A0]), R[A1])); break;
    case 0x33: ret((u32)mc_seek((int)R[A0], (s32)R[A1], (int)R[A2])); break;
    case 0x34: {
        int fd = (int)R[A0];
        int r = mc_read(fd, R[A1], R[A2]);
        // an asynchronous card file transfer ends with both the card's hardware and software events (as the other card
        // operations here): Medal of Honor's save waits for the software one (SwCARD) and hung on "Saving game"
        if (mc_is_async(fd)) { defer_event(0xf0000011, r >= 0 ? 4 : 0x8000); defer_event(0xf4000001, r >= 0 ? 4 : 0x8000); ret(0); }
        else ret((u32)r);
        break;
    }
    case 0x35: {
        int fd = (int)R[A0];
        if (fd == 0 || fd == 1) {  // tty
            static std::string line;
            for (u32 i = 0; i < R[A2]; i++) {
                char ch = (char)read8(R[A1] + i);
                if (ch == '\n') { logf("tty: %s", line.c_str()); line.clear(); }
                else line += ch;
            }
            ret(R[A2]);
            break;
        }
        int r = mc_write(fd, R[A1], R[A2]);
        // an asynchronous card file transfer ends with both the card's hardware and software events (as the other card
        // operations here): Medal of Honor's save waits for the software one (SwCARD) and hung on "Saving game"
        if (mc_is_async(fd)) { defer_event(0xf0000011, r >= 0 ? 4 : 0x8000); defer_event(0xf4000001, r >= 0 ? 4 : 0x8000); ret(0); }
        else ret((u32)r);
        break;
    }
    case 0x36: ret((u32)mc_close((int)R[A0])); break;
    case 0x38: logf("exit(%d)", R[A0]); M.quit = true; break;
    case 0x3f: logf("puts: %s", guest_str(R[A0]).c_str()); break;
    // The card's file system works through the card (the directory is read / written): on the console these calls end
    // with the card's "done" events like any card access, and games wait for them (Medal of Honor's save screen, after
    // firstfile("bu00:..."), hung on "Checking MEMORY CARD..." when a save was already on the card).
    case 0x41: mc_format(); card_done_events(); ret(1); break;
    case 0x42: {
        std::string nm = guest_str(R[A0]);
        u32 r = mc_firstfile(nm, R[A1]);
        if (nm.compare(0, 2, "bu") == 0) card_done_events();
        ret(r);
        break;
    }
    case 0x43: ret(mc_nextfile(R[A0])); break;
    case 0x44: {
        std::string a = guest_str(R[A0]);
        u32 r = mc_rename(a, guest_str(R[A1])) ? 1 : 0;
        if (a.compare(0, 2, "bu") == 0) card_done_events();
        ret(r);
        break;
    }
    case 0x45: {
        std::string nm = guest_str(R[A0]);
        u32 r = mc_erase(nm) ? 1 : 0;
        if (nm.compare(0, 2, "bu") == 0) card_done_events();
        ret(r);
        break;
    }
    case 0x4a: case 0x4b: case 0x4c: break;  // Init/Start/StopCard
    case 0x4e:  // write_card_sector(port, sector, src)
        mc_raw_write((int)R[A1], R[A2]);
        defer_event(0xf4000001, 4);
        defer_event(0xf0000011, 4);
        ret(1);
        break;
    case 0x4f:
        mc_raw_read((int)R[A1], R[A2]);
        defer_event(0xf4000001, 4);
        defer_event(0xf0000011, 4);
        ret(1);
        break;
    case 0x50: break;  // allow_new_card
    case 0x56: ret(TBL_C); break;
    case 0x57: ret(TBL_B); break;
    case 0x5b: clear_pad = R[A0] != 0; break;
    default: logf("BIOS B(%02x) unimplemented, ra=%08x", n, R[RA]); break;
    }
    M.cpu.pc = R[RA];
}

static void bios_c(u32 n) {
    switch (n) {
    case 0x08:  // SysInitMemory(addr, size): the kernel heap
        kheap_base = R[A0], kheap_size = R[A1], kheap_used = 0;
        // Only SetConf calls it: the real kernel then allocates new interrupt chains (ExCB, B(00)(0x20)), events
        // (EvCB) and threads in the fresh heap, and enqueues only its own handlers. The program's SysEnqIntRP
        // entries and events are gone. Kept, they pointed into the program that called SetConf: Dark Forces does
        // SetConf + LoadExec to switch between JEDI.EXE and its movie player SLUS_002.97, whose start clears its BSS
        // over JEDI's interrupt handler - the next interrupt ran into zeroed memory (stuck on "LOADING...").
        memset(intrp_head, 0, sizeof intrp_head);
        memset(events, 0, sizeof events);
        deferred_events.clear();
        ret(0);
        break;
    // EnqueueTimerAndVblankIrqs / EnqueueSyscallHandler / InitDefInt: the kernel's own interrupt setup (SetConf calls
    // them after re-creating its tables): the HLE kernel handles interrupts and syscalls itself, nothing to do
    case 0x00: case 0x01: case 0x0c: ret(0); break;
    case 0x0a:  // ChangeClearRCnt(t, flag) -> old
        if (R[A0] < 4) { ret(clear_rcnt[R[A0]]); clear_rcnt[R[A0]] = R[A1] != 0; }
        break;
    case 0x02: {  // SysEnqIntRP(prio, struct)
        u32 p = R[A0] & 3;
        u32 e = R[A1];
        for (u32 x = intrp_head[p]; x; x = read32(x)) if (x == e) { ret(0); return; }
        logf("SysEnqIntRP(%u, %08x) f2=%08x f1=%08x ra=%08x", p, e, read32(e + 4), read32(e + 8), R[RA]);
        write32(e, intrp_head[p]);
        intrp_head[p] = e;
        ret(0);
        break;
    }
    case 0x03: {  // SysDeqIntRP(prio, struct)
        u32 p = R[A0] & 3, e = R[A1];
        if (intrp_head[p] == e) intrp_head[p] = read32(e);
        else for (u32 x = intrp_head[p]; x; x = read32(x)) if (read32(x) == e) { write32(x, read32(e)); break; }
        ret(0);
        break;
    }
    default: logf("BIOS C(%02x) unimplemented, ra=%08x", n, R[RA]); break;
    }
}


bool bios_call(u32 p) {
    u32 n = R[T1] & 0xff;
    int t = p == 0xa0 ? 0 : p == 0xb0 ? 1 : 2;
    if (g_log_bios) logf("%c(%02x) a0=%08x a1=%08x a2=%08x ra=%08x", 'A' + t, n, R[A0], R[A1], R[A2], R[RA]);
    if (t == 0 && n == 0xfe && (M.cpu.pc & 0x1fffffff) == 0xa0 && (R[31] & 0x1fffffff) != 0) {
        if (!exec_stack.empty()) { exec_return(); return true; }
    }
    u32 tbl = t == 0 ? TBL_A : t == 1 ? TBL_B : TBL_C;
    u32 entry = read32(tbl + n * 4);
    if (entry != sentinel(t, (int)n) && entry != 0) {
        M.cpu.pc = entry;  // patched by the game
        return true;
    }
    M.cycles += 50;
    if (t == 0 && (n == 0x43 || n == 0x51)) { bios_a(n); return true; }  // Exec / LoadExec set their own pc
    if (t == 0) { bios_a(n); M.cpu.pc = R[RA]; }
    else if (t == 1) bios_b(n);
    else { bios_c(n); M.cpu.pc = R[RA]; }
    return true;
}

// The kernel's device table (DCBs, 0x50 bytes each: +0 name, +4 flags, +0x34 one of the device's functions), whose
// address and size the kernel keeps at 0x150 / 0x154. The file calls are served here directly, but libraries look the
// devices up there: Medal of Honor's firstfile wrapper returns "nothing found" without calling the kernel when "bu" is
// not in it, and the game then waited for a memory card event forever ("Checking MEMORY CARD..."). Written at boot,
// and on loading a state saved before it existed (0x150 empty).
static void write_device_table() {
    constexpr u32 TABLE = 0xb00, NAMES = 0xc00, STUB = 0xc40;
    static const char *names[3] = {"tty", "cdrom", "bu"};
    static const u32 flags[3] = {0x03, 0x14, 0x14};
    write32(STUB + 0, 0x03e00008);  // jr ra
    write32(STUB + 4, 0x00001021);  // addu v0, zero, zero
    for (int i = 0; i < 3; i++) {
        u32 n = NAMES + i * 0x10, d = TABLE + i * 0x50;
        for (int k = 0;; k++) { write8(n + k, (u8)names[i][k]); if (!names[i][k]) break; }
        for (int k = 0; k < 0x50; k += 4) write32(d + k, 0);
        write32(d + 0x00, 0x80000000u | n);
        write32(d + 0x04, flags[i]);
        for (int k = 0x14; k < 0x50; k += 4) write32(d + k, 0x80000000u | STUB);  // the device's functions
    }
    write32(0x150, 0x80000000u | TABLE);
    write32(0x154, 3 * 0x50);
}

void bios_init() {
    for (int i = 0; i < 0xc0; i++) write32(TBL_A + i * 4, sentinel(0, i));
    for (int i = 0; i < 0x60; i++) write32(TBL_B + i * 4, sentinel(1, i));
    for (int i = 0; i < 0x20; i++) write32(TBL_C + i * 4, sentinel(2, i));
    memset(events, 0, sizeof events);
    write32(EXEC_RETURN + 0, 0x240900fe);  // addiu t1, zero, 0xfe
    write32(EXEC_RETURN + 4, 0x08000028);  // j 0xa0
    write32(EXEC_RETURN + 8, 0x00000000);
    exec_stack.clear();
    memset(threads, 0, sizeof threads);
    cur_thread = 0;
    memset(intrp_head, 0, sizeof intrp_head);
    memcard_init("memcard0.mcd");
    write_device_table();
    kheap_base = 0xa000e000, kheap_size = 0x2000, kheap_used = 0;
    {   // the kernel's default thread tables, as at boot (4 TCBs)
        u32 tcbh = kernel_alloc(8);
        u32 tcbs = kernel_alloc(4 * TCB_SIZE);
        make_thread_tables(tcbh, tcbs, 4);
    }
    {
        constexpr u32 GC = 0xd00, CONF = 0xd40;  // free kernel RAM (device table 0xb00..0xc4f)
        write32(CONF + 0, 4);            // TCBs (SYSTEM.CNF defaults)
        write32(CONF + 4, 16);           // EvCBs
        write32(CONF + 8, 0x801ffff0);   // stack top
        const u32 code[] = {
            0x3c028000,  // lui   v0, 0x8000
            0x24420d48,  // addiu v0, v0, 0x0d48     (CONF + 8: SetConf writes to (hi << 16) + lo - 8)
            0x8c48fffc,  // lw    t0, -4(v0)          EvCB
            0x00000000,
            0xac880000,  // sw    t0, 0(a0)
            0x8c48fff8,  // lw    t0, -8(v0)          TCB
            0x00000000,
            0xaca80000,  // sw    t0, 0(a1)
            0x8c480000,  // lw    t0, 0(v0)           stack
            0x00000000,
            0x03e00008,  // jr    ra
            0xacc80000,  // sw    t0, 0(a2)
        };
        for (u32 i = 0; i < sizeof code / 4; i++) write32(GC + i * 4, code[i]);
        write32(TBL_A + 0x9d * 4, 0x80000000u | GC);
    }
}


// development (PSXVR_EVLOG): the kernel events (open ones) and the deferred ones
void bios_dump_events() {
    for (int i = 0; i < 64; i++)
        if (events[i].status)
            logf("event %d: class %08x spec %04x mode %04x status %04x func %08x", i, events[i].cls, events[i].spec, events[i].mode,
                 events[i].status, events[i].func);
    for (auto &d : deferred_events) logf("deferred: class %08x spec %04x", d.cls, d.spec);
}
void st_bios(StateIO &s) {
    // the deferred events as (class, spec), as before (states saved earlier still load); their VBlank of request is
    // taken as the current one on loading
    {
        std::vector<std::pair<u32, u32>> d;
        for (auto &e : deferred_events) d.push_back({e.cls, e.spec});
        s.pod(events); s.vec(d);
        if (!s.saving && read32(0x150) == 0) write_device_table();
        if (!s.saving) {
            deferred_events.clear();
            for (auto &e : d) deferred_events.push_back({e.first, e.second, vblank_count, 0});
        }
    } s.pod(heap_base); s.pod(heap_size); s.map(heap_used); s.pod(kheap_base); s.pod(kheap_size); s.pod(kheap_used);
    s.pod(hook_jmpbuf); s.pod(clear_pad); s.pod(clear_rcnt); s.pod(pad_dest); s.pod(initpad_buf); s.pod(pad_started);
    s.pod(saved_ctx); s.pod(in_exception); s.vec(exec_stack); s.pod(threads); s.pod(cur_thread); s.pod(intrp_head);
    s.pod(rand_seed);
}

}  // namespace psx
