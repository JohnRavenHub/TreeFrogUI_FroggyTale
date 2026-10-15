#include "sf2000_audio.h"
#include "audio_system.h"
#include "data_win.h"
#include "utils.h"
#include "binary_utils.h"
#include "stb_ds.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* Forward declarations for stb_vorbis (compiled separately in VENDOR_SRCS) */
typedef struct stb_vorbis stb_vorbis;
typedef struct {
   char *alloc_buffer;
   int   alloc_buffer_length_in_bytes;
} stb_vorbis_alloc;

typedef struct {
   unsigned int sample_rate;
   int channels;
   unsigned int setup_memory_required;
   unsigned int setup_temp_memory_required;
   unsigned int temp_memory_required;
   int max_frame_size;
} stb_vorbis_info;

extern stb_vorbis *stb_vorbis_open_filename(const char *filename, int *error, const stb_vorbis_alloc *alloc_buffer);
extern stb_vorbis *stb_vorbis_open_memory(const unsigned char *data, int len, int *error, const stb_vorbis_alloc *alloc_buffer);
extern stb_vorbis_info stb_vorbis_get_info(stb_vorbis *f);
extern int stb_vorbis_get_samples_short_interleaved(stb_vorbis *f, int channels, short *buffer, int num_shorts);
extern int stb_vorbis_seek_start(stb_vorbis *f);
extern void stb_vorbis_close(stb_vorbis *f);

/* SF2000 hardware sample rate */
#define SF2000_AUDIO_RATE 22050
#define SF2000_AUDIO_CHANNELS 2

/* Distribute the fractional 367.5 samples/frame across alternating frames. */
#define MAX_SAMPLES_PER_FRAME ((SF2000_AUDIO_RATE + 59) / 60)

#define AUDIO_STREAM_INDEX_BASE 300000
#define SOUND_INSTANCE_ID_BASE 100000
#define MAX_SOUND_INSTANCES 16
#define MAX_AUDIO_STREAMS 16

