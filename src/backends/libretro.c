#include <libretro.h>
#include <stdarg.h>
#include <string.h>
#include "platformdefs.h"
#include "runner_keyboard.h"
#include "runner_gamepad.h"
#include "gettime.h"
#include "sw_renderer.h"
#include "sf2000_audio.h"
#include "log.h"

extern int16_t libretro_input(unsigned id);
extern void libretro_yield_frame(void);
static Runner *runner;
static bool old_keys[256];

bool platformInit(int32_t w, int32_t h, const char *title, bool headless) {
    (void)w; (void)h; (void)title; (void)headless;
    return true;
}
void platformInitFunctions(Runner *r) { runner = r; }
void platformExit(void) { runner = NULL; }
void platformSwapBuffers(void) {
    SwRenderer_present();
    Sf2000AudioSystem_renderFrame();
}
void *platformGetProcAddress(const char *name) { (void)name; return NULL; }
bool platformHandleEvents(void) {
    if (!runner) return false;
    bool up = libretro_input(RETRO_DEVICE_ID_JOYPAD_UP);
    bool down = libretro_input(RETRO_DEVICE_ID_JOYPAD_DOWN);
    bool left = libretro_input(RETRO_DEVICE_ID_JOYPAD_LEFT);
    bool right = libretro_input(RETRO_DEVICE_ID_JOYPAD_RIGHT);
    bool confirm = libretro_input(RETRO_DEVICE_ID_JOYPAD_A) || libretro_input(RETRO_DEVICE_ID_JOYPAD_R);
    bool cancel = libretro_input(RETRO_DEVICE_ID_JOYPAD_B) || libretro_input(RETRO_DEVICE_ID_JOYPAD_L);
    bool menu = libretro_input(RETRO_DEVICE_ID_JOYPAD_X) || libretro_input(RETRO_DEVICE_ID_JOYPAD_SELECT);
    const int keys[] = {VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, 'Z', VK_ENTER, VK_SPACE, 'X', VK_SHIFT, 'C', VK_CONTROL};
    const bool down_now[] = {up, down, left, right, confirm, confirm, confirm, cancel, cancel, menu, menu};
    for (unsigned i = 0; i < sizeof(keys)/sizeof(keys[0]); i++) {
        int key = keys[i];
        if (down_now[i] && !old_keys[key]) RunnerKeyboard_onKeyDown(runner->keyboard, key);
        if (!down_now[i] && old_keys[key]) RunnerKeyboard_onKeyUp(runner->keyboard, key);
        old_keys[key] = down_now[i];
    }
    GamepadSlot *pad = &runner->gamepads->slots[0];
    pad->connected = true;
    runner->gamepads->connectedCount = 1;
    memset(pad->buttonDown, 0, sizeof(pad->buttonDown));
    pad->buttonDown[0] = confirm;
    pad->buttonDown[1] = cancel;
    pad->buttonDown[3] = menu;
    pad->buttonDown[8] = libretro_input(RETRO_DEVICE_ID_JOYPAD_SELECT);
    pad->buttonDown[9] = libretro_input(RETRO_DEVICE_ID_JOYPAD_START);
    pad->buttonDown[12] = up; pad->buttonDown[13] = down;
    pad->buttonDown[14] = left; pad->buttonDown[15] = right;
    for (int i = 0; i < GP_BUTTON_COUNT; ++i) {
        pad->buttonPressed[i] = pad->buttonDown[i] && !pad->buttonDownPrev[i];
        pad->buttonReleased[i] = !pad->buttonDown[i] && pad->buttonDownPrev[i];
        pad->buttonValue[i] = pad->buttonDown[i] ? 1.0f : 0.0f;
        pad->buttonDownPrev[i] = pad->buttonDown[i];
    }
    pad->axisValue[0] = right ? 1.0f : left ? -1.0f : 0.0f;
    pad->axisValue[1] = down ? 1.0f : up ? -1.0f : 0.0f;
    return false;
}
void platformGetMousePos(double *x, double *y) { if (x) *x=0; if (y) *y=0; }
bool platformGetWindowSize(int32_t *w, int32_t *h) { if(w)*w=320; if(h)*h=240; return true; }
bool platformGetScaledWindowSize(int32_t *w, int32_t *h) { return platformGetWindowSize(w,h); }
void platformSetWindowSize(int32_t w, int32_t h) { (void)w; (void)h; }
void platformSetWindowTitle(const char *title) { (void)title; }
void platformSleepUntil(uint64_t time) { (void)time; libretro_yield_frame(); }

void platformLog(const logType type, const char *format, va_list args) {
    (void)type; vfprintf(stderr, format, args);
}
