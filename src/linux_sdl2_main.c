#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "linux_sdl2_internal.h"
#include <SDL2/SDL.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

DxBallLinuxConfig dxball_linux_config;

static const char *required_assets[] = {
    "INTRO.PCX",
    "MAINMENU.PCX",
    "MBBKGRND.PCX",
    "DEFAULT.BDS",
    "CANDY.SBK",
    "CHISEL2.SBK",
    "MBALL2.SBK",
    "MAINMENU.SBK",
    "SFONT.SBK",
    "SYSFONT.SBK",
    "THEFONT.SBK",
    NULL
};

static int dir_has_required_assets(const char *dir)
{
    int i;
    if (dir == NULL || dir[0] == '\0') return 0;
    for (i = 0; required_assets[i] != NULL; ++i) {
        if (!dxball_linux_dir_has_asset(dir, required_assets[i])) return 0;
    }
    return 1;
}

static void print_usage(const char *prog)
{
    printf(
        "DX-Ball v1.07 (Native Linux SDL2 Port)\n"
        "Usage: %s [options]\n\n"
        "Options:\n"
        "  --data-dir <path>      Directory containing original DX-Ball v1.07 assets\n"
        "  --save-dir <path>      Directory for score.dat and edited board banks\n"
        "  --soundfont <path>     Path to a GM SoundFont (.sf2/.sf3) for MDS music\n"
        "  --fullscreen           Start in borderless fullscreen mode\n"
        "  --windowed             Start in windowed mode (default)\n"
        "  --scale <1..4>         Window scale factor (default: 2 -> 1280x960)\n"
        "  --no-audio             Disable sound effects and music\n"
        "  --no-music             Disable MIDI/MDS music playback\n"
        "  --allow-multiple       Allow multiple running instances\n"
        "  --headless             Use dummy video/audio drivers (automated testing)\n"
        "  --smoke-frames <N>     Exit cleanly after presenting N frames\n"
        "  --version              Show version and exit\n"
        "  --help                 Show this help message and exit\n\n"
        "Asset search order:\n"
        "  1. --data-dir <path>\n"
        "  2. $DXBALL_DATA_DIR\n"
        "  3. Current working directory\n"
        "  4. Directory containing the .AppImage (and its assets/ subfolder)\n"
        "  5. Directory containing the executable (and its assets/ subfolder)\n"
        "  6. $XDG_DATA_HOME/dxball or ~/.local/share/dxball\n\n"
        "Controls:\n"
        "  Mouse                  Move paddle / navigate menus\n"
        "  Left / Right Click     Launch ball / fire laser / select\n"
        "  P                      Pause / resume\n"
        "  Esc                    Return to menu / quit\n"
        "  F11 or Alt+Enter       Toggle fullscreen\n"
        "  Ctrl+F1 (on menu)      Open board editor\n"
        "  F5 / F6 (in game)      Random music / stop music\n",
        prog ? prog : "dxball");
}

