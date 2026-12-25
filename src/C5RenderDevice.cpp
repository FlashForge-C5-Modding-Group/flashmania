// Creator 5 render device. The engine draws each frame in software as RGB565; this
// scales it to fill the panel, turned to its landscape side, and reads keyboards and
// gamepads straight from evdev. Included by Drawing.cpp, so no linux/input.h: its
// KEY_ macros would clash with the engine's own.
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/usbdevice_fs.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

namespace C5
{
// the panel is 480x800 portrait; the game sees it as 800x480 landscape
const int32 PANEL_W = 480, PANEL_H = 800, VIEW_W = 800, VIEW_H = 480;
const int32 MAX_INPUTS = 16;
const int32 MAX_SKIPPED = 16;
const uint64 RESCAN_NS = 2000000000ull; // look for new input devices every 2 s

uint32 *screen;
size_t screenBytes;
int32 stride = PANEL_W;
// Two pages when the framebuffer has them: each frame is drawn into the one not
// shown, then shown whole, so it never tears
int32 fbFd = -1;
struct fb_var_screeninfo fbVar;
int32 pages = 1, backPage;
uint32 *draw;
// The driver takes a page switch at the panel's next refresh and can't say when that
// is (FBIO_WAITFORVSYNC fails), so the old page is drawn into only once a whole
// refresh has passed since the switch: by then the panel has left it
const uint64 REFRESH_NS = 16666667ull + 500000ull;
uint64 switchNs;
// Better than waiting the worst case, read from the display controller through
// /dev/mem, read only (C5_DPU=0 leaves it alone). FlashForge's driver: its
// DC_RDMA_CHAIN_SITE (0x13050000 + 0x2204) shows a page's descriptor as soon as the
// switch is asked for, and goes back to its usual value at the refresh that takes
// it. Ingenic's (kernel 6.6): the chain site moves at once and stays, but
// DC_RDMA_SITE (+ 0x3110) is the address being scanned out, so the old page is free
// once that has left it.
const off_t DPU_PAGE    = 0x13052000;
const int32 CHAIN_SITE  = 0x204 / 4;
const int32 RDMA_SITE   = 0x1110 / 4;
volatile uint32 *dpu;
uint32 siteAsked; // FlashForge's driver: the value right after the switch was asked for
bool scanSite;    // Ingenic's driver: watch DC_RDMA_SITE
uint32 fbPhys, pageSpan;
int32 rotate = 1; // 1 matches GrumpyScreen's display_rotate: 1; 3 is the other way up

// RGB565 -> panel colour, with the fade's dimming. The game thread and the display
// thread each keep their own, so a fade can't change one mid-frame for the other.
struct Luts {
    float dim = -1;
    uint32 r[32], g[64], b[32];
};
Luts gameLuts, dispLuts;

int32 sourceX[VIEW_W];   // landscape column -> source column
int32 panelRow[VIEW_W];  // landscape column -> panel row
int32 sourceY[PANEL_W];  // panel column -> source row
int32 mapW, mapH;        // the source size the maps were made for
uint32 column[PANEL_W];
// The frame is put together here, in cached RAM, while the panel still shows the old
// page; only the copy out has to wait for it
uint32 frame[PANEL_W * PANEL_H];

// A full-screen image or video frame, scaled as it arrives to the game's own 400x240,
// so it's shown the same way as the game: a quarter of the work of the full view
const int32 IMAGE_W = VIEW_W / 2, IMAGE_H = VIEW_H / 2;
uint32 image[IMAGE_W * IMAGE_H];
bool32 imageReady;
// At 2x, each source column becomes one converted panel row, kept once and written
// out twice: half the RAM traffic of a whole frame. One for frames drawn inline, one
// for the display thread.
uint32 halfInline[VIEW_W / 2][PANEL_W];
uint32 dispHalf[VIEW_W / 2][PANEL_W];
uint32 (*halfRows)[PANEL_W] = halfInline;
// With a display thread, a 2x frame is handed over as it is (RGB565 or ARGB, at most
// 400x240) and converted there, on the other core. Three slots: one being filled, one
// ready, one being converted.
uint32 rawSlots[3][IMAGE_W * IMAGE_H];
struct RawFrame {
    int32 w, h;
    bool32 rgb565;
    float dim;
} rawInfo[3];
bool32 halfReady;

// The display thread: the game hands it each finished frame and carries on at its
// own 60 Hz. It waits for the panel to take the last page, copies the newest frame
// into the other, and asks for it. So the game never waits for the panel, and a
// frame is only dropped if the game itself is late. C5_THREAD=0 does it inline.
bool32 threaded;
volatile bool32 stopDisplay;
pthread_t displayThread;
pthread_mutex_t slotLock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t slotReady = PTHREAD_COND_INITIALIZER;
pthread_mutex_t pageLock = PTHREAD_MUTEX_INITIALIZER; // held while a page is drawn and asked for
int32 writeSlot, readySlot = -1, copyingSlot = -1;
int32 benchShown, benchReplaced;
uint64 benchIdle; // the game thread's wait for its 60 Hz clock

struct InputEvent {
    struct timeval time;
    uint16 type, code;
    int32 value;
};

// A pad, as a gamepad to the engine: the same as its SDL2 gamepad device, so the
// game shows pad buttons, reads the sticks and triggers as they are, and gives each
// pad its own player. The C5 code fills buttons and axes before the engine reads them.
struct Gamepad : RSDK::InputDevice {
    int32 buttons; // KEYMASK_ bits held now
    int32 latched; // pressed since the engine last looked, so a tap shorter than a frame counts
    float lx, ly, rx, ry; // -1 to 1, right and up positive
    float lt, rt;         // 0 to 1
    bool modeHeld;        // Mode/Guide, which stands for Esc (the dev menu)

    int32 masks, prevMasks;
    float prevAxes[6];

