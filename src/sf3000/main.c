#include <libretro.h>
#include <libco.h>
#include <loop.h>
#include <sw_renderer.h>
#include <sf2000_audio.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define WIDTH 320
#define HEIGHT 240

static retro_environment_t environment_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_batch_cb;
static retro_input_poll_t input_poll_cb;
static retro_input_state_t input_state_cb;
static char data_path[1024], save_path[1024];
static bool loaded, started;
static cothread_t frontend_thread, game_thread;

void libretro_present_frame(const void *pixels, unsigned width, unsigned height, unsigned pitch) {
    if (video_cb) video_cb(pixels, width, height, (size_t)pitch * sizeof(uint16_t));
}

void retro_set_environment(retro_environment_t cb) { environment_cb = cb; }
void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_batch_cb = cb; }
void sf2000_send_audio(const int16_t *samples, unsigned frames) {
    if (audio_batch_cb && samples && frames) audio_batch_cb(samples, frames);
}
void retro_set_input_poll(retro_input_poll_t cb) { input_poll_cb = cb; }
void retro_set_input_state(retro_input_state_t cb) { input_state_cb = cb; }
void retro_set_controller_port_device(unsigned port, unsigned device) { (void)port; (void)device; }
unsigned retro_api_version(void) { return RETRO_API_VERSION; }
void retro_init(void) {}
void retro_deinit(void) { retro_unload_game(); }
void retro_reset(void) {}
size_t retro_serialize_size(void) { return 0; }
bool retro_serialize(void *data, size_t size) { (void)data; (void)size; return false; }
bool retro_unserialize(const void *data, size_t size) { (void)data; (void)size; return false; }
void retro_cheat_reset(void) {}
void retro_cheat_set(unsigned index, bool enabled, const char *code) { (void)index; (void)enabled; (void)code; }
unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }
void *retro_get_memory_data(unsigned id) { (void)id; return NULL; }
size_t retro_get_memory_size(unsigned id) { (void)id; return 0; }

void retro_get_system_info(struct retro_system_info *info) {
    *info = (struct retro_system_info){"Butterscotch", "1.0", "win|unx|butterscotch", true, false};
}

void retro_get_system_av_info(struct retro_system_av_info *info) {
    memset(info, 0, sizeof(*info));
    info->geometry = (struct retro_game_geometry){WIDTH, HEIGHT, WIDTH, HEIGHT, 4.0f / 3.0f};
    info->timing = (struct retro_system_timing){60.0, 22050.0};
}

bool retro_load_game(const struct retro_game_info *info) {
    if (!info || !info->path || strlen(info->path) >= sizeof(data_path)) return false;
    char content_dir[1024];
    snprintf(content_dir, sizeof(content_dir), "%s", info->path);
    char *slash = strrchr(content_dir, '/');
    if (slash) *slash = '\0'; else snprintf(content_dir, sizeof(content_dir), ".");

    const char *ext = strrchr(info->path, '.');
    bool is_marker = ext && strcasecmp(ext, ".butterscotch") == 0;
    if (!is_marker) {
        FILE *f = fopen(info->path, "rb");
        if (f) {
            fclose(f);
            snprintf(data_path, sizeof(data_path), "%s", info->path);
        }
    }

    const char *candidates[] = {"game.unx", "data.win"};
    bool found = data_path[0] != '\0';
    char data_dir[sizeof(content_dir)];
    snprintf(data_dir, sizeof(data_dir), "%s", content_dir);
    if (!found) {
        /* Keep large game assets out of FrogUI's ROM listing; older installs
         * with files directly in the system folder remain supported. */
        const char *dirs[] = {".data", "", NULL};
        for (unsigned d = 0; dirs[d] && !found; d++) {
            char candidate_dir[sizeof(content_dir)];
            int n = dirs[d][0]
                ? snprintf(candidate_dir, sizeof(candidate_dir), "%s/%s", content_dir, dirs[d])
                : snprintf(candidate_dir, sizeof(candidate_dir), "%s", content_dir);
            if (n < 0 || (size_t)n >= sizeof(candidate_dir)) return false;
            for (unsigned i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
                if (snprintf(data_path, sizeof(data_path), "%s/%s", candidate_dir, candidates[i]) >= (int)sizeof(data_path))
                    return false;
                FILE *f = fopen(data_path, "rb");
                if (f) {
                    fclose(f);
                    snprintf(data_dir, sizeof(data_dir), "%s", candidate_dir);
                    found = true;
                    break;
                }
            }
        }
    }
    if (!found && (strstr(info->path, ".win") || strstr(info->path, ".unx"))) {
        snprintf(data_path, sizeof(data_path), "%s", info->path);
        FILE *f = fopen(data_path, "rb");
        if (f) { fclose(f); found = true; }
    }
    if (!found) return false;

    snprintf(save_path, sizeof(save_path), "%s", content_dir);
    SwRenderer_setAssetDir(data_dir);
    loaded = true;
    return true;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info *info, size_t count) {
    (void)type; (void)info; (void)count;
    return false;
}

static void game_main(void) {
    enum retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;
    if (environment_cb) environment_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format);
    SwRendererConfig config = {WIDTH, HEIGHT, 3 * 1024 * 1024, false, false};
    SwRenderer_setConfig(&config);

    CommandLineArgs args = {0};
    args.dataWinPath = data_path;
    args.saveFolder = save_path;
    args.exitAtFrame = -1;
    args.renderer = SOFTWARE;
    args.osType = OS_LINUX;
    args.speedMultiplier = 1.0;
    args.loadType = DATAWINLOADTYPE_LOAD_PER_CHUNK;
    args.lazyRooms = true;
    args.lazyTextures = true;
    args.lazyAudio = true;
    loop(args, "butterscotch");
    loaded = false;
    for (;;) co_switch(frontend_thread);
}

void retro_run(void) {
    if (!loaded) return;
    if (input_poll_cb) input_poll_cb();
    frontend_thread = co_active();
    if (!started) {
        started = true;
        game_thread = co_create(1024 * 1024, game_main);
    }
    co_switch(game_thread);
}

void retro_unload_game(void) {
    if (game_thread) co_delete(game_thread);
    game_thread = NULL;
    loaded = started = false;
    data_path[0] = save_path[0] = '\0';
}

int16_t libretro_input(unsigned id) {
    return input_state_cb ? input_state_cb(0, RETRO_DEVICE_JOYPAD, 0, id) : 0;
}

void libretro_yield_frame(void) { co_switch(frontend_thread); }
