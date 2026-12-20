#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linux_sdl2_internal.h"
#include "sound.h"
#include "midi.h"
#include <SDL2/SDL.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern int dxball_linux_get_fd(DxBallHandle handle);

/* =========================================================================
 * DirectSound 1 Software PCM Mixer (SDL2 Audio)
 * ========================================================================= */

#define MIX_RATE 44100
#define MAX_SOUND_BUFFERS 128

typedef struct LinuxSoundBuffer {
    DxBallSoundBuffer base;
    int is_primary;
    int ref_count;
    int active;
    int playing;
    int looping;
    int channels;
    int bits_per_sample;
    uint32_t base_rate;
    uint32_t current_rate;
    int32_t pan_db;     /* DirectSound: -10000..+10000 hundredths of dB */
    int32_t volume_db;  /* DirectSound: -10000..0 hundredths of dB */
    float gain_l;
    float gain_r;
    uint8_t *data;
    uint32_t bytes;
    uint32_t frames;
    double play_pos;    /* in source frames */
} LinuxSoundBuffer;

typedef struct LinuxSoundDevice {
    DxBallSoundDevice base;
    int ref_count;
    SDL_AudioDeviceID audio_dev;
} LinuxSoundDevice;

static pthread_mutex_t mix_mutex = PTHREAD_MUTEX_INITIALIZER;
static LinuxSoundBuffer *active_buffers[MAX_SOUND_BUFFERS];
static int active_buffer_count = 0;

static float ds_db_to_linear(int32_t db_hundredths)
{
    if (db_hundredths <= -10000) return 0.0f;
    if (db_hundredths >= 0) return 1.0f;
    return powf(10.0f, (float)db_hundredths / 2000.0f);
}

static void update_buffer_gains(LinuxSoundBuffer *b)
{
    float vol = ds_db_to_linear(b->volume_db);
    float pan_l = 1.0f;
    float pan_r = 1.0f;
    if (b->pan_db > 0) {
        pan_l = ds_db_to_linear(-b->pan_db);
    } else if (b->pan_db < 0) {
        pan_r = ds_db_to_linear(b->pan_db);
    }
    b->gain_l = vol * pan_l;
    b->gain_r = vol * pan_r;
}

static void register_buffer(LinuxSoundBuffer *b)
{
    pthread_mutex_lock(&mix_mutex);
    if (active_buffer_count < MAX_SOUND_BUFFERS) {
        active_buffers[active_buffer_count++] = b;
    }
    pthread_mutex_unlock(&mix_mutex);
}

static void unregister_buffer(LinuxSoundBuffer *b)
{
    int i;
    pthread_mutex_lock(&mix_mutex);
    for (i = 0; i < active_buffer_count; ++i) {
        if (active_buffers[i] == b) {
            active_buffers[i] = active_buffers[--active_buffer_count];
            break;
        }
    }
    pthread_mutex_unlock(&mix_mutex);
}

static void sample_frame(const LinuxSoundBuffer *b, uint32_t idx, float *out_l, float *out_r)
{
    if (idx >= b->frames) {
        *out_l = 0.0f;
        *out_r = 0.0f;
        return;
    }
    if (b->bits_per_sample == 8) {
        if (b->channels == 1) {
            float v = ((float)b->data[idx] - 128.0f) / 128.0f;
            *out_l = v;
            *out_r = v;
        } else {
            *out_l = ((float)b->data[idx * 2] - 128.0f) / 128.0f;
            *out_r = ((float)b->data[idx * 2 + 1] - 128.0f) / 128.0f;
        }
    } else if (b->bits_per_sample == 16) {
        const int16_t *pcm = (const int16_t *)b->data;
        if (b->channels == 1) {
            float v = (float)pcm[idx] / 32768.0f;
            *out_l = v;
            *out_r = v;
        } else {
            *out_l = (float)pcm[idx * 2] / 32768.0f;
            *out_r = (float)pcm[idx * 2 + 1] / 32768.0f;
        }
    } else {
        *out_l = 0.0f;
        *out_r = 0.0f;
    }
}