    void UpdateInput() override;
    void ProcessInput(int32 controllerID) override;
    void CloseDevice() override
    {
        active     = false;
        isAssigned = false;
    }
};

struct Input {
    int32 fd;
    char path[64];
    Gamepad *pad;               // NULL: a keyboard
    int32 absMin[6], absMax[6]; // ABS_X .. ABS_RZ
    bool rightStickZ;           // no ABS_RX: ABS_Z/ABS_RZ are the right stick, not the triggers
    bool analogTriggers;
};
Input inputs[MAX_INPUTS];
int32 inputCount;
// devices left out (the touchscreen): opening one can block in its driver, so once
char skipped[MAX_SKIPPED][64];
int32 skippedCount;
uint64 nextScanNs;
uint8 keyHeld[256]; // how many sources hold each virtual key

volatile sig_atomic_t quit;

uint64 targetNs, lastNs, nowNs;
bool32 bench;
int32 benchFrames;
uint64 benchStart, benchBusy, benchPoll, benchWait, benchSlow;
uint64 benchCopy, benchSwitch, benchSwitchWorst;
int32 benchSwitches;
uint64 lastFlipNs;

uint64 NowNs();
inline uint8 Clamp(int32 v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
extern uint64 videoNs;
extern int32 videoFrames;

// shows the page just drawn; the panel takes it at its next refresh
void ShowBackPage()
{
    if (pages < 2)
        return;
    fbVar.xoffset = 0;
    fbVar.yoffset = backPage * PANEL_H;
    uint32 before = dpu ? dpu[CHAIN_SITE] : 0;
    ioctl(fbFd, FBIOPAN_DISPLAY, &fbVar);
    switchNs  = NowNs();
    siteAsked = dpu && !scanSite ? dpu[CHAIN_SITE] : 0;
    if (siteAsked == before) // not what it does on the C5: wait the worst case
        siteAsked = 0;
    backPage ^= 1;
    draw = screen + backPage * PANEL_H * stride;
}

// waits, if it has to, until the page about to be drawn into is no longer shown
void WaitForBackPage()
{
    if (pages < 2 || !switchNs)
        return;
    uint64 now = NowNs();
    if (dpu && (siteAsked || scanSite)) {
        uint32 oldPage = fbPhys + backPage * pageSpan;
        auto takenNow  = [oldPage] {
            return scanSite ? dpu[RDMA_SITE] - oldPage >= pageSpan : dpu[CHAIN_SITE] != siteAsked;
        };
        // until the refresh takes the new page, polled every 0.1 ms, never past the worst case
        bool taken = takenNow();
        while (!taken && now - switchNs < REFRESH_NS) {
            struct timespec ts = { 0, 100000 };
            nanosleep(&ts, NULL);
            now   = NowNs();
            taken = takenNow();
        }
        // how long a switch takes, from asking to the refresh that takes it; one seen
        // already taken here only says it took less than this
        if (bench && taken) {
            uint64 took = now - switchNs;
            benchSwitch += took;
            if (took > benchSwitchWorst)
                benchSwitchWorst = took;
            benchSwitches++;
        }
        return;
    }
    if (now - switchNs < REFRESH_NS) {
        uint64 left       = REFRESH_NS - (now - switchNs);
        struct timespec ts = { 0, (long)left };
        nanosleep(&ts, NULL);
    }
}

uint64 NowNs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

void OnSignal(int sig)
{
    (void)sig;
    quit = 1;
}

// C5_PROFILE=<file>: sample the program counter, return address and thread every
// 2 ms of CPU time and write them there on exit (resolve the addresses with
// addr2line on the unstripped build)
const int32 PROF_MAX = 1 << 19;
uint32 *profSamples;
volatile int32 profCount;
const char *profPath;

void OnProfile(int sig, siginfo_t *info, void *ctx)
{
    (void)sig;
    (void)info;
    int32 i = __atomic_fetch_add(&profCount, 1, __ATOMIC_RELAXED);
    if (i < PROF_MAX) {
#if defined(__mips__)
        ucontext_t *uc         = (ucontext_t *)ctx;
        profSamples[i * 3]     = (uint32)uc->uc_mcontext.pc;
        profSamples[i * 3 + 1] = (uint32)uc->uc_mcontext.gregs[31];
#else // the program counter is only read on the printer
        (void)ctx;
#endif
        profSamples[i * 3 + 2] = (uint32)syscall(SYS_gettid);
    }
}

void StartProfile()
{
    profPath = getenv("C5_PROFILE");
    if (!profPath || !*profPath)
        return;
    profSamples = (uint32 *)calloc(PROF_MAX * 3, sizeof(uint32));
    if (!profSamples)
        return;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = OnProfile;
    sa.sa_flags     = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, NULL);
    struct itimerval tv = { { 0, 2000 }, { 0, 2000 } };
    setitimer(ITIMER_PROF, &tv, NULL);
}

void StopProfile()
{
    if (!profSamples)
        return;
    struct itimerval off = {};
    setitimer(ITIMER_PROF, &off, NULL);
    FILE *f = fopen(profPath, "w");
    if (f) {
        int32 n = profCount < PROF_MAX ? profCount : PROF_MAX;
        for (int32 i = 0; i < n; ++i)
            fprintf(f, "%08x %08x %u\n", profSamples[i * 3], profSamples[i * 3 + 1], profSamples[i * 3 + 2]);
        fclose(f);
    }
    free(profSamples);
    profSamples = NULL;
}

void BuildLuts(Luts &L, float dim)
{
    L.dim = dim;
    for (int32 i = 0; i < 32; ++i) {
        uint32 v = (uint32)((i * 255 / 31) * dim);
        L.r[i]   = 0xFF000000u | v << 16;
        L.b[i]   = v;
    }
    for (int32 i = 0; i < 64; ++i) L.g[i] = (uint32)((i * 255 / 63) * dim) << 8;
}

inline int32 PanelOffset(int32 lx, int32 ly)
{
    int32 px = rotate == 3 ? PANEL_W - 1 - ly : ly;
    int32 py = rotate == 3 ? lx : PANEL_H - 1 - lx;
    return py * stride + px;
}

// fills the landscape view with a w x h source, nearest pixel
void BuildMaps(int32 w, int32 h)
{
    mapW = w;
    mapH = h;
    for (int32 lx = 0; lx < VIEW_W; ++lx) {
        sourceX[lx]  = lx * w / VIEW_W;
        panelRow[lx] = PanelOffset(lx, 0) - PanelOffset(lx, 0) % stride;
    }
    for (int32 ly = 0; ly < VIEW_H; ++ly) sourceY[PanelOffset(0, ly) % stride] = ly * h / VIEW_H;
}

template <Luts &L> inline uint32 FromRGB565T(uint16 c) { return L.r[c >> 11] | L.g[(c >> 5) & 63] | L.b[c & 31]; }
template <Luts &L> inline uint32 FromARGBT(uint32 c)
{
    if (L.dim >= 1.0f)
        return 0xFF000000u | c;
    uint32 r = (uint32)(((c >> 16) & 0xFF) * L.dim), g = (uint32)(((c >> 8) & 0xFF) * L.dim), b = (uint32)((c & 0xFF) * L.dim);
    return 0xFF000000u | r << 16 | g << 8 | b;
}
inline uint32 FromRGB565(uint16 c) { return FromRGB565T<gameLuts>(c); }
inline uint32 FromARGB(uint32 c) { return FromARGBT<gameLuts>(c); }

// Each landscape column is a panel row. A column made of the same source column as
// the last is copied rather than converted again: at 2x, half of them.
// A source that fills the view at exactly 1x or 2x: the view is turned a quarter, so
// a source row becomes a panel column. Reading the source a column at a time misses
// the cache on every pixel, so this takes a strip of TILE source columns, reading each
// row's TILE pixels together, into TILE converted columns that stay in cache, then
// writes each out as `scale` panel rows.
const int32 TILE = 16;
uint32 strip[TILE][PANEL_W];

template <typename Pixel, uint32 (*convert)(Pixel)>
bool PresentTiled(int32 w, int32 h, int32 pitch, const Pixel *pixels, uint32 (*out)[PANEL_W])
{
    int32 scale = VIEW_W / w;
    if ((scale != 1 && scale != 2) || w * scale != VIEW_W || h * scale != VIEW_H || w % TILE)
        return false;
    for (int32 x0 = 0; x0 < w; x0 += TILE) {
        for (int32 y = 0; y < h; ++y) {
            const Pixel *src = pixels + y * pitch + x0;
            // panel column of this source row: rotate 1 runs ly 0..479 left to right,
            // rotate 3 the other way
            int32 px = rotate == 3 ? PANEL_W - scale - scale * y : scale * y;
            if (scale == 2) {
                for (int32 k = 0; k < TILE; ++k) {
                    uint32 c                = convert(src[k]);
                    out[x0 + k][px]     = c;
                    out[x0 + k][px + 1] = c;
                }
            }
            else {
                for (int32 k = 0; k < TILE; ++k) strip[k][px] = convert(src[k]);
            }
        }
        if (scale == 1)
            for (int32 k = 0; k < TILE; ++k) memcpy(frame + panelRow[x0 + k] / stride * PANEL_W, strip[k], PANEL_W * sizeof(uint32));
    }
    return true;
}

template <typename Pixel, uint32 (*convert)(Pixel)> void Present(int32 w, int32 h, int32 pitch, const Pixel *pixels)
{
    if (w != mapW || h != mapH)
        BuildMaps(w, h);
    halfReady = false; // set again by PresentTiled for a 2x frame
    // C5_CHECK: draw the general way too, and log any pixel that differs
    static int32 check = -1;
    if (check < 0)
        check = getenv("C5_CHECK") != NULL;
    if (!check && PresentTiled<Pixel, convert>(w, h, pitch, pixels, halfRows)) {
        halfReady = VIEW_W / w == 2;
        return;
    }
    static uint32 fast[PANEL_W * PANEL_H];
    bool compare = check && PresentTiled<Pixel, convert>(w, h, pitch, pixels, halfRows);
    halfReady    = compare && VIEW_W / w == 2;
    if (compare) {
        if (halfReady)
            for (int32 lx = 0; lx < VIEW_W; ++lx)
                memcpy(fast + panelRow[lx] / stride * PANEL_W, halfRows[lx / 2], PANEL_W * sizeof(uint32));
        else
            memcpy(fast, frame, sizeof(fast));
    }
    halfReady = false;
    // into frame[], in RAM; a repeated column is copied from the one just made
    int32 lastX = -1;
    for (int32 lx = 0; lx < VIEW_W; ++lx) {
        uint32 *row = frame + panelRow[lx] / stride * PANEL_W;
        if (sourceX[lx] != lastX) {
            const Pixel *src = pixels + sourceX[lx];
            for (int32 px = 0; px < PANEL_W; ++px) column[px] = convert(src[sourceY[px] * pitch]);
            lastX = sourceX[lx];
        }
        memcpy(row, column, PANEL_W * sizeof(uint32));
    }
    if (compare) {
        int32 differ = 0;
        for (int32 i = 0; i < PANEL_W * PANEL_H; ++i) differ += fast[i] != frame[i];
        static int32 checked;
        if (differ || ++checked % 300 == 0)
            fprintf(stderr, "C5: check: %d pixels differ from the general path (%d frames checked)\n", differ, checked);
    }
}

// a 2x frame out to the page being drawn, once the panel has left it: each row twice
void CopyHalf(uint32 (*rows)[PANEL_W])
{
    for (int32 lx = 0; lx < VIEW_W; ++lx) memcpy(draw + panelRow[lx], rows[lx / 2], PANEL_W * sizeof(uint32));
}

// the frame just made out to the page being drawn
void CopyOut()
{
    if (halfReady) {
        CopyHalf(halfRows);
        return;
    }
    for (int32 y = 0; y < PANEL_H; ++y) memcpy(draw + y * stride, frame + y * PANEL_W, PANEL_W * sizeof(uint32));
}


// a frame the display thread can convert itself: exactly half the view
inline bool HandOver(int32 w, int32 h) { return w * 2 == VIEW_W && h * 2 == VIEW_H && w % TILE == 0; }

// copies a w x h frame into the slot being filled, for the display thread
template <typename Pixel> void FillSlot(int32 w, int32 h, int32 pitch, const Pixel *pixels, bool32 rgb565)
{
    Pixel *dst = (Pixel *)rawSlots[writeSlot];
    for (int32 y = 0; y < h; ++y) memcpy(dst + y * w, pixels + y * pitch, w * sizeof(Pixel));
    rawInfo[writeSlot] = { w, h, rgb565, gameLuts.dim };
}

// hands the frame just put in a slot to the display thread, and picks the next slot
void Publish()
{
    pthread_mutex_lock(&slotLock);
    if (readySlot >= 0)
        benchReplaced++; // the last one never reached the panel
    readySlot = writeSlot;
    for (int32 s = 0; s < 3; ++s) {
        if (s != readySlot && s != copyingSlot) {
            writeSlot = s;
            break;
        }
    }
    pthread_cond_signal(&slotReady);
    pthread_mutex_unlock(&slotLock);
}

void *DisplayLoop(void *unused)
{
    (void)unused;
    // mania.sh starts the game at nice 10; a late wake-up here misses the panel's
    // next refresh, so this thread goes ahead of the game, still below Klipper
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0);
    while (!stopDisplay) {
        pthread_mutex_lock(&slotLock);
        while (readySlot < 0 && !stopDisplay) {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_nsec += 50000000;
            if (until.tv_nsec >= 1000000000) {
                until.tv_sec++;
                until.tv_nsec -= 1000000000;
            }
            pthread_cond_timedwait(&slotReady, &slotLock, &until);
        }
        if (stopDisplay) {
            pthread_mutex_unlock(&slotLock);
            break;
        }
        int32 slot  = readySlot;
        readySlot   = -1;
        copyingSlot = slot;
        pthread_mutex_unlock(&slotLock);

        // converted here, while the panel may still show the last page
        RawFrame *info = &rawInfo[slot];
        if (info->dim != dispLuts.dim)
            BuildLuts(dispLuts, info->dim);
        if (info->rgb565)
            PresentTiled<uint16, FromRGB565T<dispLuts>>(info->w, info->h, info->w, (const uint16 *)rawSlots[slot], dispHalf);
        else
            PresentTiled<uint32, FromARGBT<dispLuts>>(info->w, info->h, info->w, rawSlots[slot], dispHalf);
        pthread_mutex_lock(&slotLock);
        copyingSlot = -1; // the slot can be filled again
        pthread_mutex_unlock(&slotLock);

        pthread_mutex_lock(&pageLock);
        uint64 t0 = NowNs();
        WaitForBackPage();
        uint64 t1 = NowNs();
        CopyHalf(dispHalf);
        uint64 t2 = NowNs();
        ShowBackPage();
        pthread_mutex_unlock(&pageLock);
        if (bench) {
            benchWait += t1 - t0;
            benchCopy += t2 - t1;
            benchShown++;
        }
    }
    return NULL;
}

