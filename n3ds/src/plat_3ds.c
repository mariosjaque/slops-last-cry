/*
 * Slop's Last Cry for New 3DS: the console platform layer (libctru, citro2d, ndsp).
 * Draws with the GPU, mixes sound on its own thread into the DSP, reads the buttons, the touch
 * screen and the accelerometer, and shows the system keyboard for names.
 */
#include "core.h"
#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/stat.h>
#include <malloc.h>
#include <3ds/allocator/mappable.h>

const char *APP_DIR = "romfs:/";
const char *DATA_DIR = "sdmc:/3ds/slc/";
u32 __stacksize__ = 1024 * 1024;   /* QuickJS needs a deeper stack than the default */

/* ------------------------------------------------------------------ memory split
 * libctru gives up to 32 MB to the GPU-visible (linear) heap. The game needs far less of it (pictures
 * are small), and on an Old 3DS (64 MB in all) the JavaScript heap needs every megabyte it can get,
 * so there the linear heap is kept to 14 MB. */
extern char *fake_heap_start, *fake_heap_end;
extern u32 __ctru_heap, __ctru_linear_heap, __ctru_heap_size, __ctru_linear_heap_size;
#define OLD_LINEAR (14u << 20)
#define OLD_HEAP_TARGET (42u << 20)   /* what an Old 3DS is expected to leave for the main heap */
void __system_allocateHeaps(void) {
    Handle reslimit = 0;
    if (R_FAILED(svcGetResourceLimit(&reslimit, CUR_PROCESS_HANDLE))) svcBreak(USERBREAK_PANIC);
    s64 maxCommit = 0, currentCommit = 0; ResourceLimitType t = RESLIMIT_COMMIT;
    svcGetResourceLimitLimitValues(&maxCommit, reslimit, &t, 1);
    svcGetResourceLimitCurrentValues(&currentCommit, reslimit, &t, 1);
    svcCloseHandle(reslimit);
    u32 remaining = (u32)(maxCommit - currentCommit) & ~0xFFF;
    u32 heap_area = OS_HEAP_AREA_END - OS_HEAP_AREA_BEGIN;
    if (remaining >= (96u << 20)) __ctru_linear_heap_size = 32u << 20;      /* New 3DS */
    else if (remaining > (OLD_LINEAR + (16u << 20))) __ctru_linear_heap_size = OLD_LINEAR;
    else __ctru_linear_heap_size = (remaining / 3) & ~0xFFF;
    __ctru_heap_size = remaining - __ctru_linear_heap_size;
    if (__ctru_heap_size > heap_area) { __ctru_linear_heap_size += __ctru_heap_size - heap_area; __ctru_heap_size = heap_area; }
    if (R_FAILED(svcControlMemory(&__ctru_heap, OS_HEAP_AREA_BEGIN, 0x0, __ctru_heap_size, MEMOP_ALLOC, MEMPERM_READ | MEMPERM_WRITE))) svcBreak(USERBREAK_PANIC);
    if (R_FAILED(svcControlMemory(&__ctru_linear_heap, 0x0, 0x0, __ctru_linear_heap_size, MEMOP_ALLOC_LINEAR, MEMPERM_READ | MEMPERM_WRITE))) svcBreak(USERBREAK_PANIC);
    mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
    fake_heap_start = (char *)__ctru_heap;
    fake_heap_end = fake_heap_start + __ctru_heap_size;
}
void plat_mem(double out[2]) {
    struct mallinfo mi = mallinfo();
    out[0] = (double)__ctru_heap_size - mi.arena + mi.fordblks;
    out[1] = (double)linearSpaceFree();
}

static C3D_RenderTarget *tgt[2];
static int cur = 0;
static FILE *log_file = NULL;