static void audio_mix_callback(void *userdata, Uint8 *stream, int len)
{
    int16_t *out = (int16_t *)stream;
    int frames = len / (2 * (int)sizeof(int16_t));
    int i, bi;
    (void)userdata;

    if (frames <= 0) return;

    pthread_mutex_lock(&mix_mutex);
    for (i = 0; i < frames; ++i) {
        float acc_l = 0.0f;
        float acc_r = 0.0f;

        if (!dxball_sound_suspended) {
            for (bi = 0; bi < active_buffer_count; ++bi) {
                LinuxSoundBuffer *b = active_buffers[bi];
                double step;
                uint32_t i0, i1;
                float frac, l0, r0, l1, r1, sl, sr;

                if (b->is_primary || !b->playing || b->data == NULL || b->frames == 0) continue;

                step = (double)b->current_rate / (double)MIX_RATE;
                if (step <= 0.0) step = 1.0;

                i0 = (uint32_t)b->play_pos;
                if (i0 >= b->frames) {
                    if (b->looping) {
                        b->play_pos = fmod(b->play_pos, (double)b->frames);
                        i0 = (uint32_t)b->play_pos;
                    } else {
                        b->playing = 0;
                        b->play_pos = 0.0;
                        continue;
                    }
                }
                i1 = i0 + 1;
                if (i1 >= b->frames) i1 = b->looping ? 0 : i0;
                frac = (float)(b->play_pos - (double)i0);

                sample_frame(b, i0, &l0, &r0);
                sample_frame(b, i1, &l1, &r1);
                sl = l0 + (l1 - l0) * frac;
                sr = r0 + (r1 - r0) * frac;

                acc_l += sl * b->gain_l;
                acc_r += sr * b->gain_r;

                b->play_pos += step;
                if (b->play_pos >= (double)b->frames) {
                    if (b->looping) {
                        b->play_pos = fmod(b->play_pos, (double)b->frames);
                    } else {
                        b->playing = 0;
                        b->play_pos = 0.0;
                    }
                }
            }
        }

        if (acc_l > 1.0f) acc_l = 1.0f;
        else if (acc_l < -1.0f) acc_l = -1.0f;
        if (acc_r > 1.0f) acc_r = 1.0f;
        else if (acc_r < -1.0f) acc_r = -1.0f;

        out[i * 2] = (int16_t)(acc_l * 32767.0f);
        out[i * 2 + 1] = (int16_t)(acc_r * 32767.0f);
    }
    pthread_mutex_unlock(&mix_mutex);
}