static inline uint16_t readU16LE(const uint8_t* p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t readU32LE(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* WAV header parser helper */
static bool parseWavHeader(const uint8_t* data, uint32_t size,
                          const uint8_t** outAudioData, uint32_t* outAudioDataLen,
                          int32_t* outChannels, int32_t* outSampleRate, int32_t* outBitsPerSample) {
    if (size < 12 || memcmp(data, "RIFF", 4) != 0 || memcmp(data + 8, "WAVE", 4) != 0) {
        return false;
    }
    uint32_t offset = 12;
    *outAudioData = NULL;
    *outAudioDataLen = 0;
    *outChannels = 0;
    *outSampleRate = 0;
    *outBitsPerSample = 0;

    while (offset + 8 <= size) {
        char chunkId[4];
        memcpy(chunkId, data + offset, 4);
        uint32_t chunkLen = readU32LE(data + offset + 4);
        offset += 8;

        if (offset + chunkLen > size) break;

        if (memcmp(chunkId, "fmt ", 4) == 0 && chunkLen >= 16) {
            *outChannels = readU16LE(data + offset + 2);
            *outSampleRate = (int32_t)readU32LE(data + offset + 4);
            *outBitsPerSample = readU16LE(data + offset + 14);
        } else if (memcmp(chunkId, "data", 4) == 0) {
            *outAudioData = data + offset;
            *outAudioDataLen = chunkLen;
            break;
        }
        offset += chunkLen;
    }
    return (*outAudioData != NULL && *outAudioDataLen > 0 &&
            *outChannels > 0 && *outSampleRate > 0 && *outBitsPerSample == 16);
}

static char* resolveAudioPath(FileSystem* fs, const char* filename) {
    char* path = fs->vtable->resolvePath(fs, filename);
    FILE* f = path ? fopen(path, "rb") : NULL;
    if (f) { fclose(f); return path; }
    free(path);

    const char* base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    size_t n = strlen(base);
    if (strncmp(filename, "music/", 6) != 0 || n <= 4 ||
        strcasecmp(base + n - 4, ".ogg") != 0) return NULL;
    char mapped[512];
    int len = snprintf(mapped, sizeof(mapped), "mus_%s", base);
    if (len <= 0 || (size_t)len >= sizeof(mapped)) return NULL;
    path = fs->vtable->resolvePath(fs, mapped);
    f = path ? fopen(path, "rb") : NULL;
    if (f) fclose(f);
    else { free(path); path = NULL; }
    return path;
}

typedef struct {
    bool active;
    char* filePath;
    float initialGain;
    float initialPitch;
} AudioStreamEntry;

typedef struct {
    bool active;
    bool paused;
    bool loop;
    int32_t instanceId;
    int32_t soundIndex;
    float gain;
    float pitch;

    /* For embedded SFX */
    const int16_t* pcmData;
    uint32_t totalSamples; /* per channel */
    uint32_t samplePos;
    uint32_t samplePosFrac;
    int32_t channels;
    int32_t sampleRate;

    /* For streamed BGM (OGG Vorbis) */
    bool isStream;
    stb_vorbis* vorbis;
    int16_t streamScratch[4096];
    int32_t scratchSamples;
    int32_t scratchPos;
} SoundSlot;

struct Sf2000AudioSystem {
    AudioSystem base;
    FileSystem* fileSystem;
    AudioStreamEntry streams[MAX_AUDIO_STREAMS];
    SoundSlot slots[MAX_SOUND_INSTANCES];
    int32_t nextInstanceId;
    float masterGain;
};

static Sf2000AudioSystem* s_audio = NULL;
static uint32_t s_sample_phase;

/* External callback to libretro frontend in main.c */
extern void sf2000_send_audio(const int16_t *samples, unsigned frames);

static void sf2000AudioInit(AudioSystem* audio, DataWin* dataWin, FileSystem* fileSystem) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    sys->base.dw = dataWin;
    sys->fileSystem = fileSystem;
    arrput(sys->base.audioGroups, dataWin);
}

static void sf2000AudioDestroy(AudioSystem* audio) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (sys->slots[i].isStream && sys->slots[i].vorbis) {
            stb_vorbis_close(sys->slots[i].vorbis);
            sys->slots[i].vorbis = NULL;
        }
    }
    for (int i = 0; i < MAX_AUDIO_STREAMS; i++) {
        if (sys->streams[i].active && sys->streams[i].filePath) {
            free(sys->streams[i].filePath);
            sys->streams[i].filePath = NULL;
        }
    }
    free(audio->groupGains);
    arrfree(audio->audioGroups);
    s_audio = NULL;
    free(audio);
}

static void sf2000AudioUpdate(AudioSystem* audio, float deltaTime) {
    AudioSystem_updateGroupGains(audio, deltaTime);
}

static int32_t sf2000AudioCreateStream(AudioSystem* audio, const char* filename) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    int32_t freeSlot = -1;
    for (int i = 0; i < MAX_AUDIO_STREAMS; i++)
        if (!sys->streams[i].active) { freeSlot = i; break; }
    if (freeSlot < 0 || !filename || !sys->fileSystem) return -1;

    /* Undertale's GML uses music/name.ogg; its Linux package names these
     * same tracks mus_name.ogg beside game.unx. */
    char* path = resolveAudioPath(sys->fileSystem, filename);
    if (!path) return -1;
    sys->streams[freeSlot].active = true;
    sys->streams[freeSlot].filePath = path;
    sys->streams[freeSlot].initialGain = 1.0f;
    sys->streams[freeSlot].initialPitch = 1.0f;
    return AUDIO_STREAM_INDEX_BASE + freeSlot;
}

static bool sf2000AudioDestroyStream(AudioSystem* audio, int32_t streamIndex) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    int32_t slot = streamIndex - AUDIO_STREAM_INDEX_BASE;
    if (slot < 0 || slot >= MAX_AUDIO_STREAMS) return false;
    if (!sys->streams[slot].active) return false;

    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (sys->slots[i].active && sys->slots[i].soundIndex == streamIndex) {
            if (sys->slots[i].isStream && sys->slots[i].vorbis) {
                stb_vorbis_close(sys->slots[i].vorbis);
                sys->slots[i].vorbis = NULL;
            }
            sys->slots[i].active = false;
        }
    }

    if (sys->streams[slot].filePath) {
        free(sys->streams[slot].filePath);
        sys->streams[slot].filePath = NULL;
    }
    sys->streams[slot].active = false;
    return true;
}

