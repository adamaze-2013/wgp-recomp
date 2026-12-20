#include "cpu.h"
#include "profile.h"
#include "render.h"
#include "rom.h"
#include "sound.h"
#include "video.h"

#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint32_t framebuffer[WGP_SCREEN_W * WGP_SCREEN_H];

/* The extracted ROMs live in <project>/build/rom. If they are not reachable from
   the current folder, assume the exe is in <project>/build/cmake and move there. */
static void find_project_root(void)
{
    FILE *f = fopen("build/rom/main.bin", "rb");
    if (f) {
        fclose(f);
        return;
    }
    char *base = SDL_GetBasePath();
    if (!base)
        return;
    char path[1024];
    snprintf(path, sizeof path, "%s../..", base);
    SDL_free(base);
    if (chdir(path) != 0)
        fprintf(stderr, "cannot change to %s\n", path);
}

static int recomp_mode_requested;

static int load_program(void)
{
    static rom_image main_rom, main_data, sub_rom, z80_rom, adpcm_a, adpcm_b;
    if (rom_load(&main_rom, "build/rom/main.bin") != 0 || rom_load(&main_data, "build/rom/main_data.bin") != 0
        || rom_load(&sub_rom, "build/rom/sub.bin") != 0 || rom_load(&z80_rom, "build/rom/z80.bin") != 0
        || rom_load(&adpcm_a, "build/rom/adpcm_a.bin") != 0 || rom_load(&adpcm_b, "build/rom/adpcm_b.bin") != 0)
        return -1;
    if (sound_init(&z80_rom, &adpcm_a, &adpcm_b) != 0)
        return -1;
    if (cpu_init(&main_rom, &main_data, &sub_rom) != 0)
        return -1;
    if (cpu_set_recomp(recomp_mode_requested) != 0) {
        fprintf(stderr, "no recompiled code in this build (run tools/codegen.py and re-run cmake)\n");
        return -1;
    }
    return 0;
}

/* Audio goes to SDL's queue; the window loop waits for the queue to drain to a
   few frames' worth, which paces the game at 60 Hz regardless of the display. */
#define AUDIO_TARGET_FRAMES 3

static SDL_AudioDeviceID open_audio(void)
{
    if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
        return 0;
    SDL_AudioSpec want = { 0 };
    want.freq = (int)sound_sample_rate();
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    SDL_AudioDeviceID dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (dev)
        SDL_PauseAudioDevice(dev, 0);
    else
        fprintf(stderr, "no audio: %s\n", SDL_GetError());
    return dev;
}

static void queue_audio(SDL_AudioDeviceID dev)
{
    static int16_t buf[4096 * 2];
    int n;
    while ((n = sound_take_samples(buf, 4096)) > 0)
        if (dev)
            SDL_QueueAudio(dev, buf, (Uint32)(n * 2 * sizeof buf[0]));
    if (!dev)
        return;
    Uint32 frame_bytes = sound_sample_rate() / 60 * 2 * sizeof buf[0];
    while (SDL_GetQueuedAudioSize(dev) > AUDIO_TARGET_FRAMES * frame_bytes)
        SDL_Delay(1);
}

enum { CTL_COIN, CTL_START, CTL_SERVICE, CTL_SHIFT_UP, CTL_SHIFT_DOWN,
       CTL_ACCEL, CTL_BRAKE, CTL_LEFT, CTL_RIGHT, CTL_COUNT };
static const char *control_names[CTL_COUNT] = { "coin", "start", "service", "up", "down",
                                                "accel", "brake", "left", "right" };

/* Cabinet controls to hardware inputs. Digital inputs are active low. */
static void apply_controls(const int *c)
{
    uint8_t in0 = 0xFF, in2 = 0xFF;
    if (c[CTL_START])
        in0 &= (uint8_t)~0x08;
    if (c[CTL_SHIFT_UP])
        in0 &= (uint8_t)~0x02;
    if (c[CTL_SHIFT_DOWN])
        in0 &= (uint8_t)~0x04;
    if (c[CTL_SERVICE])
        in2 &= (uint8_t)~0x02;
    if (c[CTL_COIN])
        in2 &= (uint8_t)~0x04;
    cpu_set_input(2, in0);
    cpu_set_input(7, in2);

    /* Steering centre 0x40, full left 0x80, full right 0x00. */
    cpu_set_adc(1, c[CTL_LEFT] ? 0x80 : c[CTL_RIGHT] ? 0x00 : 0x40);
    cpu_set_adc(0, c[CTL_ACCEL] ? 0xFF : 0x00);
    cpu_set_adc(4, c[CTL_BRAKE] ? 0xCF : 0xFF);
}