/* ------------------------------------------------------------------ textures */
struct GTex { C3D_Tex tex; int w, h, tw, th, fmt; struct GTex *next_free; };
static GTex *free_list = NULL;   /* freed during a frame: deleted once the GPU is done with it */
static int pow2(int v) { int p = 8; while (p < v) p <<= 1; return p; }
int gfx_max_tex(void) { return 1024; }
GTex *gfx_tex_new(int w, int h, int fmt) {
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return NULL;
    GTex *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->w = w; t->h = h; t->fmt = fmt; t->tw = pow2(w); t->th = pow2(h);
    GPU_TEXCOLOR c = fmt == GT_A8 ? GPU_A8 : fmt == GT_OPAQUE ? GPU_RGB565 : GPU_RGBA8;
    if (!C3D_TexInit(&t->tex, t->tw, t->th, c)) { free(t); return NULL; }
    C3D_TexSetFilter(&t->tex, GPU_LINEAR, GPU_LINEAR);
    C3D_TexSetWrap(&t->tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    memset(t->tex.data, 0, t->tex.size);
    return t;
}
/* position of texel (x,y) in the GPU's 8x8 tiled (Morton) layout */
static inline u32 tiled(u32 x, u32 y, u32 tw) {
    return ((((y >> 3) * (tw >> 3) + (x >> 3)) << 6) + ((x & 1) | ((y & 1) << 1) | ((x & 2) << 1) | ((y & 2) << 2) | ((x & 4) << 2) | ((y & 4) << 3)));
}
void gfx_tex_upload(GTex *t, const unsigned char *px) {
    if (t->fmt == GT_A8) {
        u8 *d = (u8 *)t->tex.data;
        for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) d[tiled(x, y, t->tw)] = px[y * t->w + x];
    } else if (t->fmt == GT_OPAQUE) {
        u16 *d = (u16 *)t->tex.data;
        for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) {
            const unsigned char *p = px + ((size_t)y * t->w + x) * 4;
            d[tiled(x, y, t->tw)] = (u16)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
        }
    } else {
        u32 *d = (u32 *)t->tex.data;
        for (int y = 0; y < t->h; y++) for (int x = 0; x < t->w; x++) {
            const unsigned char *p = px + ((size_t)y * t->w + x) * 4;
            d[tiled(x, y, t->tw)] = ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | p[3];
        }
    }
    C3D_TexFlush(&t->tex);
}
void gfx_tex_free(GTex *t) { if (t) { t->next_free = free_list; free_list = t; } }
static void free_pending(void) {
    while (free_list) { GTex *t = free_list; free_list = t->next_free; C3D_TexDelete(&t->tex); free(t); }
}

/* ------------------------------------------------------------------ drawing */
void gfx_target(int s) {
    cur = s ? 1 : 0;
    C2D_SceneBegin(tgt[cur]);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
}
void gfx_image(GTex *t, float sx, float sy, float sw, float sh, float px, float py, float cx, float cy,
               float w, float h, float angle, unsigned char r, unsigned char g, unsigned char b, unsigned char a, int solid) {
    if (!t || a == 0) return;
    Tex3DS_SubTexture sub = { (u16)sw, (u16)sh, sx / t->tw, 1.0f - sy / t->th, (sx + sw) / t->tw, 1.0f - (sy + sh) / t->th };
    C2D_Image im = { &t->tex, &sub };
    C2D_ImageTint tint;
    if (solid) C2D_PlainImageTint(&tint, C2D_Color32(r, g, b, a), 1.0f);
    else C2D_AlphaImageTint(&tint, a / 255.0f);
    C2D_DrawParams p = { { px, py, w, h }, { cx, cy }, 0.5f, angle };
    C2D_DrawImage(im, &p, &tint);
}
void gfx_tri(const float *xy, unsigned char r, unsigned char g, unsigned char b, unsigned char a) {
    u32 c = C2D_Color32(r, g, b, a);
    C2D_DrawTriangle(xy[0], xy[1], c, xy[2], xy[3], c, xy[4], xy[5], c, 0.5f);
}
void gfx_clip(int on, int x, int y, int w, int h) {
    C2D_Flush();
    if (!on) { C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0); return; }
    int pw = cur ? 320 : 400;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y, x1 = x + w > pw ? pw : x + w, y1 = y + h > SCR_H ? SCR_H : y + h;
    if (w <= 0 || h <= 0 || x1 <= x0 || y1 <= y0) {
        /* nothing may be drawn: an empty scissor box is not something to hand the GPU (it happens on
         * the first frame of every page turn), so discard the whole screen instead */
        C3D_SetScissor(GPU_SCISSOR_INVERT, 0, 0, SCR_H, pw);
        return;
    }
    /* the framebuffers are stored rotated: screen x runs along the buffer's height */
    C3D_SetScissor(GPU_SCISSOR_NORMAL, SCR_H - y1, pw - x1, SCR_H - y0, pw - x0);
}