// ---- input

int32 KeyToVK(int32 code)
{
    static const char row1[] = "QWERTYUIOP", row2[] = "ASDFGHJKL", row3[] = "ZXCVBNM";
    if (code >= 2 && code <= 10)
        return '1' + code - 2;
    if (code == 11)
        return '0';
    if (code >= 16 && code <= 25)
        return row1[code - 16];
    if (code >= 30 && code <= 38)
        return row2[code - 30];
    if (code >= 44 && code <= 50)
        return row3[code - 44];
    if (code >= 59 && code <= 68)
        return VK_F1 + code - 59;
    switch (code) {
        case 1: return VK_ESCAPE;
        case 14: return VK_BACK;
        case 15: return VK_TAB;
        case 28:
        case 96: return VK_RETURN;
        case 57: return VK_SPACE;
        case 87: return VK_F11;
        case 88: return VK_F12;
        case 72: return VK_NUMPAD8;
        case 75: return VK_NUMPAD4;
        case 76: return VK_NUMPAD5;
        case 77: return VK_NUMPAD6;
        case 103: return VK_UP;
        case 105: return VK_LEFT;
        case 106: return VK_RIGHT;
        case 108: return VK_DOWN;
    }
    return 0;
}

// Esc (or a pad's Mode) opens and closes the dev menu when it's enabled, as the
// SDL and GLFW devices do; otherwise it's an ordinary key
void ToggleDevMenu()
{
#if RETRO_REV0U
    if (RSDK::sceneInfo.state == RSDK::ENGINESTATE_DEVMENU
        || RSDK::Legacy::gameMode == RSDK::Legacy::ENGINE_DEVMENU)
#else
    if (RSDK::sceneInfo.state == RSDK::ENGINESTATE_DEVMENU)
#endif
        RSDK::CloseDevMenu();
    else
        RSDK::OpenDevMenu();
}

void SetKey(int32 vk, bool down)
{
    if (!vk || vk > 0xFF)
        return;
    if (down) {
        if (keyHeld[vk]++ == 0) {
            if (vk == VK_ESCAPE && RSDK::engine.devMenu)
                ToggleDevMenu();
            else
                RSDK::SKU::UpdateKeyState(vk);
        }
    }
    else if (keyHeld[vk] && --keyHeld[vk] == 0) {
        RSDK::SKU::ClearKeyState(vk);
    }
}

// ---- pads as gamepads

void Gamepad::UpdateInput()
{
    using namespace RSDK;
    prevMasks = masks;
    masks     = buttons | latched;
    latched   = 0;

    float axes[6] = { lx, ly, rx, ry, lt, rt };
    bool moved    = false;
    for (int32 i = 0; i < 6; ++i) {
        moved |= axes[i] != prevAxes[i];
        prevAxes[i] = axes[i];
    }
    int32 changed = ~prevMasks & (prevMasks ^ masks);
    if (changed || moved) {
        inactiveTimer[0] = 0;
        anyPress         = true;
    }
    else {
        ++inactiveTimer[0];
        anyPress = false;
    }
    if (changed & (KEYMASK_A | KEYMASK_START))
        inactiveTimer[1] = 0;
    else
        ++inactiveTimer[1];

    ProcessInput(CONT_ANY);
}

void Gamepad::ProcessInput(int32 c)
{
    using namespace RSDK;
    controller[c].keyUp.press |= (masks & KEYMASK_UP) != 0;
    controller[c].keyDown.press |= (masks & KEYMASK_DOWN) != 0;
    controller[c].keyLeft.press |= (masks & KEYMASK_LEFT) != 0;
    controller[c].keyRight.press |= (masks & KEYMASK_RIGHT) != 0;
    controller[c].keyA.press |= (masks & KEYMASK_A) != 0;
    controller[c].keyB.press |= (masks & KEYMASK_B) != 0;
    controller[c].keyX.press |= (masks & KEYMASK_X) != 0;
    controller[c].keyY.press |= (masks & KEYMASK_Y) != 0;
    controller[c].keyStart.press |= (masks & KEYMASK_START) != 0;
    controller[c].keySelect.press |= (masks & KEYMASK_SELECT) != 0;

#if RETRO_REV02
    stickL[c].keyStick.press |= (masks & KEYMASK_STICKL) != 0;
    stickL[c].hDelta = lx;
    stickL[c].vDelta = ly;
    stickL[c].keyUp.press |= ly > INPUT_DEADZONE;
    stickL[c].keyDown.press |= ly < -INPUT_DEADZONE;
    stickL[c].keyLeft.press |= lx < -INPUT_DEADZONE;
    stickL[c].keyRight.press |= lx > INPUT_DEADZONE;

    stickR[c].keyStick.press |= (masks & KEYMASK_STICKR) != 0;
    stickR[c].hDelta = rx;
    stickR[c].vDelta = ry;
    stickR[c].keyUp.press |= ry > INPUT_DEADZONE;
    stickR[c].keyDown.press |= ry < -INPUT_DEADZONE;
    stickR[c].keyLeft.press |= rx < -INPUT_DEADZONE;
    stickR[c].keyRight.press |= rx > INPUT_DEADZONE;

    triggerL[c].keyBumper.press |= (masks & KEYMASK_BUMPERL) != 0;
    triggerL[c].keyTrigger.press |= lt > INPUT_DEADZONE;
    triggerL[c].bumperDelta  = (masks & KEYMASK_BUMPERL) ? 1.0f : 0.0f;
    triggerL[c].triggerDelta = lt;

    triggerR[c].keyBumper.press |= (masks & KEYMASK_BUMPERR) != 0;
    triggerR[c].keyTrigger.press |= rt > INPUT_DEADZONE;
    triggerR[c].bumperDelta  = (masks & KEYMASK_BUMPERR) ? 1.0f : 0.0f;
    triggerR[c].triggerDelta = rt;
#else
    controller[c].keyStickL.press |= (masks & KEYMASK_STICKL) != 0;
    stickL[c].hDeltaL = lx;
    stickL[c].vDeltaL = ly;
    stickL[c].keyUp.press |= ly > INPUT_DEADZONE;
    stickL[c].keyDown.press |= ly < -INPUT_DEADZONE;
    stickL[c].keyLeft.press |= lx < -INPUT_DEADZONE;
    stickL[c].keyRight.press |= lx > INPUT_DEADZONE;

    controller[c].keyStickR.press |= (masks & KEYMASK_STICKR) != 0;
    stickL[c].hDeltaR = rx;
    stickL[c].vDeltaR = ry;

    controller[c].keyBumperL.press |= (masks & KEYMASK_BUMPERL) != 0;
    controller[c].keyTriggerL.press |= lt > INPUT_DEADZONE;
    stickL[c].triggerDeltaL = lt;

    controller[c].keyBumperR.press |= (masks & KEYMASK_BUMPERR) != 0;
    controller[c].keyTriggerR.press |= rt > INPUT_DEADZONE;
    stickL[c].triggerDeltaR = rt;
#endif
}