static DxBallUInt DXBALL_DDCALL sbuf_release(DxBallSoundBuffer *self)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    if (b == NULL) return 0;
    if (--b->ref_count > 0) return (DxBallUInt)b->ref_count;
    unregister_buffer(b);
    free(b->data);
    free(b);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_get_volume(DxBallSoundBuffer *self, DxBallInt *volume)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    if (volume != NULL) *volume = b->volume_db;
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_get_pan(DxBallSoundBuffer *self, DxBallInt *pan)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    if (pan != NULL) *pan = b->pan_db;
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_get_frequency(DxBallSoundBuffer *self, DxBallUInt *freq)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    if (freq != NULL) *freq = b->current_rate;
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_get_status(DxBallSoundBuffer *self, DxBallUInt *status)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    DxBallUInt st = 0;
    if (b->playing) {
        st |= 1; /* DSBSTATUS_PLAYING */
        if (b->looping) st |= 4; /* DSBSTATUS_LOOPING */
    }
    if (status != NULL) *status = st;
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_lock(DxBallSoundBuffer *self, DxBallUInt offset, DxBallUInt bytes,
    void **ptr1, DxBallUInt *bytes1, void **ptr2, DxBallUInt *bytes2, DxBallUInt flags)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    (void)flags;
    if (b->data == NULL || offset >= b->bytes) {
        if (ptr1 != NULL) *ptr1 = NULL;
        if (bytes1 != NULL) *bytes1 = 0;
        if (ptr2 != NULL) *ptr2 = NULL;
        if (bytes2 != NULL) *bytes2 = 0;
        return 0;
    }
    pthread_mutex_lock(&mix_mutex);
    if (bytes == 0 || offset + bytes > b->bytes) bytes = b->bytes - offset;
    if (ptr1 != NULL) *ptr1 = b->data + offset;
    if (bytes1 != NULL) *bytes1 = bytes;
    if (ptr2 != NULL) *ptr2 = NULL;
    if (bytes2 != NULL) *bytes2 = 0;
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_unlock(DxBallSoundBuffer *self,
    void *ptr1, DxBallUInt bytes1, void *ptr2, DxBallUInt bytes2)
{
    (void)self;
    (void)ptr1;
    (void)bytes1;
    (void)ptr2;
    (void)bytes2;
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_play(DxBallSoundBuffer *self,
    DxBallUInt reserved1, DxBallUInt priority, DxBallUInt flags)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    (void)reserved1;
    (void)priority;
    pthread_mutex_lock(&mix_mutex);
    b->looping = (flags & 1) ? 1 : 0;
    if (!b->is_primary) {
        if (!b->playing || !b->looping) b->play_pos = 0.0;
        b->playing = 1;
    } else {
        b->playing = 1;
    }
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_stop(DxBallSoundBuffer *self)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    pthread_mutex_lock(&mix_mutex);
    b->playing = 0;
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_set_position(DxBallSoundBuffer *self, DxBallUInt pos)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    uint32_t frame_bytes = (uint32_t)((b->bits_per_sample / 8) * b->channels);
    pthread_mutex_lock(&mix_mutex);
    b->play_pos = (frame_bytes > 0) ? (double)(pos / frame_bytes) : 0.0;
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_set_volume(DxBallSoundBuffer *self, DxBallInt volume)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    pthread_mutex_lock(&mix_mutex);
    if (volume > 0) volume = 0;
    if (volume < -10000) volume = -10000;
    b->volume_db = volume;
    update_buffer_gains(b);
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_set_pan(DxBallSoundBuffer *self, DxBallInt pan)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    pthread_mutex_lock(&mix_mutex);
    if (pan > 10000) pan = 10000;
    if (pan < -10000) pan = -10000;
    b->pan_db = pan;
    update_buffer_gains(b);
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_set_frequency(DxBallSoundBuffer *self, DxBallUInt freq)
{
    LinuxSoundBuffer *b = (LinuxSoundBuffer *)self;
    pthread_mutex_lock(&mix_mutex);
    if (freq == 0) freq = b->base_rate;
    if (freq < 100) freq = 100;
    if (freq > 100000) freq = 100000;
    b->current_rate = freq;
    pthread_mutex_unlock(&mix_mutex);
    return 0;
}

static DxBallInt DXBALL_DDCALL sbuf_restore(DxBallSoundBuffer *self)
{
    (void)self;
    return 0;
}

static const DxBallSoundBufferVTable sound_buffer_vtable = {
    NULL, NULL,
    sbuf_release,
    NULL, NULL, NULL,
    sbuf_get_volume,
    sbuf_get_pan,
    sbuf_get_frequency,
    sbuf_get_status,
    NULL,
    sbuf_lock,
    sbuf_play,
    sbuf_set_position,
    NULL,
    sbuf_set_volume,
    sbuf_set_pan,
    sbuf_set_frequency,
    sbuf_stop,
    sbuf_unlock,
    sbuf_restore
};

static DxBallUInt DXBALL_DDCALL sdev_release(DxBallSoundDevice *self)
{
    LinuxSoundDevice *d = (LinuxSoundDevice *)self;
    if (d == NULL) return 0;
    if (--d->ref_count > 0) return (DxBallUInt)d->ref_count;
    if (d->audio_dev != 0) {
        SDL_PauseAudioDevice(d->audio_dev, 1);
        SDL_CloseAudioDevice(d->audio_dev);
        d->audio_dev = 0;
    }
    free(d);
    return 0;
}

static DxBallInt DXBALL_DDCALL sdev_set_coop(DxBallSoundDevice *self, DxBallHandle window, DxBallUInt level)
{
    (void)self;
    (void)window;
    (void)level;
    return 0;
}

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static DxBallInt DXBALL_DDCALL sdev_create_buffer(DxBallSoundDevice *self,
    const DxBallSoundBufferDesc *desc, DxBallSoundBuffer **out_buf, void *outer)
{
    LinuxSoundBuffer *b;
    (void)self;
    (void)outer;
    if (desc == NULL || out_buf == NULL) return -1;

    b = (LinuxSoundBuffer *)calloc(1, sizeof(*b));
    if (b == NULL) return -1;
    b->base.vtable = &sound_buffer_vtable;
    b->ref_count = 1;
    b->volume_db = 0;
    b->pan_db = 0;
    update_buffer_gains(b);

    if ((desc->flags & 1) != 0 || desc->format == NULL) {
        b->is_primary = 1;
        b->channels = 2;
        b->bits_per_sample = 16;
        b->base_rate = MIX_RATE;
        b->current_rate = MIX_RATE;
        *out_buf = &b->base;
        return 0;
    }

    {
        const uint8_t *fmt = (const uint8_t *)desc->format;
        uint16_t audio_fmt = read_le16(fmt + 0);
        uint16_t channels = read_le16(fmt + 2);
        uint32_t rate = read_le32(fmt + 4);
        uint16_t bits = read_le16(fmt + 14);
        uint32_t frame_bytes;

        if (audio_fmt != 1 || (channels != 1 && channels != 2) ||
            (bits != 8 && bits != 16) || rate == 0 || desc->bytes == 0) {
            free(b);
            return -1;
        }
        frame_bytes = (uint32_t)((bits / 8) * channels);
        b->channels = channels;
        b->bits_per_sample = bits;
        b->base_rate = rate;
        b->current_rate = rate;
        b->bytes = desc->bytes;
        b->frames = desc->bytes / frame_bytes;
        b->data = (uint8_t *)calloc(1, desc->bytes);
        if (b->data == NULL) {
            free(b);
            return -1;
        }
        register_buffer(b);
        *out_buf = &b->base;
        return 0;
    }
}

static const DxBallSoundDeviceVTable sound_device_vtable = {
    NULL, NULL,
    sdev_release,
    sdev_create_buffer,
    NULL, NULL,
    sdev_set_coop
};

static DxBallInt DXBALL_DDCALL linux_direct_sound_create(void *guid,
    DxBallSoundDevice **out_dev, void *outer)
{
    LinuxSoundDevice *d;
    SDL_AudioSpec want, have;
    (void)guid;
    (void)outer;
    if (out_dev == NULL) return -1;
    if (dxball_linux_config.no_audio) {
        return (DxBallInt)0x88780078UL; /* DSERR_NODRIVER */
    }
    if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
            return (DxBallInt)0x88780078UL;
        }
    }

    d = (LinuxSoundDevice *)calloc(1, sizeof(*d));
    if (d == NULL) return -1;
    d->base.vtable = &sound_device_vtable;
    d->ref_count = 1;

    memset(&want, 0, sizeof(want));
    want.freq = MIX_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    want.callback = audio_mix_callback;
    want.userdata = d;

    d->audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (d->audio_dev == 0) {
        free(d);
        return (DxBallInt)0x88780078UL;
    }
    SDL_PauseAudioDevice(d->audio_dev, 0);
    *out_dev = &d->base;
    return 0;
}