/* ------------------------------------------------------------------ misc */
double plat_time(void) { return svcGetSystemTick() / (double)SYSCLOCK_ARM11; }
void plat_log(const char *s) {
    if (log_file) { fputs(s, log_file); fputc('\n', log_file); fflush(log_file); }
}
static LightLock alock;
void plat_audio_lock(void) { LightLock_Lock(&alock); }
void plat_audio_unlock(void) { LightLock_Unlock(&alock); }
static int ime_pending = 0;
static char ime_initial[64];
void plat_ime(int on, const char *initial) {
    if (!on) return;
    snprintf(ime_initial, sizeof ime_initial, "%s", initial ? initial : "");
    ime_pending = 1;   /* the keyboard applet runs between frames */
}
static float acc_scale = 0;
int plat_accel(float out[3]) {
    accelVector a; hidAccelRead(&a);
    float m = sqrtf((float)a.x * a.x + (float)a.y * a.y + (float)a.z * a.z);
    if (m < 1) return 0;
    /* calibrate: the slow average of the magnitude is 1 g */
    acc_scale = acc_scale <= 0 ? m : acc_scale * 0.995f + m * 0.005f;
    float k = 9.81f / acc_scale;
    out[0] = a.x * k; out[1] = a.y * k; out[2] = a.z * k;
    return 1;
}
void plat_quit(void) { }
void plat_screenshot(const char *path) { (void)path; }

/* ------------------------------------------------------------------ sound: a mixing thread feeding the DSP */
#define NBUF 4
#define AFRAMES 1024
static ndspWaveBuf wbuf[NBUF];
static short *abuf = NULL;
static LightEvent aevent;
static volatile int athread_run = 0;
static Thread athread = NULL;
static void ndsp_cb(void *d) { (void)d; LightEvent_Signal(&aevent); }
static void audio_thread(void *arg) {
    (void)arg;
    while (athread_run) {
        for (int i = 0; i < NBUF; i++) {
            if (wbuf[i].status != NDSP_WBUF_DONE && wbuf[i].status != NDSP_WBUF_FREE) continue;
            core_mix(wbuf[i].data_pcm16, AFRAMES);
            DSP_FlushDataCache(wbuf[i].data_pcm16, AFRAMES * 4);
            ndspChnWaveBufAdd(0, &wbuf[i]);
        }
        LightEvent_Wait(&aevent);
    }
}
static int audio_init(void) {
    LightLock_Init(&alock);
    if (R_FAILED(ndspInit())) { plat_log("ndsp: no DSP firmware (sdmc:/3ds/dspfirm.cdc); playing without sound"); return 0; }
    ndspSetOutputMode(NDSP_OUTPUT_STEREO);
    ndspChnReset(0);
    ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
    ndspChnSetRate(0, AUDIO_RATE);
    ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
    float mix[12]; memset(mix, 0, sizeof mix); mix[0] = mix[1] = 1.0f;
    ndspChnSetMix(0, mix);
    abuf = linearAlloc(NBUF * AFRAMES * 4);
    if (!abuf) { ndspExit(); return 0; }
    memset(abuf, 0, NBUF * AFRAMES * 4);
    memset(wbuf, 0, sizeof wbuf);
    for (int i = 0; i < NBUF; i++) { wbuf[i].data_vaddr = abuf + i * AFRAMES * 2; wbuf[i].nsamples = AFRAMES; wbuf[i].status = NDSP_WBUF_FREE; }
    LightEvent_Init(&aevent, RESET_ONESHOT);
    ndspSetCallback(ndsp_cb, NULL);
    s32 prio = 0x30; svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);
    athread_run = 1;
    athread = threadCreate(audio_thread, NULL, 32 * 1024, prio - 1 < 0x18 ? 0x18 : prio - 1, -2, false);
    if (!athread) { athread_run = 0; ndspExit(); return 0; }
    return 1;
}
static void audio_exit(void) {
    if (athread) { athread_run = 0; LightEvent_Signal(&aevent); threadJoin(athread, U64_MAX); threadFree(athread); athread = NULL; }
    if (abuf) { ndspChnWaveBufClear(0); ndspExit(); linearFree(abuf); abuf = NULL; }
}
/* ------------------------------------------------------------------ freeze report
 * A watchdog thread notes where the main loop was if it stops for 5 seconds, in
 * sdmc:/3ds/slc/freeze.txt, so a freeze on the console can be tracked down. */