// a new gamepad in the engine's device list. The same key (the device's path or USB
// port) gives the same id, so a pad plugged back in gets its player back.
Gamepad *AddGamepad(const char *key, const char *name, uint8 api)
{
    using namespace RSDK;
    if (inputDeviceCount >= INPUTDEVICE_COUNT)
        return NULL;
    if (inputDeviceList[inputDeviceCount]) {
        if (inputDeviceList[inputDeviceCount]->active)
            return NULL;
        delete inputDeviceList[inputDeviceCount];
    }
    Gamepad *pad = new Gamepad();

    char idBuffer[96];
    snprintf(idBuffer, sizeof(idBuffer), "C5Pad%s", key);
    GenerateHashCRC(&pad->id, idBuffer);

    // which buttons the game shows
    uint8 type = DEVICE_XBOX;
    if (strstr(name, "playstation") || strstr(name, "sony") || strstr(name, "dualshock") || strstr(name, "dualsense")
        || strstr(name, "wireless controller"))
        type = DEVICE_PS4;
    else if (strstr(name, "nintendo") || strstr(name, "pro controller") || strstr(name, "switch"))
        type = DEVICE_SWITCH_PRO;
    else if (strstr(name, "saturn"))
        type = DEVICE_SATURN;

    pad->active      = true;
    pad->disabled    = false;
    pad->gamepadType = (api << 16) | (DEVICE_TYPE_CONTROLLER << 8) | type;
    for (int32 i = 0; i < PLAYER_COUNT; ++i) {
        if (inputSlots[i] == (int32)pad->id) {
            inputSlotDevices[i] = pad;
            pad->isAssigned     = true;
        }
    }
    inputDeviceList[inputDeviceCount++] = pad;
    return pad;
}

void RemoveGamepad(Gamepad *pad)
{
    if (pad->modeHeld)
        SetKey(VK_ESCAPE, false);
    RSDK::RemoveInputDevice(pad); // deletes it
}

// an evdev button as a KEYMASK_ bit
int32 PadButton(int32 code)
{
    using namespace RSDK;
    switch (code) {
        case 0x130: return KEYMASK_A; // south
        case 0x131: return KEYMASK_B; // east
        case 0x133: return KEYMASK_Y; // north
        case 0x134: return KEYMASK_X; // west
        case 0x136: return KEYMASK_BUMPERL;
        case 0x137: return KEYMASK_BUMPERR;
        case 0x13A: return KEYMASK_SELECT;
        case 0x13B: return KEYMASK_START;
        case 0x13D: return KEYMASK_STICKL;
        case 0x13E: return KEYMASK_STICKR;
        case 0x220: return KEYMASK_UP;
        case 0x221: return KEYMASK_DOWN;
        case 0x222: return KEYMASK_LEFT;
        case 0x223: return KEYMASK_RIGHT;
    }
    return 0;
}

void SetButtons(Gamepad *pad, int32 mask, bool down)
{
    if (down) {
        pad->buttons |= mask;
        pad->latched |= mask;
    }
    else {
        pad->buttons &= ~mask;
    }
}

void SetMode(Gamepad *pad, bool down)
{
    if (down != pad->modeHeld) {
        pad->modeHeld = down;
        SetKey(VK_ESCAPE, down);
    }
}

void CloseInput(int32 i)
{
    Input *in = &inputs[i];
    if (in->pad)
        RemoveGamepad(in->pad);
    close(in->fd);
    inputs[i] = inputs[--inputCount];
}

bool HasBit(const uint8 *bits, int32 bit) { return bits[bit >> 3] & (1 << (bit & 7)); }

// keyboards and gamepads, not the touchscreen
void ScanInputs()
{
    DIR *dir = opendir("/dev/input");
    if (!dir)
        return;
    struct dirent *entry;
    while ((entry = readdir(dir)) && inputCount < MAX_INPUTS) {
        if (strncmp(entry->d_name, "event", 5))
            continue;
        char path[64];
        snprintf(path, sizeof(path), "/dev/input/%s", entry->d_name);
        bool known = false;
        for (int32 i = 0; i < inputCount; ++i) known |= !strcmp(inputs[i].path, path);
        for (int32 i = 0; i < skippedCount; ++i) known |= !strcmp(skipped[i], path);
        if (known)
            continue;
        int32 fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0)
            continue;
        char name[128] = "";
        ioctl(fd, _IOC(_IOC_READ, 'E', 0x06, sizeof(name)), name); // EVIOCGNAME
        for (char *c = name; *c; ++c) *c = (char)tolower(*c);
        if (strstr(name, "touch") || strstr(name, "goodix")) {
            close(fd);
            if (skippedCount < MAX_SKIPPED)
                snprintf(skipped[skippedCount++], sizeof(skipped[0]), "%s", path);
            continue;
        }
        Input *in = &inputs[inputCount];
        memset(in, 0, sizeof(*in));
        in->fd = fd;
        snprintf(in->path, sizeof(in->path), "%s", path);

        uint8 keys[0x300 / 8] = { 0 }, abs[8] = { 0 };
        ioctl(fd, _IOC(_IOC_READ, 'E', 0x20 + 1, sizeof(keys)), keys); // EVIOCGBIT(EV_KEY)
        ioctl(fd, _IOC(_IOC_READ, 'E', 0x20 + 3, sizeof(abs)), abs);   // EVIOCGBIT(EV_ABS)
        for (int32 a = 0; a < 6; ++a) {
            int32 info[6] = { 0 }; // struct input_absinfo
            if (HasBit(abs, a) && ioctl(fd, _IOC(_IOC_READ, 'E', 0x40 + a, sizeof(info)), info) == 0) { // EVIOCGABS
                in->absMin[a] = info[1];
                in->absMax[a] = info[2];
            }
        }
        in->rightStickZ    = !HasBit(abs, 3);
        in->analogTriggers = !in->rightStickZ && (HasBit(abs, 2) || HasBit(abs, 5));
        // a gamepad has a south button or a stick; a keyboard has neither
        if (HasBit(keys, 0x130) || HasBit(abs, 0)) {
            in->pad = AddGamepad(path, name, RSDK::DEVICE_API_RAWINPUT);
            if (!in->pad) {
                close(fd);
                continue;
            }
        }
        inputCount++;
        PrintLog(PRINT_NORMAL, "C5: %s %s (%s)", in->pad ? "gamepad" : "keyboard", path, name);
    }
    closedir(dir);
}

// an evdev axis from its range to -1..1 (a stick) or 0..1 (a trigger)
float AxisValue(Input *in, int32 code, int32 value, bool trigger)
{
    int32 lo = in->absMin[code], hi = in->absMax[code];
    if (hi <= lo)
        return 0;
    float n = (float)(value - lo) / (hi - lo);
    if (!trigger)
        n = 2 * n - 1;
    return n < -1 ? -1 : n > 1 ? 1 : n;
}