/* =========================================================================
 * MDS / MIDI Stream Backend (optional dlopen FluidSynth)
 * ========================================================================= */

typedef void FluidSettings;
typedef void FluidSynth;
typedef void FluidAudioDriver;

typedef struct FluidApi {
    void *lib;
    FluidSettings *(*new_settings)(void);
    void (*delete_settings)(FluidSettings *);
    int (*settings_setstr)(FluidSettings *, const char *, const char *);
    int (*settings_setnum)(FluidSettings *, const char *, double);
    FluidSynth *(*new_synth)(FluidSettings *);
    void (*delete_synth)(FluidSynth *);
    int (*sfload)(FluidSynth *, const char *, int);
    FluidAudioDriver *(*new_audio_driver)(FluidSettings *, FluidSynth *);
    void (*delete_audio_driver)(FluidAudioDriver *);
    int (*noteon)(FluidSynth *, int, int, int);
    int (*noteoff)(FluidSynth *, int, int);
    int (*cc)(FluidSynth *, int, int, int);
    int (*program_change)(FluidSynth *, int, int);
    int (*pitch_bend)(FluidSynth *, int, int);
    int (*all_notes_off)(FluidSynth *, int);
    int (*all_sounds_off)(FluidSynth *, int);
} FluidApi;

static FluidApi fluid;
static int fluid_probed = 0;
static int fluid_available = 0;

static const char *default_soundfonts[] = {
    "/usr/share/soundfonts/FluidR3_GM.sf2",
    "/usr/share/soundfonts/default.sf2",
    "/usr/share/soundfonts/freepats-general-midi.sf2",
    "/usr/share/sounds/sf2/FluidR3_GM.sf2",
    "/usr/share/sounds/sf2/default-GM.sf2",
    "/usr/share/sounds/sf2/TimGM6mb.sf2",
    "/usr/share/sounds/sf3/default-GM.sf3",
    NULL
};

static int find_soundfont(char *out, size_t out_size)
{
    int i;
    const char *env_sf = getenv("DXBALL_SOUNDFONT");
    if (dxball_linux_config.soundfont_path[0] != '\0' &&
        access(dxball_linux_config.soundfont_path, R_OK) == 0) {
        snprintf(out, out_size, "%s", dxball_linux_config.soundfont_path);
        return 1;
    }
    if (env_sf != NULL && env_sf[0] != '\0' && access(env_sf, R_OK) == 0) {
        snprintf(out, out_size, "%s", env_sf);
        return 1;
    }
    if (dxball_linux_config.data_dir[0] != '\0') {
        char candidate[1200];
        snprintf(candidate, sizeof(candidate), "%s/soundfont.sf2", dxball_linux_config.data_dir);
        if (access(candidate, R_OK) == 0) {
            snprintf(out, out_size, "%s", candidate);
            return 1;
        }
    }
    for (i = 0; default_soundfonts[i] != NULL; ++i) {
        if (access(default_soundfonts[i], R_OK) == 0) {
            snprintf(out, out_size, "%s", default_soundfonts[i]);
            return 1;
        }
    }
    return 0;
}