enum { ST_INPUT = 1, ST_KEYBOARD, ST_TICK, ST_FRAMEBEGIN, ST_DRAW, ST_FRAMEEND, ST_IDLE };
static const char *STAGE_NAMES[] = { "?", "reading input", "system keyboard", "game logic (tick)", "waiting for the GPU (frame begin)", "drawing (draw)", "finishing the frame", "idle wait" };
static volatile int stage = 0;
static volatile u64 beat = 0;
static volatile int wd_run = 1, suspended = 0;
static Thread wd_thread = NULL;
static void watchdog(void *arg) {
    (void)arg; u64 last = 0; int reported = 0, still = 0;
    while (wd_run) {
        svcSleepThread(1000000000LL);
        if (beat != last || suspended || stage == ST_KEYBOARD) { last = beat; still = 0; reported = 0; continue; }   /* HOME menu, sleep and the keyboard stop the loop on purpose */
        if (++still >= 5 && !reported) {
            reported = 1;
            FILE *f = fopen("sdmc:/3ds/slc/freeze.txt", "a");
            if (f) {
                int s0 = stage; if (s0 < 0 || s0 > ST_IDLE) s0 = 0;
                fprintf(f, "Main loop stopped for 5 s while %s, on page %s (frame %llu)\n", STAGE_NAMES[s0], core_last_page(), (unsigned long long)beat);
                fclose(f);
            }
        }
    }
}

static aptHookCookie hook;
static volatile int force_draw = 0;   /* redraw for a while after the HOME menu, sleep or the keyboard */
static void apt_cb(APT_HookType t, void *p) {
    (void)p;
    if (t == APTHOOK_ONSUSPEND || t == APTHOOK_ONSLEEP) { core_set_paused(1); suspended = 1; }
    else if (t == APTHOOK_ONRESTORE || t == APTHOOK_ONWAKEUP) { core_set_paused(0); force_draw = 30; suspended = 0; }
}

/* ------------------------------------------------------------------ main loop */
static const struct { u32 key; const char *name; } KEYS[] = {
    { KEY_A, "cross" }, { KEY_B, "circle" }, { KEY_X, "triangle" }, { KEY_Y, "square" },
    { KEY_L, "l" }, { KEY_ZL, "l" }, { KEY_R, "r" }, { KEY_ZR, "r" }, { KEY_START, "start" }, { KEY_SELECT, "select" },
    { KEY_DUP, "up" }, { KEY_DDOWN, "down" }, { KEY_DLEFT, "left" }, { KEY_DRIGHT, "right" },
};
static float axis(int v) { float f = v / 150.0f; return f > 1 ? 1 : f < -1 ? -1 : f; }