void PadEvent(Input *in, const InputEvent &ev)
{
    using namespace RSDK;
    Gamepad *pad = in->pad;
    if (ev.type == 1 && ev.value != 2) { // EV_KEY, not autorepeat
        bool down = ev.value != 0;
        if (ev.code == 0x13C)
            SetMode(pad, down);
        else if (ev.code == 0x138 && !in->analogTriggers)
            pad->lt = down ? 1 : 0;
        else if (ev.code == 0x139 && !in->analogTriggers)
            pad->rt = down ? 1 : 0;
        else if (int32 mask = PadButton(ev.code))
            SetButtons(pad, mask, down);
    }
    else if (ev.type == 3) { // EV_ABS
        switch (ev.code) {
            case 0: pad->lx = AxisValue(in, 0, ev.value, false); break;
            case 1: pad->ly = -AxisValue(in, 1, ev.value, false); break;
            case 3: pad->rx = AxisValue(in, 3, ev.value, false); break;
            case 4: pad->ry = -AxisValue(in, 4, ev.value, false); break;
            case 2:
                if (in->rightStickZ)
                    pad->rx = AxisValue(in, 2, ev.value, false);
                else
                    pad->lt = AxisValue(in, 2, ev.value, true);
                break;
            case 5:
                if (in->rightStickZ)
                    pad->ry = -AxisValue(in, 5, ev.value, false);
                else
                    pad->rt = AxisValue(in, 5, ev.value, true);
                break;
            case 0x10: // hat x
                SetButtons(pad, KEYMASK_LEFT, ev.value < 0);
                SetButtons(pad, KEYMASK_RIGHT, ev.value > 0);
                break;
            case 0x11: // hat y
                SetButtons(pad, KEYMASK_UP, ev.value < 0);
                SetButtons(pad, KEYMASK_DOWN, ev.value > 0);
                break;
        }
    }
}

// ---- Xbox 360 (XInput) pads, read through usbfs: the kernel has no xpad driver,
// so they never show up in /dev/input. Wired protocol only.

const int32 MAX_PADS = 4;
// A thread per pad waits for each report and keeps only the newest, so the game
// always reads the pad as it is now, not as it was a frame ago.
struct Pad {
    int32 fd;
    int32 iface;
    char sysName[32]; // e.g. 1-1.1:1.0
    uint8 inEp;
    pthread_t thread;
    volatile int32 stop, done; // done: the thread has finished (stopped, or the pad's gone)
    pthread_mutex_t lock;      // guards report and pressed
    uint8 report[14];          // the newest button report
    uint16 pressed;            // buttons pressed since the game last looked, so a short tap isn't missed
    Gamepad *dev;
    uint8 buf[64];
    struct usbdevfs_urb urb; // last: it ends in a flexible array
};
Pad *pads[MAX_PADS]; // each its own allocation: its thread holds a pointer to it
int32 padCount;

bool ReadSys(const char *dir, const char *file, char *out, size_t size)
{
    char path[160];
    snprintf(path, sizeof(path), "/sys/bus/usb/devices/%s/%s", dir, file);
    FILE *f = fopen(path, "r");
    if (!f)
        return false;
    bool ok = fgets(out, (int)size, f) != NULL;
    fclose(f);
    if (ok)
        out[strcspn(out, "\n")] = 0;
    return ok;
}

bool SubmitPad(Pad *pad)
{
    memset(&pad->urb, 0, sizeof(pad->urb));
    pad->urb.type          = USBDEVFS_URB_TYPE_INTERRUPT;
    pad->urb.endpoint      = pad->inEp;
    pad->urb.buffer        = pad->buf;
    pad->urb.buffer_length = sizeof(pad->buf);
    return ioctl(pad->fd, USBDEVFS_SUBMITURB, &pad->urb) == 0;
}

void *PadLoop(void *arg)
{
    Pad *pad = (Pad *)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 0); // as the display thread: ahead of the game
    while (!pad->stop && SubmitPad(pad)) {
        struct usbdevfs_urb *urb = NULL;
        // waits for the report; ClosePad's discard wakes it
        while (ioctl(pad->fd, USBDEVFS_REAPURB, &urb) != 0)
            if (errno != EINTR)
                goto out;
        if (urb->status == 0) {
            const uint8 *r = pad->buf;
            // a button report; others (LED, rumble status) are left out
            if (urb->actual_length >= 14 && r[0] == 0x00 && r[1] >= 0x14) {
                pthread_mutex_lock(&pad->lock);
                memcpy(pad->report, r, sizeof(pad->report));
                pad->pressed |= (uint16)(r[2] | r[3] << 8);
                pthread_mutex_unlock(&pad->lock);
            }
        }
        else if (urb->status != -ENOENT && urb->status != -EPIPE && urb->status != -EOVERFLOW) {
            break; // unplugged
        }
    }
out:
    __atomic_store_n(&pad->done, 1, __ATOMIC_RELEASE);
    return NULL;
}

// the KEYMASK_ bit for each bit of the report's button word; Guide (bit 10) is Mode
const int32 XINPUT_MASKS[16] = {
    RSDK::KEYMASK_UP,      RSDK::KEYMASK_DOWN,    RSDK::KEYMASK_LEFT,   RSDK::KEYMASK_RIGHT,
    RSDK::KEYMASK_START,   RSDK::KEYMASK_SELECT,  RSDK::KEYMASK_STICKL, RSDK::KEYMASK_STICKR,
    RSDK::KEYMASK_BUMPERL, RSDK::KEYMASK_BUMPERR, 0,                    0,
    RSDK::KEYMASK_A,       RSDK::KEYMASK_B,       RSDK::KEYMASK_X,      RSDK::KEYMASK_Y,
};

int32 XInputMasks(uint32 bits)
{
    int32 masks = 0;
    for (int32 b = 0; b < 16; ++b)
        if (bits & (1u << b))
            masks |= XINPUT_MASKS[b];
    return masks;
}

float StickValue(const uint8 *r) { return (int16)(r[0] | r[1] << 8) / 32768.0f; }

void ClosePad(int32 i)
{
    Pad *pad = pads[i];
    pad->stop = 1;
    // the thread may be just about to submit again: discard until it's out
    for (int32 tries = 0; !__atomic_load_n(&pad->done, __ATOMIC_ACQUIRE) && tries < 200; ++tries) {
        ioctl(pad->fd, USBDEVFS_DISCARDURB, &pad->urb);
        usleep(1000);
    }
    if (__atomic_load_n(&pad->done, __ATOMIC_ACQUIRE))
        pthread_join(pad->thread, NULL);
    else
        pthread_detach(pad->thread); // never happens; the pad is left open rather than freed under it
    RemoveGamepad(pad->dev);
    PrintLog(PRINT_NORMAL, "C5: pad %s gone", pad->sysName);
    if (__atomic_load_n(&pad->done, __ATOMIC_ACQUIRE)) {
        ioctl(pad->fd, USBDEVFS_RELEASEINTERFACE, &pad->iface);
        close(pad->fd);
        pthread_mutex_destroy(&pad->lock);
        free(pad);
    }
    pads[i] = pads[--padCount];
}