static SoundSlot* findFreeSlot(Sf2000AudioSystem* sys) {
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (!sys->slots[i].active) return &sys->slots[i];
    }
    /* Steal oldest non-streaming slot if full */
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (!sys->slots[i].isStream) {
            return &sys->slots[i];
        }
    }
    return &sys->slots[0];
}

static int32_t sf2000AudioPlaySound(AudioSystem* audio, int32_t soundIndex, int32_t priority, bool loop) {
    (void)priority;
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    DataWin* dw = audio->dw;
    if (!dw) return -1;

    bool isStream = (soundIndex >= AUDIO_STREAM_INDEX_BASE);
    const char* streamPath = NULL;
    Sound* sound = NULL;

    if (isStream) {
        int32_t streamSlot = soundIndex - AUDIO_STREAM_INDEX_BASE;
        if (streamSlot < 0 || streamSlot >= MAX_AUDIO_STREAMS || !sys->streams[streamSlot].active) {
            return -1;
        }
        streamPath = sys->streams[streamSlot].filePath;
    } else {
        if (soundIndex < 0 || (uint32_t)soundIndex >= dw->sond.count) {
            return -1;
        }
        sound = &dw->sond.sounds[soundIndex];
    }

    SoundSlot* slot = findFreeSlot(sys);
    if (!slot) return -1;

    if (slot->active && slot->isStream && slot->vorbis) {
        stb_vorbis_close(slot->vorbis);
        slot->vorbis = NULL;
    }

    slot->active = false;
    slot->isStream = false;
    slot->vorbis = NULL;
    slot->pcmData = NULL;
    slot->paused = false;
    slot->loop = loop;
    slot->instanceId = sys->nextInstanceId++;
    slot->soundIndex = soundIndex;
    slot->samplePos = 0;
    slot->samplePosFrac = 0;
    slot->gain = 1.0f;
    slot->pitch = 1.0f;

    if (isStream) {
        int error = 0;
        slot->vorbis = stb_vorbis_open_filename((char*)streamPath, &error, NULL);
        if (!slot->vorbis) return -1;
        stb_vorbis_info info = stb_vorbis_get_info(slot->vorbis);
        slot->isStream = true;
        slot->channels = 2;
        slot->sampleRate = (int32_t)info.sample_rate;
        slot->gain = sys->streams[soundIndex - AUDIO_STREAM_INDEX_BASE].initialGain;
        slot->pitch = sys->streams[soundIndex - AUDIO_STREAM_INDEX_BASE].initialPitch;
        slot->scratchSamples = slot->scratchPos = 0;
        slot->active = true;
        return slot->instanceId;
    }

    /* Embedded SFX path */
    bool isRegular = (sound->flags & AUDIO_ENTRY_FLAG_REGULAR) == AUDIO_ENTRY_FLAG_REGULAR;
    bool isEmbedded = (sound->flags & AUDIO_ENTRY_FLAG_IS_EMBEDDED) != 0;
    bool isCompressed = (sound->flags & AUDIO_ENTRY_FLAG_IS_COMPRESSED) != 0;
    bool inAudo = !isRegular || isEmbedded || isCompressed;

    if (inAudo && sound->audioFile >= 0 && (uint32_t)sound->audioFile < dw->audo.count) {
        DataWin_loadAudoIfNeeded(dw, (uint32_t)sound->audioFile);
        AudioEntry* entry = &dw->audo.entries[sound->audioFile];
        if (entry->present && entry->data) {
            const uint8_t* audioData = NULL;
            uint32_t audioLen = 0;
            int32_t ch = 0, rate = 0, bits = 0;
            if (parseWavHeader(entry->data, entry->dataSize, &audioData, &audioLen, &ch, &rate, &bits)) {
                slot->isStream = false;
                slot->pcmData = (const int16_t*)audioData;
                slot->channels = ch;
                slot->sampleRate = rate;
                slot->totalSamples = audioLen / (ch * sizeof(int16_t));
                slot->gain = sound->volume;
                slot->pitch = sound->pitch;
                slot->active = true;
                return slot->instanceId;
            }
            int error = 0;
            slot->vorbis = stb_vorbis_open_memory(entry->data, (int)entry->dataSize, &error, NULL);
            if (slot->vorbis) {
                stb_vorbis_info info = stb_vorbis_get_info(slot->vorbis);
                slot->isStream = true;
                slot->channels = 2;
                slot->sampleRate = (int32_t)info.sample_rate;
                slot->gain = sound->volume;
                slot->pitch = sound->pitch;
                slot->scratchSamples = slot->scratchPos = 0;
                slot->active = true;
                return slot->instanceId;
            }
        }
    } else {
        char filename[512];
        const char* file = sound->file;
        if (!file || !file[0]) return -1;
        size_t n = strlen(file);
        if (strchr(file, '.')) snprintf(filename, sizeof(filename), "%s", file);
        else snprintf(filename, sizeof(filename), "%s.ogg", file);
        char* path = resolveAudioPath(sys->fileSystem, filename);
        int error = 0;
        slot->vorbis = path ? stb_vorbis_open_filename(path, &error, NULL) : NULL;
        free(path);
        if (slot->vorbis) {
            stb_vorbis_info info = stb_vorbis_get_info(slot->vorbis);
            slot->isStream = true;
            slot->channels = 2;
            slot->sampleRate = (int32_t)info.sample_rate;
            slot->gain = sound->volume;
            slot->pitch = sound->pitch;
            slot->scratchSamples = slot->scratchPos = 0;
            slot->active = true;
            return slot->instanceId;
        }
    }

    return -1;
}