static void read_controls(void)
{
    const Uint8 *k = SDL_GetKeyboardState(NULL);
    int c[CTL_COUNT] = { 0 };
    c[CTL_COIN] = k[SDL_SCANCODE_5];
    c[CTL_START] = k[SDL_SCANCODE_1];
    c[CTL_SERVICE] = k[SDL_SCANCODE_9];
    c[CTL_SHIFT_UP] = k[SDL_SCANCODE_A];
    c[CTL_SHIFT_DOWN] = k[SDL_SCANCODE_Z];
    c[CTL_ACCEL] = k[SDL_SCANCODE_UP] || k[SDL_SCANCODE_LCTRL];
    c[CTL_BRAKE] = k[SDL_SCANCODE_DOWN] || k[SDL_SCANCODE_LALT];
    c[CTL_LEFT] = k[SDL_SCANCODE_LEFT];
    c[CTL_RIGHT] = k[SDL_SCANCODE_RIGHT];
    apply_controls(c);
}

/* Scripted input for headless runs: "name@frame:length,..." holds a control from
   that frame for that many frames, e.g. "coin@2500:10,start@2700:10". */
typedef struct {
    int control;
    long start, length;
} input_event;

static input_event script[64];
static int script_len;

static int parse_script(const char *spec)
{
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
        char name[32];
        long start, length;
        if (sscanf(tok, "%31[a-z]@%ld:%ld", name, &start, &length) != 3 || script_len == 64)
            return -1;
        int ctl = -1;
        for (int i = 0; i < CTL_COUNT; i++)
            if (strcmp(name, control_names[i]) == 0)
                ctl = i;
        if (ctl < 0)
            return -1;
        script[script_len++] = (input_event){ ctl, start, length };
    }
    return 0;
}

static void script_controls(long frame)
{
    int c[CTL_COUNT] = { 0 };
    for (int i = 0; i < script_len; i++)
        if (frame >= script[i].start && frame < script[i].start + script[i].length)
            c[script[i].control] = 1;
    apply_controls(c);
}

/* Run the original program under the interpreter and record which code executes. */
static int hash_frames;

static int run_interpreter(long frames, long log_pc, long watch, int read_stats, long dsw_a, long dsw_b)
{
    if (load_program() != 0)
        return 1;
    if (log_pc >= 0)
        cpu_set_log_pc((unsigned int)log_pc);
    if (watch >= 0)
        cpu_set_watch((unsigned int)watch);
    cpu_set_dsw((unsigned int)dsw_a, (unsigned int)dsw_b);
    if (read_stats)
        cpu_enable_read_stats();
    for (long f = 0; f < frames; f++) {
        script_controls(f);
        cpu_run_frame();
        if (hash_frames)
            printf("frame %ld ram %08X\n", f, cpu_ram_hash());
    }
    printf("ran %ld frames\n", frames);
    cpu_print_verify_summary();
    cpu_print_state();
    /* Main CPU video RAM (TC0100SCN tilemaps) for offline inspection. */
    cpu_dump(CPU_MAIN, 0x300000, 0x10000, "build/coverage/main_scn.bin");
    cpu_dump(CPU_MAIN, 0, 0x1000000, "build/coverage/main_space.bin");
    if (read_stats)
        cpu_print_read_stats(15);
    return cpu_write_coverage("build/coverage") == 0 ? 0 : 1;
}

/* Collects a headless run's audio for --wav. */
static int16_t *wav_samples;
static size_t wav_count, wav_capacity;

static void collect_audio(void)
{
    int16_t buf[4096 * 2];
    int n;
    while ((n = sound_take_samples(buf, 4096)) > 0) {
        if (wav_count + (size_t)n > wav_capacity) {
            size_t cap = wav_capacity ? wav_capacity * 2 : 1 << 20;
            while (cap < wav_count + (size_t)n)
                cap *= 2;
            int16_t *grown = realloc(wav_samples, cap * 2 * sizeof *grown);
            if (!grown)
                return;
            wav_samples = grown;
            wav_capacity = cap;
        }
        memcpy(wav_samples + wav_count * 2, buf, (size_t)n * 2 * sizeof buf[0]);
        wav_count += (size_t)n;
    }
}

static void put_le(FILE *f, uint32_t v, int bytes)
{
    for (int i = 0; i < bytes; i++)
        fputc((int)(v >> (8 * i)) & 0xFF, f);
}

static int write_wav(const char *path)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    uint32_t rate = sound_sample_rate(), data_bytes = (uint32_t)(wav_count * 4);
    fwrite("RIFF", 1, 4, f);
    put_le(f, 36 + data_bytes, 4);
    fwrite("WAVEfmt ", 1, 8, f);
    put_le(f, 16, 4);
    put_le(f, 1, 2); /* PCM */
    put_le(f, 2, 2); /* stereo */
    put_le(f, rate, 4);
    put_le(f, rate * 4, 4);
    put_le(f, 4, 2);
    put_le(f, 16, 2);
    fwrite("data", 1, 4, f);
    put_le(f, data_bytes, 4);
    for (size_t i = 0; i < wav_count * 2; i++)
        put_le(f, (uint16_t)wav_samples[i], 2);
    fclose(f);
    printf("%zu samples written to %s\n", wav_count, path);
    return 0;
}

/* Run headless with scripted input and write each listed frame (comma-separated,
   ascending) as raw XRGB8888 to <prefix><frame>.raw. */