void OpenPad(const char *sysName)
{
    char cls[8], sub[8], proto[8], num[8];
    if (!ReadSys(sysName, "bInterfaceClass", cls, sizeof(cls)) || strcmp(cls, "ff") ||
        !ReadSys(sysName, "bInterfaceSubClass", sub, sizeof(sub)) || strcmp(sub, "5d") ||
        !ReadSys(sysName, "bInterfaceProtocol", proto, sizeof(proto)) || strcmp(proto, "01") ||
        !ReadSys(sysName, "bInterfaceNumber", num, sizeof(num)))
        return;
    // the device is the part before the colon
    char device[32], bus[8], dev[8];
    snprintf(device, sizeof(device), "%.*s", (int)strcspn(sysName, ":"), sysName);
    if (!ReadSys(device, "busnum", bus, sizeof(bus)) || !ReadSys(device, "devnum", dev, sizeof(dev)))
        return;
    // its interrupt IN endpoint
    char epDir[64], addr[8] = "", type[16], dirn[8];
    uint8 inEp = 0, outEp = 0;
    snprintf(epDir, sizeof(epDir), "/sys/bus/usb/devices/%s", sysName);
    if (DIR *d = opendir(epDir)) {
        while (struct dirent *e = readdir(d)) {
            if (strncmp(e->d_name, "ep_", 3))
                continue;
            char ep[64];
            snprintf(ep, sizeof(ep), "%s/%s", sysName, e->d_name);
            if (ReadSys(ep, "type", type, sizeof(type)) && !strcmp(type, "Interrupt") && ReadSys(ep, "direction", dirn, sizeof(dirn)) &&
                ReadSys(ep, "bEndpointAddress", addr, sizeof(addr)))
                (!strcmp(dirn, "in") ? inEp : outEp) = (uint8)strtol(addr, NULL, 16);
        }
        closedir(d);
    }
    if (!inEp)
        return;

    char node[64];
    snprintf(node, sizeof(node), "/dev/bus/usb/%03d/%03d", atoi(bus), atoi(dev));
    int32 fd = open(node, O_RDWR | O_NONBLOCK);
    if (fd < 0)
        return;
    int32 iface = (int32)strtol(num, NULL, 16);
    struct usbdevfs_ioctl detach = { iface, USBDEVFS_DISCONNECT, NULL }; // a driver, if a kernel has one
    ioctl(fd, USBDEVFS_IOCTL, &detach);
    if (ioctl(fd, USBDEVFS_CLAIMINTERFACE, &iface) != 0) {
        close(fd);
        return;
    }
    if (outEp) {
        // the player light; some pads only start reporting once they've had one
        uint8 led[3] = { 0x01, 0x03, (uint8)(0x06 + padCount) };
        struct usbdevfs_bulktransfer send = { outEp, sizeof(led), 100, led };
        ioctl(fd, USBDEVFS_BULK, &send);
    }
    Pad *pad    = (Pad *)calloc(1, sizeof(Pad));
    Gamepad *gp = pad ? AddGamepad(sysName, "xbox 360", RSDK::DEVICE_API_XINPUT) : NULL;
    if (!gp) {
        free(pad);
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
        close(fd);
        return;
    }
    pad->fd    = fd;
    pad->iface = iface;
    pad->inEp  = inEp;
    pad->dev   = gp;
    pthread_mutex_init(&pad->lock, NULL);
    snprintf(pad->sysName, sizeof(pad->sysName), "%s", sysName);
    if (pthread_create(&pad->thread, NULL, PadLoop, pad) != 0) {
        RemoveGamepad(gp);
        pthread_mutex_destroy(&pad->lock);
        ioctl(fd, USBDEVFS_RELEASEINTERFACE, &iface);
        close(fd);
        free(pad);
        return;
    }
    pads[padCount++] = pad;
    PrintLog(PRINT_NORMAL, "C5: gamepad %s (XInput, %s)", sysName, node);
}

void ScanPads()
{
    DIR *dir = opendir("/sys/bus/usb/devices");
    if (!dir)
        return;
    while (struct dirent *e = readdir(dir)) {
        if (padCount >= MAX_PADS)
            break;
        if (!strchr(e->d_name, ':'))
            continue;
        bool known = false;
        for (int32 i = 0; i < padCount; ++i) known |= !strcmp(pads[i]->sysName, e->d_name);
        if (!known)
            OpenPad(e->d_name);
    }
    closedir(dir);
}

void PollPads()
{
    for (int32 i = 0; i < padCount; ++i) {
        Pad *pad = pads[i];
        uint8 r[14];
        pthread_mutex_lock(&pad->lock);
        memcpy(r, pad->report, sizeof(r));
        uint16 pressed = pad->pressed;
        pad->pressed   = 0;
        pthread_mutex_unlock(&pad->lock);

        Gamepad *gp = pad->dev;
        uint32 bits = (uint32)(r[2] | r[3] << 8);
        gp->buttons = XInputMasks(bits);
        gp->latched |= XInputMasks(pressed);
        SetMode(gp, (bits | pressed) & 0x0400);
        gp->lt = r[4] / 255.0f;
        gp->rt = r[5] / 255.0f;
        gp->lx = StickValue(r + 6);
        gp->ly = StickValue(r + 8); // up is positive here already
        gp->rx = StickValue(r + 10);
        gp->ry = StickValue(r + 12);
        if (__atomic_load_n(&pad->done, __ATOMIC_ACQUIRE))
            ClosePad(i--); // unplugged
    }
}

void PollInputs()
{
    uint64 start = NowNs();
    if (start >= nextScanNs) {
        nextScanNs = start + RESCAN_NS;
        ScanInputs();
        ScanPads();
    }
    PollPads();
    // one poll for every device, then reads only from those with events: a read
    // per device per frame cost more than the rest of the input handling
    struct pollfd fds[MAX_INPUTS];
    for (int32 i = 0; i < inputCount; ++i) {
        fds[i].fd      = inputs[i].fd;
        fds[i].events  = POLLIN;
        fds[i].revents = 0;
    }
    if (inputCount && poll(fds, inputCount, 0) <= 0)
        goto polled;
    // backwards: CloseInput moves the last device into the slot it frees
    for (int32 i = inputCount - 1; i >= 0; --i) {
        if (!fds[i].revents)
            continue;
        Input *in = &inputs[i];
        InputEvent ev;
        ssize_t got;
        while ((got = read(in->fd, &ev, sizeof(ev))) == (ssize_t)sizeof(ev)) {
            if (in->pad)
                PadEvent(in, ev);
            else if (ev.type == 1 && ev.value != 2) // EV_KEY, not autorepeat
                SetKey(KeyToVK(ev.code), ev.value != 0);
        }
        if (got < 0 && errno != EAGAIN) { // unplugged
            CloseInput(i);
        }
    }
polled:
    if (bench)
        benchPoll += NowNs() - start;
}
} // namespace C5