static void sf2000AudioStopSound(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            if (slot->isStream && slot->vorbis) {
                stb_vorbis_close(slot->vorbis);
                slot->vorbis = NULL;
            }
            slot->active = false;
        }
    }
}

static void sf2000AudioStopAll(AudioSystem* audio) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active) {
            if (slot->isStream && slot->vorbis) {
                stb_vorbis_close(slot->vorbis);
                slot->vorbis = NULL;
            }
            slot->active = false;
        }
    }
}

static bool sf2000AudioIsPlaying(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            return !slot->paused;
        }
    }
    return false;
}

static void sf2000AudioPauseSound(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            slot->paused = true;
        }
    }
}

static void sf2000AudioResumeSound(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            slot->paused = false;
        }
    }
}

static void sf2000AudioPauseAll(AudioSystem* audio) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (sys->slots[i].active) sys->slots[i].paused = true;
    }
}

static void sf2000AudioResumeAll(AudioSystem* audio) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        if (sys->slots[i].active) sys->slots[i].paused = false;
    }
}

static void sf2000AudioSetSoundGain(AudioSystem* audio, int32_t soundOrInstance, float gain, uint32_t timeMs) {
    (void)timeMs;
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            slot->gain = gain;
        }
    }
}

static float sf2000AudioGetSoundGain(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            return slot->gain;
        }
    }
    return 1.0f;
}

static void sf2000AudioSetSoundPitch(AudioSystem* audio, int32_t soundOrInstance, float pitch) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            slot->pitch = pitch;
        }
    }
}

static float sf2000AudioGetSoundPitch(AudioSystem* audio, int32_t soundOrInstance) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &sys->slots[i];
        if (slot->active && (slot->instanceId == soundOrInstance || slot->soundIndex == soundOrInstance)) {
            return slot->pitch;
        }
    }
    return 1.0f;
}

static void sf2000AudioSetMasterGain(AudioSystem* audio, float gain) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)audio;
    sys->masterGain = gain;
}