/* Old 3DS mode: on an Old 3DS, or forced on a New 3DS for testing (sdmc:/3ds/slc/old3ds.txt says "on") */
static int forced_old(void) {
    FILE *f = fopen("sdmc:/3ds/slc/old3ds.txt", "rb"); char b[8] = { 0 };
    if (!f) return 0;
    fread(b, 1, sizeof b - 1, f); fclose(f);
    return !strncmp(b, "on", 2);
}
int main(void) {
    bool is_new = false; APT_CheckNew3DS(&is_new);
    int low = !is_new || forced_old();
    osSetSpeedupEnable(!low);   /* forced mode also runs the New 3DS at the Old 3DS's 268 MHz without its extra cache */
    static void *ballast_heap = NULL, *ballast_linear = NULL;
    if (low && is_new) {        /* ...and with the Old 3DS's memory */
        if (__ctru_heap_size > OLD_HEAP_TARGET) ballast_heap = malloc(__ctru_heap_size - OLD_HEAP_TARGET);
        if (__ctru_linear_heap_size > OLD_LINEAR) ballast_linear = linearAlloc(__ctru_linear_heap_size - OLD_LINEAR);
    }
    gfxInitDefault();
    C3D_Init(C3D_DEFAULT_CMDBUF_SIZE * 2);
    C2D_Init(8192);
    C2D_Prepare();
    if (low) C3D_FrameRate(30);
    tgt[0] = C2D_CreateScreenTarget(GFX_TOP, GFX_LEFT);
    tgt[1] = C2D_CreateScreenTarget(GFX_BOTTOM, GFX_LEFT);
    romfsInit();
    mkdir("sdmc:/3ds", 0777); mkdir("sdmc:/3ds/slc", 0777);
    /* keep the previous session's log (it shows what happened before a freeze or crash) */
    remove("sdmc:/3ds/slc/log-prev.txt"); rename("sdmc:/3ds/slc/log.txt", "sdmc:/3ds/slc/log-prev.txt");
    log_file = fopen("sdmc:/3ds/slc/log.txt", "w");
    HIDUSER_EnableAccelerometer();
    aptHook(&hook, apt_cb, NULL);
    audio_init();

    {
        char b[160]; double m[2]; plat_mem(m);
        snprintf(b, sizeof b, "Slop's Last Cry 3DS: %s 3DS, %s mode; heap %.1f MB free, graphics %.1f MB free", is_new ? "New" : "Old", low ? "Old 3DS" : "New 3DS", m[0] / 1048576.0, m[1] / 1048576.0);
        plat_log(b);
    }
    (void)ballast_heap; (void)ballast_linear;
    const char *scripts[1] = { "game.js" };
    int ok = core_init(scripts, 1, 1, low, is_new);
    wd_thread = threadCreate(watchdog, NULL, 8 * 1024, 0x19, -2, false);
    double last = plat_time(), last_busy = last;
    int touching = 0, idle = 0, speed = !low; touchPosition lastTouch = { 0, 0 };
    while (ok && core_running && aptMainLoop()) {
        beat++; stage = ST_INPUT;
        hidScanInput();
        u32 down = hidKeysDown(), up = hidKeysUp(), held = hidKeysHeld();
        int input = (down | up) != 0 || (held & KEY_TOUCH) || touching;
        for (size_t i = 0; i < sizeof KEYS / sizeof KEYS[0]; i++) {
            if (down & KEYS[i].key) core_button(KEYS[i].name, 1);
            if (up & KEYS[i].key) core_button(KEYS[i].name, 0);
        }
        if (held & KEY_TOUCH) {
            touchPosition tp; hidTouchRead(&tp);
            if (!touching) { touching = 1; core_touch(0, 0, tp.px, tp.py); }
            else if (tp.px != lastTouch.px || tp.py != lastTouch.py) core_touch(1, 0, tp.px, tp.py);
            lastTouch = tp;
        } else if (touching) { touching = 0; core_touch(2, 0, lastTouch.px, lastTouch.py); }
        if (ime_pending) {
            ime_pending = 0; stage = ST_KEYBOARD;
            SwkbdState kb; char out[64] = { 0 };
            swkbdInit(&kb, SWKBD_TYPE_WESTERN, 2, 16);
            swkbdSetInitialText(&kb, ime_initial);
            swkbdSetValidation(&kb, SWKBD_NOTBLANK_NOTEMPTY, 0, 0);
            SwkbdButton b = swkbdInputText(&kb, out, sizeof out);
            if (b == SWKBD_BUTTON_CONFIRM && out[0]) core_ime_text(out);
            core_ime_text("\n");
            last = plat_time(); force_draw = 30;
        }
        circlePosition cp, cs; hidCircleRead(&cp); hidCstickRead(&cs);
        if (abs(cp.dx) > 40 || abs(cp.dy) > 40 || abs(cs.dx) > 40 || abs(cs.dy) > 40) input = 1;
        double now = plat_time();
        /* battery: the New 3DS's fast mode only while something happens, and the game logic at
         * half rate while nothing does */
        if (input) last_busy = now;
        if (!low) { int want = now - last_busy < 2.5; if (want != speed) { speed = want; osSetSpeedupEnable(want); } }
        if (idle >= 2 && !input && force_draw <= 0 && (idle & 1)) { idle++; stage = ST_IDLE; C3D_FrameSync(); continue; }
        double dt = now - last; last = now;
        if (dt > 0.1) dt = 0.1;
        stage = ST_TICK;
        int need = core_tick(dt, axis(cp.dx), -axis(cp.dy), axis(cs.dx), -axis(cs.dy));
        if (force_draw > 0) { force_draw--; need = 1; }
        if (!need) { idle++; stage = ST_IDLE; C3D_FrameSync(); continue; }   /* nothing moved: the screens keep their picture */
        idle = 0; last_busy = now;
        stage = ST_FRAMEBEGIN;
        C3D_FrameBegin(C3D_FRAME_SYNCDRAW);
        free_pending();
        C2D_TargetClear(tgt[0], C2D_Color32(0, 0, 0, 255));
        C2D_TargetClear(tgt[1], C2D_Color32(0, 0, 0, 255));
        gfx_target(0);
        stage = ST_DRAW;
        core_draw();
        stage = ST_FRAMEEND;
        C3D_FrameEnd(0);
    }
    wd_run = 0;
    if (wd_thread) { threadJoin(wd_thread, 2000000000LL); threadFree(wd_thread); }
    audio_exit();
    core_shutdown();
    C3D_FrameBegin(C3D_FRAME_SYNCDRAW); free_pending(); C3D_FrameEnd(0);
    aptUnhook(&hook);
    if (log_file) fclose(log_file);
    romfsExit();
    C2D_Fini(); C3D_Fini(); gfxExit();
    return 0;
}