static void probe_fluidsynth(void)
{
    char sf_path[1024];
    if (fluid_probed) return;
    fluid_probed = 1;
    if (dxball_linux_config.no_music || dxball_linux_config.no_audio) return;
    if (!find_soundfont(sf_path, sizeof(sf_path))) return;

    fluid.lib = dlopen("libfluidsynth.so.3", RTLD_LAZY | RTLD_LOCAL);
    if (fluid.lib == NULL) fluid.lib = dlopen("libfluidsynth.so", RTLD_LAZY | RTLD_LOCAL);
    if (fluid.lib == NULL) return;

#define LOAD_SYM(field, sym) \
    *(void **)(&fluid.field) = dlsym(fluid.lib, sym); \
    if (fluid.field == NULL) { dlclose(fluid.lib); fluid.lib = NULL; return; }

    LOAD_SYM(new_settings, "new_fluid_settings");
    LOAD_SYM(delete_settings, "delete_fluid_settings");
    LOAD_SYM(settings_setstr, "fluid_settings_setstr");
    LOAD_SYM(settings_setnum, "fluid_settings_setnum");
    LOAD_SYM(new_synth, "new_fluid_synth");
    LOAD_SYM(delete_synth, "delete_fluid_synth");
    LOAD_SYM(sfload, "fluid_synth_sfload");
    LOAD_SYM(new_audio_driver, "new_fluid_audio_driver");
    LOAD_SYM(delete_audio_driver, "delete_fluid_audio_driver");
    LOAD_SYM(noteon, "fluid_synth_noteon");
    LOAD_SYM(noteoff, "fluid_synth_noteoff");
    LOAD_SYM(cc, "fluid_synth_cc");
    LOAD_SYM(program_change, "fluid_synth_program_change");
    LOAD_SYM(pitch_bend, "fluid_synth_pitch_bend");
    LOAD_SYM(all_notes_off, "fluid_synth_all_notes_off");
    LOAD_SYM(all_sounds_off, "fluid_synth_all_sounds_off");
#undef LOAD_SYM

    fluid_available = 1;
}

#define MAX_MIDI_QUEUE 16

typedef struct LinuxMidiStream {
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_t thread;
    int thread_running;
    int stop_requested;
    int paused;
    int reset_requested;
    uint32_t time_div;      /* ticks per quarter note */
    uint32_t tempo_us;      /* microseconds per quarter note */
    DxBallMidiCallback callback;
    size_t instance;
    DxBallMidiHeader *queue[MAX_MIDI_QUEUE];
    int q_head;
    int q_tail;
    int q_count;
    FluidSettings *fs_settings;
    FluidSynth *fs_synth;
    FluidAudioDriver *fs_driver;
} LinuxMidiStream;

static void dispatch_short_midi(LinuxMidiStream *s, uint32_t msg)
{
    uint8_t status = (uint8_t)(msg & 0xFF);
    uint8_t data1 = (uint8_t)((msg >> 8) & 0x7F);
    uint8_t data2 = (uint8_t)((msg >> 16) & 0x7F);
    int ch = status & 0x0F;
    if (s->fs_synth == NULL) return;

    switch (status & 0xF0) {
    case 0x80:
        fluid.noteoff(s->fs_synth, ch, data1);
        break;
    case 0x90:
        if (data2 == 0) fluid.noteoff(s->fs_synth, ch, data1);
        else fluid.noteon(s->fs_synth, ch, data1, data2);
        break;
    case 0xB0:
        fluid.cc(s->fs_synth, ch, data1, data2);
        break;
    case 0xC0:
        fluid.program_change(s->fs_synth, ch, data1);
        break;
    case 0xE0:
        fluid.pitch_bend(s->fs_synth, ch, ((int)data2 << 7) | (int)data1);
        break;
    default:
        break;
    }
}

static void silence_midi(LinuxMidiStream *s)
{
    int ch;
    if (s->fs_synth == NULL) return;
    for (ch = 0; ch < 16; ++ch) {
        fluid.all_notes_off(s->fs_synth, ch);
        fluid.all_sounds_off(s->fs_synth, ch);
    }
}