bool RenderDevice::Init()
{
    const char *r = getenv("C5_ROTATE");
    if (r && atoi(r) == 3)
        C5::rotate = 3;
    C5::bench = getenv("C5_BENCH") != NULL;
    C5::StartProfile();
    signal(SIGTERM, C5::OnSignal);
    signal(SIGINT, C5::OnSignal);

    // C5_FB_RAW: a plain file in place of /dev/fb0, for running off the printer
    const char *raw = getenv("C5_FB_RAW");
    int32 fd        = open(raw ? raw : "/dev/fb0", O_RDWR);
    if (fd < 0) {
        PrintLog(PRINT_NORMAL, "C5: no framebuffer");
        return false;
    }
    C5::screenBytes = C5::PANEL_W * C5::PANEL_H * 4;
    // C5_RAW_PAGES=2: a two-page raw file, to try the display thread off the printer
    const char *rawPages = getenv("C5_RAW_PAGES");
    if (raw && rawPages && atoi(rawPages) == 2) {
        C5::pages = 2;
        C5::screenBytes *= 2;
    }
    if (!raw) {
        struct fb_var_screeninfo var;
        struct fb_fix_screeninfo fix;
        if (ioctl(fd, FBIOGET_VSCREENINFO, &var) || ioctl(fd, FBIOGET_FSCREENINFO, &fix) || var.xres != (uint32)C5::PANEL_W
            || var.yres != (uint32)C5::PANEL_H || var.bits_per_pixel != 32) {
            PrintLog(PRINT_NORMAL, "C5: expected a 480x800 32-bit framebuffer");
            close(fd);
            return false;
        }
        C5::stride      = fix.line_length / 4;
        C5::screenBytes = fix.smem_len;
        C5::scanSite    = strncmp(fix.id, "ingenicfb", 9) == 0;
        C5::fbPhys      = fix.smem_start;
        var.xoffset = var.yoffset = 0; // the first page, wherever the last program left the display
        ioctl(fd, FBIOPAN_DISPLAY, &var);
        C5::fbVar = var;
        const char *p = getenv("C5_PAGES");
        if (var.yres_virtual >= 2 * var.yres && fix.smem_len >= 2u * fix.line_length * var.yres && !(p && atoi(p) == 1)) {
            C5::pages    = 2;
            C5::pageSpan = fix.smem_len / 2;
        }
    }
    C5::screen = (uint32 *)mmap(NULL, C5::screenBytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (C5::screen == MAP_FAILED) {
        close(fd);
        C5::screen = NULL;
        PrintLog(PRINT_NORMAL, "C5: cannot map the framebuffer");
        return false;
    }
    C5::fbFd = fd;
    for (int32 y = 0; y < C5::PANEL_H * C5::pages; ++y) memset(C5::screen + y * C5::stride, 0, C5::PANEL_W * 4);
    C5::backPage = C5::pages - 1; // page 0 is shown
    C5::draw     = C5::screen + C5::backPage * C5::PANEL_H * C5::stride;
    PrintLog(PRINT_NORMAL, "C5: %d framebuffer page(s)", C5::pages);

    const char *d = getenv("C5_DPU");
    if (C5::pages > 1 && !(d && atoi(d) == 0)) {
        int32 mem = open("/dev/mem", O_RDONLY | O_SYNC);
        if (mem >= 0) {
            void *regs = mmap(NULL, 8192, PROT_READ, MAP_SHARED, mem, C5::DPU_PAGE);
            close(mem);
            if (regs != MAP_FAILED)
                C5::dpu = (volatile uint32 *)regs;
        }
        PrintLog(PRINT_NORMAL, "C5: page switches %s", C5::dpu ? "timed by the display controller" : "timed by the clock");
    }
    const char *th = getenv("C5_THREAD");
    if (C5::pages > 1 && !(th && atoi(th) == 0)) {
        C5::stopDisplay = false;
        C5::threaded    = pthread_create(&C5::displayThread, NULL, C5::DisplayLoop, NULL) == 0;
        PrintLog(PRINT_NORMAL, "C5: %s", C5::threaded ? "display thread started" : "no display thread: drawing inline");
    }

    // one fixed display: the panel, landscape, at 60 Hz
    videoSettings.windowed     = false;
    videoSettings.exclusiveFS  = false;
    videoSettings.pixWidth     = C5::VIEW_W * SCREEN_YSIZE / C5::VIEW_H;
    videoSettings.fsWidth      = C5::VIEW_W;
    videoSettings.fsHeight     = C5::VIEW_H;
    videoSettings.refreshRate  = 60;
    displayWidth[0]            = C5::VIEW_W;
    displayHeight[0]           = C5::VIEW_H;
    displayCount               = 1;
    displayInfo.displays       = (decltype(displayInfo.displays))calloc(1, sizeof(*displayInfo.displays));
    displayInfo.displays[0].width        = C5::VIEW_W;
    displayInfo.displays[0].height       = C5::VIEW_H;
    displayInfo.displays[0].refresh_rate = 60;

    if (!InitGraphicsAPI() || !InitShaders())
        return false;

    int32 size = videoSettings.pixWidth >= SCREEN_YSIZE ? videoSettings.pixWidth : SCREEN_YSIZE;
    scanlines  = (ScanlineInfo *)calloc(size, sizeof(ScanlineInfo));

    videoSettings.windowState = WINDOWSTATE_ACTIVE;
    videoSettings.dimMax      = 1.0;
    videoSettings.dimPercent  = 1.0;

    if (!AudioDevice::Init())
        return false;
    InitInputDevices();
    C5::ScanInputs();
    C5::ScanPads();
    C5::nextScanNs = C5::NowNs() + C5::RESCAN_NS;
    return true;
}

bool RenderDevice::InitGraphicsAPI()
{
    videoSettings.shaderSupport = false;
    viewSize.x                  = C5::VIEW_W;
    viewSize.y                  = C5::VIEW_H;

    for (int32 s = 0; s < SCREEN_COUNT; ++s) {
        screens[s].size.y = videoSettings.pixHeight;
        memset(&screens[s].frameBuffer, 0, sizeof(screens[s].frameBuffer));
        SetScreenSize(s, videoSettings.pixWidth, screens[s].size.y);
    }
    pixelSize.x   = screens[0].size.x;
    pixelSize.y   = screens[0].size.y;
    textureSize.x = 512.0;
    textureSize.y = 256.0;

    lastShaderID            = -1;
    engine.inFocus          = 1;
    videoSettings.viewportX = 0;
    videoSettings.viewportY = 0;
    videoSettings.viewportW = 1.0 / viewSize.x;
    videoSettings.viewportH = 1.0 / viewSize.y;
    return true;
}

// the frame is read from screens[] in FlipScreen, so nothing is copied here
void RenderDevice::CopyFrameBuffer() {}

void RenderDevice::FlipScreen()
{
    if (windowRefreshDelay > 0) {
        windowRefreshDelay--;
        if (!windowRefreshDelay)
            UpdateGameWindow();
        return;
    }
    if (!C5::screen)
        return;

    uint64 start = C5::bench ? C5::NowNs() : 0;
    float dim    = videoSettings.dimMax * videoSettings.dimPercent;
    if (dim > 1.0f)
        dim = 1.0f;
    if (dim != C5::gameLuts.dim)
        C5::BuildLuts(C5::gameLuts, dim);

    // split screen shows the first player's view
    ScreenInfo *s  = &screens[0];
    bool32 isImage = videoSettings.screenCount == 0;
    int32 w = isImage ? C5::IMAGE_W : s->size.x, h = isImage ? C5::IMAGE_H : s->size.y;
    bool32 handOver = C5::threaded && C5::HandOver(w, h) && (!isImage || C5::imageReady);
    if (handOver) {
        // the display thread converts it and waits for the panel, not the game
        if (w != C5::mapW || h != C5::mapH)
            C5::BuildMaps(w, h);
        if (isImage)
            C5::FillSlot<uint32>(w, h, C5::IMAGE_W, C5::image, false);
        else
            C5::FillSlot<uint16>(w, h, s->pitch, s->frameBuffer, true);
        C5::Publish();
    }
    else if (isImage) {
        if (C5::imageReady)
            C5::Present<uint32, C5::FromARGB>(C5::IMAGE_W, C5::IMAGE_H, C5::IMAGE_W, C5::image);
    }
    else {
        C5::Present<uint16, C5::FromRGB565>(s->size.x, s->size.y, s->pitch, s->frameBuffer);
    }

    if (!handOver) {
        pthread_mutex_lock(&C5::pageLock);
        uint64 ready = C5::bench ? C5::NowNs() : 0;
        C5::WaitForBackPage();
        uint64 copyStart = C5::bench ? C5::NowNs() : 0;
        C5::CopyOut();
        uint64 shown = C5::bench ? C5::NowNs() : 0;
        C5::ShowBackPage();
        pthread_mutex_unlock(&C5::pageLock);
        if (C5::bench) {
            C5::benchWait += copyStart - ready;
            C5::benchCopy += shown - copyStart;
            C5::benchBusy -= copyStart - ready; // showing is converting plus copying out
            C5::benchShown++;
        }
    }

    if (C5::bench) {
        uint64 end = C5::NowNs();
        if (!C5::benchStart)
            C5::benchStart = end;
        C5::benchBusy += end - start;
        // a frame that took twice its time
        if (C5::lastFlipNs && end - C5::lastFlipNs > 2 * C5::targetNs)
            C5::benchSlow++;
        C5::lastFlipNs = end;
        if (++C5::benchFrames == 300) {
            double secs = (end - C5::benchStart) / 1e9, n = C5::benchFrames;
            double shownN = C5::benchShown ? C5::benchShown : 1;
            if (C5::threaded) {
                // the game thread makes frames; the display thread waits and copies
                double convert = C5::benchBusy / 1e6 / n, poll = C5::benchPoll / 1e6 / n, idle = C5::benchIdle / 1e6 / n;
                fprintf(stderr, "C5: game %.1f fps, panel %.1f fps | game thread: %.2f ms game, %.2f ms converting, %.2f ms input, %.2f ms idle | "
                                "display thread: %.2f ms waiting for the panel, %.2f ms copying out | %d frames replaced before shown, %d slow\n",
                        n / secs, C5::benchShown / secs, secs * 1000 / n - convert - poll - idle, convert, poll, idle,
                        C5::benchWait / 1e6 / shownN, C5::benchCopy / 1e6 / shownN, C5::benchReplaced, (int)C5::benchSlow);
                C5::benchIdle = 0;
            }
            else {
                double show = C5::benchBusy / 1e6 / n, poll = C5::benchPoll / 1e6 / n, wait = C5::benchWait / 1e6 / n;
                double copy = C5::benchCopy / 1e6 / n;
                fprintf(stderr, "C5: %.1f fps | a frame: %.2f ms showing (%.2f converting, %.2f copying out), %.2f ms input, %.2f ms waiting, %.2f ms game | %d slow frames\n",
                        n / secs, show, show - copy, copy, poll, wait, secs * 1000 / n - show - poll - wait, (int)C5::benchSlow);
            }
            C5::benchShown = C5::benchReplaced = 0;
            if (C5::benchSwitches)
                fprintf(stderr, "C5: page switches waited for: %d, %.2f ms on average, worst %.2f ms\n", C5::benchSwitches,
                        C5::benchSwitch / 1e6 / C5::benchSwitches, C5::benchSwitchWorst / 1e6);
            if (C5::videoFrames)
                fprintf(stderr, "C5: video: %d frames, %.2f ms converting each, on the video thread\n", C5::videoFrames,
                        C5::videoNs / 1e6 / C5::videoFrames);
            C5::videoNs     = 0;
            C5::videoFrames = 0;
            C5::benchFrames = 0;
            C5::benchBusy = C5::benchPoll = C5::benchWait = C5::benchSlow = 0;
            C5::benchCopy = C5::benchSwitch = C5::benchSwitchWorst = 0;
            C5::benchSwitches = 0;
            C5::benchStart = end;
        }
    }
}

void RenderDevice::Release(bool32 isRefresh)
{
    if (isRefresh)
        return;
    C5::StopProfile();
    if (C5::threaded) {
        pthread_mutex_lock(&C5::slotLock);
        C5::stopDisplay = true;
        pthread_cond_signal(&C5::slotReady);
        pthread_mutex_unlock(&C5::slotLock);
        pthread_join(C5::displayThread, NULL);
        C5::threaded = false;
    }
    for (int32 i = C5::inputCount - 1; i >= 0; --i) C5::CloseInput(i);
    for (int32 i = C5::padCount - 1; i >= 0; --i) C5::ClosePad(i);
    if (C5::screen) {
        // back to a black first page, where GrumpyScreen draws. A C5_FB_RAW file
        // keeps the last frame, to look at
        if (!getenv("C5_FB_RAW"))
            for (int32 y = 0; y < C5::PANEL_H * C5::pages; ++y) memset(C5::screen + y * C5::stride, 0, C5::PANEL_W * 4);
        if (C5::pages > 1) {
            C5::fbVar.yoffset = 0;
            ioctl(C5::fbFd, FBIOPAN_DISPLAY, &C5::fbVar);
        }
        munmap(C5::screen, C5::screenBytes);
        C5::screen = NULL;
    }
    if (C5::fbFd >= 0)
        close(C5::fbFd);
    C5::fbFd = -1;
    if (C5::dpu)
        munmap((void *)C5::dpu, 4096);
    C5::dpu = NULL;
    C5::imageReady = false;
    free(displayInfo.displays);
    displayInfo.displays = NULL;
    free(scanlines);
    scanlines = NULL;
}

void RenderDevice::RefreshWindow()
{
    videoSettings.windowState = WINDOWSTATE_UNINITIALIZED;
    if (!InitGraphicsAPI() || !InitShaders())
        return;
    videoSettings.windowState = WINDOWSTATE_ACTIVE;
}

void RenderDevice::GetWindowSize(int32 *width, int32 *height)
{
    if (width)
        *width = C5::VIEW_W;
    if (height)
        *height = C5::VIEW_H;
}

void RenderDevice::InitFPSCap()
{
    C5::targetNs = 1000000000ull / (videoSettings.refreshRate > 0 ? videoSettings.refreshRate : 60);
    C5::lastNs   = 0;
}
bool RenderDevice::CheckFPSCap()
{
    C5::nowNs = C5::NowNs();
    if (C5::nowNs >= C5::lastNs + C5::targetNs)
        return true;
    // the engine spins on this, so give the rest of the wait back
    uint64 left = C5::lastNs + C5::targetNs - C5::nowNs;
    if (left > 1500000) {
        struct timespec ts = { 0, (long)(left - 1000000) };
        nanosleep(&ts, NULL);
        if (C5::bench)
            (C5::threaded ? C5::benchIdle : C5::benchWait) += C5::NowNs() - C5::nowNs;
    }
    return false;
}
void RenderDevice::UpdateFPSCap() { C5::lastNs = C5::nowNs; }

void RenderDevice::LoadShader(const char *fileName, bool32 linear)
{
    (void)fileName;
    (void)linear;
    PrintLog(PRINT_NORMAL, "This render device does not support shaders!");
}

bool RenderDevice::InitShaders()
{
#if RETRO_USE_MOD_LOADER
    shaderCount = 0;
#endif
    for (int32 s = 0; s < SHADER_COUNT; ++s) shaderList[s].linear = false;
    shaderCount            = 1;
    videoSettings.shaderID = 0;
    return true;
}

bool RenderDevice::ProcessEvents()
{
    C5::PollInputs();
    if (C5::quit)
        isRunning = false;
    return isRunning;
}

namespace C5
{
// source column of each image column, for the image being scaled in
int32 imageX[IMAGE_W];
int32 imageXFor = -1;

void ImageColumns(int32 width)
{
    if (imageXFor == width)
        return;
    for (int32 ix = 0; ix < IMAGE_W; ++ix) imageX[ix] = ix * width / IMAGE_W;
    imageXFor = width;
}

// BT.601, the colour space Theora uses, from tables: each channel's part of each
// value, and a clamp, so a pixel is lookups and adds
int32 yPart[256], rFromV[256], gFromU[256], gFromV[256], bFromU[256];
uint8 clampTable[1024]; // (value >> 8) + 384
bool32 yuvTables;
uint64 videoNs;
int32 videoFrames;

void BuildYUVTables()
{
    for (int32 i = 0; i < 256; ++i) {
        yPart[i]  = (i - 16) * 298 + 128;
        rFromV[i] = 409 * (i - 128);
        gFromU[i] = -100 * (i - 128);
        gFromV[i] = -208 * (i - 128);
        bFromU[i] = 516 * (i - 128);
    }
    for (int32 i = 0; i < 1024; ++i) clampTable[i] = Clamp(i - 384);
    yuvTables = true;
}

pthread_mutex_t yuvLock = PTHREAD_MUTEX_INITIALIZER; // the tables, and the column map

// sampled straight to the image's size, a row at a time, into dst (IMAGE_W x IMAGE_H).
// The video thread calls this for its frames.
void VideoToImage(uint32 *dst, int32 width, int32 height, uint8 *y, uint8 *u, uint8 *v, int32 strideY, int32 strideU, int32 strideV,
                  int32 shiftX, int32 shiftY)
{
    uint64 start = bench ? NowNs() : 0;
    pthread_mutex_lock(&yuvLock);
    if (!yuvTables)
        BuildYUVTables();
    ImageColumns(width);
    pthread_mutex_unlock(&yuvLock);
    const uint8 *clamp = clampTable + 384;
    for (int32 ly = 0; ly < IMAGE_H; ++ly) {
        int32 row = ly * height / IMAGE_H;
        uint8 *py = y + row * strideY, *pu = u + (row >> shiftY) * strideU, *pv = v + (row >> shiftY) * strideV;
        uint32 *out = dst + ly * IMAGE_W;
        for (int32 lx = 0; lx < IMAGE_W; ++lx) {
            int32 x = imageX[lx];
            int32 c = yPart[py[x]], d = pu[x >> shiftX], e = pv[x >> shiftX];
            out[lx] = (uint32)clamp[(c + rFromV[e]) >> 8] << 16 | (uint32)clamp[(c + gFromU[d] + gFromV[e]) >> 8] << 8 | clamp[(c + bFromU[d]) >> 8];
        }
    }
    if (bench) {
        videoNs += NowNs() - start;
        videoFrames++;
    }
}

// a frame the video thread made, up on the screen: called on the game's thread
void ShowVideoImage(const uint32 *picture)
{
    memcpy(image, picture, sizeof(image));
    imageReady = true;
}

void FromYUV(int32 width, int32 height, uint8 *y, uint8 *u, uint8 *v, int32 strideY, int32 strideU, int32 strideV, int32 shiftX, int32 shiftY)
{
    VideoToImage(image, width, height, y, u, v, strideY, strideU, strideV, shiftX, shiftY);
    imageReady = true;
}
} // namespace C5

void RenderDevice::SetupImageTexture(int32 width, int32 height, uint8 *imagePixels)
{
    C5::ImageColumns(width);
    const uint32 *src = (const uint32 *)imagePixels;
    for (int32 ly = 0; ly < C5::IMAGE_H; ++ly) {
        const uint32 *row = src + (ly * height / C5::IMAGE_H) * width;
        uint32 *out       = C5::image + ly * C5::IMAGE_W;
        for (int32 lx = 0; lx < C5::IMAGE_W; ++lx) out[lx] = row[C5::imageX[lx]];
    }
    C5::imageReady = true;
}

void RenderDevice::SetupVideoTexture_YUV420(int32 width, int32 height, uint8 *yPlane, uint8 *uPlane, uint8 *vPlane, int32 strideY, int32 strideU,
                                            int32 strideV)
{
    C5::FromYUV(width, height, yPlane, uPlane, vPlane, strideY, strideU, strideV, 1, 1);
}
void RenderDevice::SetupVideoTexture_YUV422(int32 width, int32 height, uint8 *yPlane, uint8 *uPlane, uint8 *vPlane, int32 strideY, int32 strideU,
                                            int32 strideV)
{
    C5::FromYUV(width, height, yPlane, uPlane, vPlane, strideY, strideU, strideV, 1, 0);
}
void RenderDevice::SetupVideoTexture_YUV444(int32 width, int32 height, uint8 *yPlane, uint8 *uPlane, uint8 *vPlane, int32 strideY, int32 strideU,
                                            int32 strideV)
{
    C5::FromYUV(width, height, yPlane, uPlane, vPlane, strideY, strideU, strideV, 0, 0);
}