static int run_screenshots(const char *frames, const char *prefix, const char *wav_path)
{
    if (load_program() != 0 || render_init() != 0)
        return 1;
    uint64_t t0 = prof_now();
    long frame = 0;
    for (const char *p = frames; *p;) {
        char *end;
        long target = strtol(p, &end, 10);
        if (end == p)
            return 1;
        for (; frame < target; frame++) {
            script_controls(frame);
            cpu_run_frame();
            if (wav_path)
                collect_audio();
        }
        prof_begin(PROF_RENDER);
        render_frame(cpu_main_space(), cpu_rotate_regs(), framebuffer);
        prof_end(PROF_RENDER);
        char path[512];
        snprintf(path, sizeof path, "%s%ld.raw", prefix, target);
        FILE *out = fopen(path, "wb");
        if (!out)
            return 1;
        fwrite(framebuffer, sizeof framebuffer[0], WGP_SCREEN_W * WGP_SCREEN_H, out);
        fclose(out);
        printf("frame %ld written to %s\n", target, path);
        p = *end == ',' ? end + 1 : end;
    }
    if (prof_enabled)
        prof_report(frame, prof_now() - t0);
    cpu_print_verify_summary();
    return wav_path ? write_wav(wav_path) : 0;
}

int main(int argc, char **argv)
{
    /* --frames N quits after N frames (used for automated test runs).
       --shot F1,F2,... PREFIX runs headless and writes each frame as raw XRGB8888
         to PREFIX<frame>.raw.
       --wav FILE (with --shot) records the run's audio as a WAV file.
       --input SPEC (with --shot) scripts controls, e.g. "coin@2500:10,start@2700:10";
         names: coin start service up down accel brake left right.
       --interp N runs N frames of the original code headless and writes coverage.
       --log-pc ADDR (hex, with --interp) prints registers when ADDR executes.
       --read-stats (with --interp) lists the most-read addresses outside ROM/work RAM.
       --watch ADDR (hex, with --interp) logs reads and writes of the word at ADDR.
       --dsw A B (hex, with --interp) sets DIP switch banks A and B (active low).
       --hash-frames (with --interp) prints a RAM hash after every frame.
       --profile (with --shot) prints where the time went, per component.
       --recomp runs the recompiled code; --verify also checks every recompiled
         instruction against the Musashi interpreter. */
    long max_frames = -1, interp_frames = -1, log_pc = -1, watch = -1, dsw_a = 0xFF, dsw_b = 0xFF;
    const char *shot_frames = NULL, *shot_prefix = NULL, *wav_path = NULL;
    int read_stats = 0, recomp = RECOMP_OFF;
    find_project_root();
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc)
            max_frames = strtol(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--shot") == 0 && i + 2 < argc) {
            shot_frames = argv[++i];
            shot_prefix = argv[++i];
        } else if (strcmp(argv[i], "--wav") == 0 && i + 1 < argc) {
            wav_path = argv[++i];
        } else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            if (parse_script(argv[++i]) != 0) {
                fprintf(stderr, "bad --input spec\n");
                return 1;
            }
        } else if (strcmp(argv[i], "--interp") == 0 && i + 1 < argc)
            interp_frames = strtol(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--log-pc") == 0 && i + 1 < argc)
            log_pc = strtol(argv[++i], NULL, 16);
        else if (strcmp(argv[i], "--watch") == 0 && i + 1 < argc)
            watch = strtol(argv[++i], NULL, 16);
        else if (strcmp(argv[i], "--dsw") == 0 && i + 2 < argc) {
            dsw_a = strtol(argv[++i], NULL, 16);
            dsw_b = strtol(argv[++i], NULL, 16);
        } else if (strcmp(argv[i], "--read-stats") == 0) {
            read_stats = 1;
        } else if (strcmp(argv[i], "--profile") == 0) {
            prof_enabled = 1;
        } else if (strcmp(argv[i], "--hash-frames") == 0) {
            hash_frames = 1;
        } else if (strcmp(argv[i], "--recomp") == 0) {
            recomp = RECOMP_ON;
        } else if (strcmp(argv[i], "--verify") == 0) {
            recomp = RECOMP_VERIFY;
        }
    }
    recomp_mode_requested = recomp;
    if (interp_frames >= 0)
        return run_interpreter(interp_frames, log_pc, watch, read_stats, dsw_a, dsw_b);
    if (shot_frames)
        return run_screenshots(shot_frames, shot_prefix, wav_path);

    if (load_program() != 0 || render_init() != 0)
        return 1;
    if (video_init(3) != 0)
        return 1;
    SDL_AudioDeviceID audio = open_audio();
    for (long frame = 0; max_frames < 0 || frame < max_frames; frame++) {
        read_controls();
        cpu_run_frame();
        render_frame(cpu_main_space(), cpu_rotate_regs(), framebuffer);
        queue_audio(audio);
        if (!video_present(framebuffer))
            break;
    }
    if (audio)
        SDL_CloseAudioDevice(audio);
    video_shutdown();
    render_shutdown();
    sound_shutdown();
    return 0;
}