static void *midi_thread_main(void *arg)
{
    LinuxMidiStream *s = (LinuxMidiStream *)arg;
    for (;;) {
        DxBallMidiHeader *hdr = NULL;
        uint32_t offset = 0;

        pthread_mutex_lock(&s->lock);
        while (!s->stop_requested && (s->paused || s->q_count == 0)) {
            if (s->reset_requested) {
                s->reset_requested = 0;
                silence_midi(s);
                while (s->q_count > 0) {
                    DxBallMidiHeader *rh = s->queue[s->q_head];
                    s->q_head = (s->q_head + 1) % MAX_MIDI_QUEUE;
                    s->q_count--;
                    rh->flags |= 1; /* MHDR_DONE */
                    pthread_mutex_unlock(&s->lock);
                    if (s->callback != NULL) {
                        s->callback((DxBallMidiHandle)(uintptr_t)s, 0x3C9 /* MOM_DONE */, s->instance, rh, 0);
                    }
                    pthread_mutex_lock(&s->lock);
                }
            }
            pthread_cond_wait(&s->cond, &s->lock);
        }
        if (s->stop_requested) {
            pthread_mutex_unlock(&s->lock);
            break;
        }
        hdr = s->queue[s->q_head];
        s->q_head = (s->q_head + 1) % MAX_MIDI_QUEUE;
        s->q_count--;
        pthread_mutex_unlock(&s->lock);

        while (hdr != NULL && offset + 12 <= hdr->bytes_recorded) {
            uint32_t delta, event_word, event_type, step_bytes;
            uint64_t wait_us = 0;

            pthread_mutex_lock(&s->lock);
            while (!s->stop_requested && !s->reset_requested && s->paused) {
                silence_midi(s);
                pthread_cond_wait(&s->cond, &s->lock);
            }
            if (s->stop_requested || s->reset_requested) {
                pthread_mutex_unlock(&s->lock);
                break;
            }
            pthread_mutex_unlock(&s->lock);

            delta = read_le32(hdr->data + offset);
            event_word = read_le32(hdr->data + offset + 8);
            event_type = (event_word >> 24) & 0xFF;

            if (delta > 0 && s->time_div > 0) {
                wait_us = ((uint64_t)delta * (uint64_t)s->tempo_us) / (uint64_t)s->time_div;
                while (wait_us > 0) {
                    struct timespec ts;
                    uint64_t slice = wait_us > 10000 ? 10000 : wait_us;
                    ts.tv_sec = (time_t)(slice / 1000000ULL);
                    ts.tv_nsec = (long)((slice % 1000000ULL) * 1000ULL);
                    nanosleep(&ts, NULL);
                    wait_us -= slice;
                    pthread_mutex_lock(&s->lock);
                    if (s->stop_requested || s->reset_requested || s->paused) {
                        int abort_hdr = s->stop_requested || s->reset_requested;
                        pthread_mutex_unlock(&s->lock);
                        if (abort_hdr) goto finish_hdr;
                        break;
                    }
                    pthread_mutex_unlock(&s->lock);
                }
            }

            if ((event_type & 0x80) != 0) {
                /* Long event (MEVT_LONGMSG) */
                uint32_t data_len = event_word & 0x00FFFFFFUL;
                step_bytes = 12 + ((data_len + 3) & ~3U);
            } else {
                step_bytes = 12;
                if (event_type == 0x00) {
                    dispatch_short_midi(s, event_word & 0x00FFFFFFUL);
                } else if (event_type == 0x01) {
                    uint32_t new_tempo = event_word & 0x00FFFFFFUL;
                    if (new_tempo > 0) s->tempo_us = new_tempo;
                }
            }
            offset += step_bytes;
        }

finish_hdr:
        hdr->flags |= 1; /* MHDR_DONE */
        if (s->callback != NULL) {
            s->callback((DxBallMidiHandle)(uintptr_t)s, 0x3C9 /* MOM_DONE */, s->instance, hdr, 0);
        }
    }
    silence_midi(s);
    return NULL;
}

static DxBallMidiHandle DXBALL_DDCALL linux_midi_create_mapping(DxBallMidiHandle file,
    void *security, DxBallUInt protect, DxBallUInt high, DxBallUInt low, const char *name)
{
    int fd;
    int dup_fd;
    (void)security;
    (void)protect;
    (void)high;
    (void)low;
    (void)name;
    fd = dxball_linux_get_fd((DxBallHandle)file);
    if (fd < 0) return 0;
    dup_fd = dup(fd);
    if (dup_fd < 0) return 0;
    /* Wrap in same handle shape via malloc matching linux_sdl2_files.c */
    {
        struct { int fd; int is_file; } *h = malloc(sizeof(*h));
        if (h == NULL) {
            close(dup_fd);
            return 0;
        }
        h->fd = dup_fd;
        h->is_file = 1;
        return (DxBallMidiHandle)(uintptr_t)h;
    }
}

typedef struct MapEntry {
    void *ptr;
    size_t len;
    struct MapEntry *next;
} MapEntry;
static MapEntry *map_list = NULL;
static pthread_mutex_t map_mutex = PTHREAD_MUTEX_INITIALIZER;