static void noopSetSpatial(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t id, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float z, MAYBE_UNUSED float ref, MAYBE_UNUSED float max, MAYBE_UNUSED float factor) {}
static void noopSetListener(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float z) {}
static float noopGetPos(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t id) { return 0.0f; }
static void noopSetPos(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t id, MAYBE_UNUSED float pos) {}
static float noopGetLength(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t id) { return 1.0f; }
static void noopSetChannelCount(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t c) {}
static void noopSetMasterGainForListener(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED float gain, MAYBE_UNUSED int32_t listenerId) {}
static void noopSetGroupGain(AudioSystem* audio, int32_t groupIndex, float gain, uint32_t timeMs) {
    AudioSystem_setGroupGain(audio, groupIndex, gain, timeMs);
}
static void noopGroupLoad(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t g) {}
static bool noopGroupIsLoaded(MAYBE_UNUSED AudioSystem* a, MAYBE_UNUSED int32_t g) { return true; }

static AudioSystemVtable s_sf2000AudioVtable = {
    .init = sf2000AudioInit,
    .destroy = sf2000AudioDestroy,
    .update = sf2000AudioUpdate,
    .playSound = sf2000AudioPlaySound,
    .setSoundSpatial = noopSetSpatial,
    .setListenerPosition = noopSetListener,
    .stopSound = sf2000AudioStopSound,
    .stopAll = sf2000AudioStopAll,
    .isPlaying = sf2000AudioIsPlaying,
    .pauseSound = sf2000AudioPauseSound,
    .resumeSound = sf2000AudioResumeSound,
    .pauseAll = sf2000AudioPauseAll,
    .resumeAll = sf2000AudioResumeAll,
    .suspend = sf2000AudioPauseAll,
    .resume = sf2000AudioResumeAll,
    .setSoundGain = sf2000AudioSetSoundGain,
    .getSoundGain = sf2000AudioGetSoundGain,
    .setSoundPitch = sf2000AudioSetSoundPitch,
    .getSoundPitch = sf2000AudioGetSoundPitch,
    .getTrackPosition = noopGetPos,
    .setTrackPosition = noopSetPos,
    .getSoundLength = noopGetLength,
    .setMasterGain = sf2000AudioSetMasterGain,
    .setMasterGainForListener = noopSetMasterGainForListener,
    .setChannelCount = noopSetChannelCount,
    .setGroupGain = noopSetGroupGain,
    .groupLoad = noopGroupLoad,
    .groupIsLoaded = noopGroupIsLoaded,
    .createStream = sf2000AudioCreateStream,
    .destroyStream = sf2000AudioDestroyStream,
};

Sf2000AudioSystem* Sf2000AudioSystem_create(DataWin* dataWin) {
    Sf2000AudioSystem* sys = (Sf2000AudioSystem*)safeCalloc(1, sizeof(Sf2000AudioSystem));
    sys->base.vtable = &s_sf2000AudioVtable;
    sys->base.dw = dataWin;
    sys->nextInstanceId = SOUND_INSTANCE_ID_BASE;
    sys->masterGain = 1.0f;
    s_sample_phase = 0;
    s_audio = sys;
    return sys;
}

/* Mix buffer for 1 video frame */
static int32_t s_mixAccum[MAX_SAMPLES_PER_FRAME * SF2000_AUDIO_CHANNELS];
static int16_t s_mixOut[MAX_SAMPLES_PER_FRAME * SF2000_AUDIO_CHANNELS];

static unsigned samples_this_frame(void) {
    s_sample_phase += SF2000_AUDIO_RATE;
    unsigned samples = s_sample_phase / 60;
    s_sample_phase %= 60;
    return samples;
}