static int find_data_dir(char *out, size_t out_size)
{
    char buf[1024];
    char exe_buf[PATH_MAX];
    const char *env;
    ssize_t n;

    if (dxball_linux_config.data_dir[0] != '\0') {
        snprintf(out, out_size, "%s", dxball_linux_config.data_dir);
        return dir_has_required_assets(out);
    }

    env = getenv("DXBALL_DATA_DIR");
    if (env != NULL && env[0] != '\0' && dir_has_required_assets(env)) {
        snprintf(out, out_size, "%s", env);
        return 1;
    }

    if (getcwd(buf, sizeof(buf)) != NULL && dir_has_required_assets(buf)) {
        snprintf(out, out_size, "%s", buf);
        return 1;
    }

    env = getenv("APPIMAGE");
    if (env != NULL && env[0] != '\0') {
        char copy[PATH_MAX];
        char *dir;
        snprintf(copy, sizeof(copy), "%s", env);
        dir = dirname(copy);
        if (dir_has_required_assets(dir)) {
            snprintf(out, out_size, "%s", dir);
            return 1;
        }
        snprintf(buf, sizeof(buf), "%s/assets", dir);
        if (dir_has_required_assets(buf)) {
            snprintf(out, out_size, "%s", buf);
            return 1;
        }
    }

    n = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (n > 0) {
        char *dir;
        exe_buf[n] = '\0';
        dir = dirname(exe_buf);
        if (dir_has_required_assets(dir)) {
            snprintf(out, out_size, "%s", dir);
            return 1;
        }
        snprintf(buf, sizeof(buf), "%s/assets", dir);
        if (dir_has_required_assets(buf)) {
            snprintf(out, out_size, "%s", buf);
            return 1;
        }
    }

    env = getenv("XDG_DATA_HOME");
    if (env != NULL && env[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s/dxball", env);
        if (dir_has_required_assets(buf)) {
            snprintf(out, out_size, "%s", buf);
            return 1;
        }
    }

    env = getenv("HOME");
    if (env != NULL && env[0] != '\0') {
        snprintf(buf, sizeof(buf), "%s/.local/share/dxball", env);
        if (dir_has_required_assets(buf)) {
            snprintf(out, out_size, "%s", buf);
            return 1;
        }
    }

    return 0;
}

static void show_missing_assets_error(const char *explicit_dir)
{
    char msg[1536];
    if (explicit_dir != NULL && explicit_dir[0] != '\0') {
        snprintf(msg, sizeof(msg),
            "DX-Ball v1.07 game assets were not found in:\n  %s\n\n"
            "Copy the original English DX-Ball v1.07 files (PCX, SBK, BDS, WAV, MDS)\n"
            "into ~/.local/share/dxball/ or next to this AppImage, or pass --data-dir <path>.",
            explicit_dir);
    } else {
        snprintf(msg, sizeof(msg),
            "DX-Ball v1.07 game assets were not found.\n\n"
            "This native Linux port does not bundle the original proprietary game data.\n"
            "Place the original English DX-Ball v1.07 files (PCX, SBK, BDS, WAV, MDS) in:\n"
            "  - ~/.local/share/dxball/\n"
            "  - the same folder as this AppImage (or ./assets/)\n"
            "  - or pass --data-dir <path> / set DXBALL_DATA_DIR.");
    }
    fprintf(stderr, "DX-Ball Error:\n%s\n", msg);

    if (!dxball_linux_config.headless) {
        const char *vd = getenv("SDL_VIDEODRIVER");
        if (vd == NULL || strcmp(vd, "dummy") != 0) {
            if (SDL_Init(SDL_INIT_VIDEO) == 0) {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,
                    "DX-Ball — Missing Game Assets", msg, NULL);
                SDL_Quit();
            }
        }
    }
}

int main(int argc, char **argv)
{
    int i;
    char resolved_data_dir[1024];
    DxBallHandle exit_code;

    memset(&dxball_linux_config, 0, sizeof(dxball_linux_config));
    dxball_linux_config.scale = 2;

    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else if (strcmp(argv[i], "--version") == 0) {
            printf("dxball-linux 1.07.0 (native SDL2 port of DX-Ball v1.07 reconstruction)\n");
            return 0;
        } else if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            snprintf(dxball_linux_config.data_dir, sizeof(dxball_linux_config.data_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--save-dir") == 0 && i + 1 < argc) {
            snprintf(dxball_linux_config.save_dir, sizeof(dxball_linux_config.save_dir), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--soundfont") == 0 && i + 1 < argc) {
            snprintf(dxball_linux_config.soundfont_path, sizeof(dxball_linux_config.soundfont_path), "%s", argv[++i]);
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            dxball_linux_config.start_fullscreen = 1;
        } else if (strcmp(argv[i], "--windowed") == 0) {
            dxball_linux_config.start_fullscreen = 0;
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            dxball_linux_config.scale = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            dxball_linux_config.no_audio = 1;
        } else if (strcmp(argv[i], "--no-music") == 0) {
            dxball_linux_config.no_music = 1;
        } else if (strcmp(argv[i], "--allow-multiple") == 0) {
            dxball_linux_config.allow_multiple = 1;
        } else if (strcmp(argv[i], "--headless") == 0) {
            dxball_linux_config.headless = 1;
            setenv("SDL_VIDEODRIVER", "dummy", 1);
            setenv("SDL_AUDIODRIVER", "dummy", 1);
        } else if (strcmp(argv[i], "--smoke-frames") == 0 && i + 1 < argc) {
            dxball_linux_config.smoke_frames = atoi(argv[++i]);
        } else {
            fprintf(stderr, "Unknown option: %s (try --help)\n", argv[i]);
            return 1;
        }
    }

    if (!find_data_dir(resolved_data_dir, sizeof(resolved_data_dir))) {
        show_missing_assets_error(dxball_linux_config.data_dir);
        return 2;
    }

    snprintf(dxball_linux_config.data_dir, sizeof(dxball_linux_config.data_dir), "%s", resolved_data_dir);
    dxball_linux_files_init(dxball_linux_config.data_dir, dxball_linux_config.save_dir);
    dxball_linux_bind_files_and_memory();
    dxball_linux_bind_audio();
    dxball_linux_bind_platform();

    exit_code = dxball_win_main(0, 0, 0, 5);

    dxball_linux_audio_shutdown();
    dxball_linux_platform_shutdown();
    return (int)exit_code;
}