static void *DXBALL_DDCALL linux_midi_map_view(DxBallMidiHandle mapping,
    DxBallUInt access_flags, DxBallUInt high, DxBallUInt low, size_t bytes)
{
    int fd = dxball_linux_get_fd((DxBallHandle)mapping);
    struct stat st;
    void *ptr;
    MapEntry *entry;
    (void)access_flags;
    (void)high;
    (void)low;
    if (fd < 0) return NULL;
    if (bytes == 0) {
        if (fstat(fd, &st) != 0 || st.st_size <= 0) return NULL;
        bytes = (size_t)st.st_size;
    }
    ptr = mmap(NULL, bytes, PROT_READ, MAP_PRIVATE, fd, 0);
    if (ptr == MAP_FAILED) return NULL;
    entry = (MapEntry *)malloc(sizeof(*entry));
    if (entry != NULL) {
        entry->ptr = ptr;
        entry->len = bytes;
        pthread_mutex_lock(&map_mutex);
        entry->next = map_list;
        map_list = entry;
        pthread_mutex_unlock(&map_mutex);
    }
    return ptr;
}

static DxBallInt DXBALL_DDCALL linux_midi_unmap_view(const void *memory)
{
    MapEntry **pp;
    pthread_mutex_lock(&map_mutex);
    for (pp = &map_list; *pp != NULL; pp = &(*pp)->next) {
        if ((*pp)->ptr == memory) {
            MapEntry *e = *pp;
            *pp = e->next;
            pthread_mutex_unlock(&map_mutex);
            munmap(e->ptr, e->len);
            free(e);
            return 1;
        }
    }
    pthread_mutex_unlock(&map_mutex);
    return 0;
}

static DxBallMidiHandle DXBALL_DDCALL linux_global_alloc(DxBallUInt flags, size_t bytes)
{
    void *p;
    if (bytes == 0) bytes = 1;
    p = (flags & 0x40) ? calloc(1, bytes) : malloc(bytes);
    return (DxBallMidiHandle)(uintptr_t)p;
}

static void *DXBALL_DDCALL linux_global_lock(DxBallMidiHandle handle)
{
    return (void *)(uintptr_t)handle;
}

static DxBallMidiHandle DXBALL_DDCALL linux_global_handle(const void *memory)
{
    return (DxBallMidiHandle)(uintptr_t)memory;
}

static DxBallInt DXBALL_DDCALL linux_global_unlock(DxBallMidiHandle handle)
{
    (void)handle;
    return 1;
}