void Sf2000AudioSystem_renderFrame(void) {
    if (!s_audio) return;

    unsigned frameSamples = samples_this_frame();
    memset(s_mixAccum, 0, sizeof(s_mixAccum));

    for (int i = 0; i < MAX_SOUND_INSTANCES; i++) {
        SoundSlot* slot = &s_audio->slots[i];
        if (!slot->active || slot->paused) continue;

        float effectiveGain = slot->gain * s_audio->masterGain;
        effectiveGain *= AudioSystem_soundGroupGain(&s_audio->base, slot->soundIndex);
        int32_t gainQ12 = (int32_t)(effectiveGain * 4096.0f);
        if (gainQ12 <= 0) continue;

        /* Fixed point resampling ratio: (sampleRate * pitch) / 22050 */
        uint32_t step = (uint32_t)(((uint64_t)slot->sampleRate * (uint32_t)(slot->pitch * 65536.0f)) / SF2000_AUDIO_RATE);
        if (step == 0) step = 65536;

        if (slot->isStream && slot->vorbis) {
            const int capacity = (int)(sizeof(slot->streamScratch) / sizeof(slot->streamScratch[0]) / 2);
            double ratio = (double)slot->sampleRate * slot->pitch / SF2000_AUDIO_RATE;
            if (ratio < 0.01) ratio = 1.0;
            uint32_t stepStream = (uint32_t)(ratio * 65536.0);
            if (!stepStream) stepStream = 1;
            uint32_t maxPhase = slot->samplePosFrac + (frameSamples - 1) * stepStream;
            int needed = (int)(maxPhase >> 16) + 2;
            while (slot->scratchSamples < needed && slot->scratchSamples < capacity) {
                int got = stb_vorbis_get_samples_short_interleaved(slot->vorbis, 2,
                    slot->streamScratch + slot->scratchSamples * 2,
                    (capacity - slot->scratchSamples) * 2);
                if (got <= 0) {
                    if (slot->loop && stb_vorbis_seek_start(slot->vorbis)) continue;
                    break;
                }
                slot->scratchSamples += got;
            }
            for (unsigned s = 0; s < frameSamples; s++) {
                uint32_t idx = slot->samplePosFrac >> 16;
                if ((int)idx >= slot->scratchSamples) break;
                uint32_t frac = slot->samplePosFrac & 0xffff;
                int next = idx + 1 < (uint32_t)slot->scratchSamples ? (int)idx + 1 : (int)idx;
                for (int ch = 0; ch < 2; ch++) {
                    int32_t a = slot->streamScratch[idx * 2 + ch];
                    int32_t b = slot->streamScratch[next * 2 + ch];
                    int32_t sample = a + (int32_t)(((int64_t)(b - a) * frac) >> 16);
                    s_mixAccum[s * 2 + ch] += (sample * gainQ12) >> 12;
                }
                slot->samplePosFrac += stepStream;
            }
            int consumed = (int)(slot->samplePosFrac >> 16);
            if (consumed > slot->scratchSamples) consumed = slot->scratchSamples;
            slot->scratchSamples -= consumed;
            slot->samplePosFrac &= 0xffff;
            if (consumed && slot->scratchSamples)
                memmove(slot->streamScratch, slot->streamScratch + consumed * 2,
                    (size_t)slot->scratchSamples * 2 * sizeof(int16_t));
            if (slot->scratchSamples == 0 && !slot->loop && consumed == 0)
                slot->active = false;
            continue;
        }
        if (!slot->pcmData) continue;
        for (unsigned s = 0; s < frameSamples; s++) {
            if (slot->samplePos >= slot->totalSamples) {
                if (slot->loop) {
                    slot->samplePos = 0;
                } else {
                    slot->active = false;
                    break;
                }
            }

            int16_t left, right;
            if (slot->channels == 1) {
                left = right = slot->pcmData[slot->samplePos];
            } else {
                left  = slot->pcmData[slot->samplePos * 2];
                right = slot->pcmData[slot->samplePos * 2 + 1];
            }

            s_mixAccum[s * 2]     += (left * gainQ12) >> 12;
            s_mixAccum[s * 2 + 1] += (right * gainQ12) >> 12;

            slot->samplePosFrac += step;
            slot->samplePos += (slot->samplePosFrac >> 16);
            slot->samplePosFrac &= 0xFFFF;
        }
    }

    /* Clamp to 16-bit PCM and send to frontend */
    for (unsigned i = 0; i < frameSamples * SF2000_AUDIO_CHANNELS; i++) {
        int32_t val = s_mixAccum[i];
        if (val > 32767) val = 32767;
        else if (val < -32768) val = -32768;
        s_mixOut[i] = (int16_t)val;
    }

    sf2000_send_audio(s_mixOut, frameSamples);
}
