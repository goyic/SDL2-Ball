#ifndef DXBALL_LINUX_SDL2_INTERNAL_H
#define DXBALL_LINUX_SDL2_INTERNAL_H

#include "platform.h"
#include "sound.h"
#include "midi.h"
#include <stddef.h>

typedef struct DxBallLinuxConfig {
    char data_dir[1024];
    char save_dir[1024];
    char soundfont_path[1024];
    int start_fullscreen;
    int scale;
    int no_audio;
    int no_music;
    int allow_multiple;
    int headless;
    int smoke_frames;
} DxBallLinuxConfig;

extern DxBallLinuxConfig dxball_linux_config;

/* File, heap, and single-instance helpers (linux_sdl2_files.c) */
void dxball_linux_files_init(const char *data_dir, const char *save_dir);
void dxball_linux_bind_files_and_memory(void);
int dxball_linux_resolve_read_path(const char *input, char *out, size_t out_size);
int dxball_linux_resolve_write_path(const char *input, char *out, size_t out_size);
int dxball_linux_dir_has_asset(const char *dir, const char *asset_name);

/* DirectSound + MDS MIDI audio backend (linux_sdl2_audio.c) */
void dxball_linux_bind_audio(void);
void dxball_linux_audio_shutdown(void);

/* DirectDraw + SDL2 window/input/clock backend (linux_sdl2_adapter.c) */
void dxball_linux_bind_platform(void);
void dxball_linux_platform_shutdown(void);
void dxball_linux_present_now(void);
int dxball_linux_is_dummy_video(void);

#endif