static DxBallMidiHandle DXBALL_DDCALL linux_global_free(DxBallMidiHandle handle)
{
    free((void *)(uintptr_t)handle);
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_open(DxBallMidiHandle *out_stream,
    DxBallUInt *device, DxBallUInt count, DxBallMidiCallback callback,
    size_t instance, DxBallUInt flags)
{
    LinuxMidiStream *s;
    char sf_path[1024];
    (void)device;
    (void)count;
    (void)flags;

    if (out_stream == NULL) return 1;
    if (dxball_linux_config.no_music || dxball_linux_config.no_audio) {
        return 1;
    }
    probe_fluidsynth();
    if (!fluid_available) {
        return 1;
    }

    s = (LinuxMidiStream *)calloc(1, sizeof(*s));
    if (s == NULL) return 1;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    s->time_div = 96;
    s->tempo_us = 500000; /* 120 BPM default */
    s->paused = 1;
    s->callback = callback;
    s->instance = instance;

    if (find_soundfont(sf_path, sizeof(sf_path))) {
        s->fs_settings = fluid.new_settings();
        if (s->fs_settings != NULL) {
            fluid.settings_setnum(s->fs_settings, "synth.gain", 0.5);
            s->fs_synth = fluid.new_synth(s->fs_settings);
            if (s->fs_synth != NULL && fluid.sfload(s->fs_synth, sf_path, 1) >= 0) {
                s->fs_driver = fluid.new_audio_driver(s->fs_settings, s->fs_synth);
            }
        }
    }

    s->thread_running = 1;
    if (pthread_create(&s->thread, NULL, midi_thread_main, s) != 0) {
        s->thread_running = 0;
        if (s->fs_driver != NULL) fluid.delete_audio_driver(s->fs_driver);
        if (s->fs_synth != NULL) fluid.delete_synth(s->fs_synth);
        if (s->fs_settings != NULL) fluid.delete_settings(s->fs_settings);
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        free(s);
        return 1;
    }

    *out_stream = (DxBallMidiHandle)(uintptr_t)s;
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_property(DxBallMidiHandle stream,
    DxBallMidiProperty *prop, DxBallUInt flags)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    (void)flags;
    if (s == NULL || prop == NULL) return 1;
    if (flags & 0x00000001UL) { /* MIDIPROP_SET */
        if (flags & 0x80000000UL) { /* MIDIPROP_TIMEDIV */
            if (prop->value > 0) s->time_div = prop->value;
        }
        if (flags & 0x40000000UL) { /* MIDIPROP_TEMPO */
            if (prop->value > 0) s->tempo_us = prop->value;
        }
    } else if (flags & 0x00000002UL) { /* MIDIPROP_GET */
        if (flags & 0x80000000UL) prop->value = s->time_div;
        if (flags & 0x40000000UL) prop->value = s->tempo_us;
    }
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_prepare_header(DxBallMidiHandle stream,
    DxBallMidiHeader *hdr, DxBallUInt size)
{
    (void)stream;
    (void)size;
    if (hdr != NULL) hdr->flags |= 2; /* MHDR_PREPARED */
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_out(DxBallMidiHandle stream,
    DxBallMidiHeader *hdr, DxBallUInt size)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    (void)size;
    if (s == NULL || hdr == NULL) return 1;
    pthread_mutex_lock(&s->lock);
    if (s->q_count >= MAX_MIDI_QUEUE) {
        pthread_mutex_unlock(&s->lock);
        return 1;
    }
    hdr->flags &= ~1U; /* clear MHDR_DONE */
    s->queue[s->q_tail] = hdr;
    s->q_tail = (s->q_tail + 1) % MAX_MIDI_QUEUE;
    s->q_count++;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_restart(DxBallMidiHandle stream)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    if (s == NULL) return 1;
    pthread_mutex_lock(&s->lock);
    s->paused = 0;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_pause(DxBallMidiHandle stream)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    if (s == NULL) return 1;
    pthread_mutex_lock(&s->lock);
    s->paused = 1;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_out_reset(DxBallMidiHandle stream)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    if (s == NULL) return 1;
    pthread_mutex_lock(&s->lock);
    s->reset_requested = 1;
    s->paused = 1;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_unprepare_header(DxBallMidiHandle stream,
    DxBallMidiHeader *hdr, DxBallUInt size)
{
    (void)stream;
    (void)size;
    if (hdr != NULL) hdr->flags &= ~2U;
    return 0;
}

static DxBallUInt DXBALL_DDCALL linux_midi_stream_close(DxBallMidiHandle stream)
{
    LinuxMidiStream *s = (LinuxMidiStream *)(uintptr_t)stream;
    if (s == NULL) return 0;
    pthread_mutex_lock(&s->lock);
    s->stop_requested = 1;
    s->reset_requested = 1;
    pthread_cond_signal(&s->cond);
    pthread_mutex_unlock(&s->lock);
    if (s->thread_running) {
        pthread_join(s->thread, NULL);
        s->thread_running = 0;
    }
    if (s->fs_driver != NULL) fluid.delete_audio_driver(s->fs_driver);
    if (s->fs_synth != NULL) fluid.delete_synth(s->fs_synth);
    if (s->fs_settings != NULL) fluid.delete_settings(s->fs_settings);
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    free(s);
    return 0;
}

void dxball_linux_bind_audio(void)
{
    dxball_sound_api.create_device = linux_direct_sound_create;
    dxball_midi_create_mapping = linux_midi_create_mapping;
    dxball_midi_map_view = linux_midi_map_view;
    dxball_midi_unmap_view = linux_midi_unmap_view;
    dxball_midi_global_alloc = linux_global_alloc;
    dxball_midi_global_lock = linux_global_lock;
    dxball_midi_global_handle = linux_global_handle;
    dxball_midi_global_unlock = linux_global_unlock;
    dxball_midi_global_free = linux_global_free;
    dxball_midi_stream_open = linux_midi_stream_open;
    dxball_midi_stream_property = linux_midi_stream_property;
    dxball_midi_prepare_header = linux_midi_prepare_header;
    dxball_midi_stream_out = linux_midi_stream_out;
    dxball_midi_stream_restart = linux_midi_stream_restart;
    dxball_midi_stream_pause = linux_midi_stream_pause;
    dxball_midi_out_reset = linux_midi_out_reset;
    dxball_midi_unprepare_header = linux_midi_unprepare_header;
    dxball_midi_stream_close = linux_midi_stream_close;
}

void dxball_linux_audio_shutdown(void)
{
    if (fluid.lib != NULL) {
        dlclose(fluid.lib);
        fluid.lib = NULL;
    }
    fluid_available = 0;
    fluid_probed = 0;
}
