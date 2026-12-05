#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include "music.h"
#include "render.h"

enum { CHANNEL = 0, BUFFERS = 4, FRAMES = 8192, RATE = 32000 };
static ndspWaveBuf waves[BUFFERS];
static unsigned next_buffer;
static int16_t (*pcm)[FRAMES][2];
static FILE *track;
static char track_name[16];
static float volume = 1.0f, master = 1.0f;
static bool attempted, active, repeat, eof;

static void apply_volume(void)
{
    if (pcm) {
        float mix[12] = {volume * master, volume * master};
        ndspChnSetMix(CHANNEL, mix);
    }
}

bool audio_device_ready(void)
{
    if (!attempted) {
        attempted = true;
        Result result = ndspInit();
        if (R_FAILED(result)) {
            probe_log("MUSIC DSP unavailable (%08lx)\n", (unsigned long)result);
            return false;
        }
        pcm = linearAlloc(sizeof(*pcm) * BUFFERS);
        if (!pcm) {
            ndspExit();
            probe_log("MUSIC could not allocate PCM buffers\n");
            return false;
        }
        ndspSetOutputMode(NDSP_OUTPUT_STEREO);
        ndspChnReset(CHANNEL);
        ndspChnSetInterp(CHANNEL, NDSP_INTERP_LINEAR);
        ndspChnSetRate(CHANNEL, RATE);
        ndspChnSetFormat(CHANNEL, NDSP_FORMAT_STEREO_PCM16);
        apply_volume();
    }
    return pcm != NULL;
}

int music_stop(unsigned at_end)
{
    if (at_end && active) {
        repeat = false;
        return 0;
    }
    if (active)
        probe_log("MUSIC stop %s\n", track_name);
    active = false;
    next_buffer = 0;
    if (pcm) {
        ndspChnWaveBufClear(CHANNEL);
        memset(waves, 0, sizeof(waves));
    }
    return 0;
}

int music_unload(void)
{
    music_stop(0);
    if (track) {
        fclose(track);
        track = NULL;
    }
    return 0;
}

int music_load(const char *path, unsigned queue, unsigned preload)
{
    (void)preload;
    static const char *const names[] = {
        "m_title", "m_menu", "m_win", "m_lose",
        "m_bgm1", "m_bgm2", "m_bgm3", "m_bgm4", "m_bgm5", "m_bgm6",
    };
    if (!path || queue) {
        probe_log("MUSIC unsupported load request (queue=%u)\n", queue);
        return -50;
    }
    music_unload();
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        size_t size = strlen(names[i]);
        if (strncmp(base, names[i], size) ||
            (base[size] && strcmp(base + size, ".m4a")))
            continue;
        char file[100];
        snprintf(file, sizeof(file), "sdmc:/3ds/Asphalt4/music/%s.pcm", names[i]);
        track = fopen(file, "rb");
        if (track) {
            if (fseek(track, 0, SEEK_END) == 0) {
                long bytes = ftell(track);
                if (bytes > 0 && bytes % 4 == 0 && fseek(track, 0, SEEK_SET) == 0) {
                    strcpy(track_name, names[i]);
                    probe_log("MUSIC loaded %s (%ld PCM bytes)\n", track_name, bytes);
                    return 0;
                }
            }
            music_unload();
        }
        probe_log("MUSIC missing or invalid %s\n", file);
        return -43;
    }
    probe_log("MUSIC unknown track %s\n", base);
    return -43;
}

void music_pump(void)
{
    if (!active)
        return;
    for (unsigned queued = 0; queued < BUFFERS && !eof; ++queued) {
        unsigned i = next_buffer;
        ndspWaveBuf *wave = &waves[i];
        if (wave->status == NDSP_WBUF_QUEUED || wave->status == NDSP_WBUF_PLAYING)
            break;
        size_t frames = fread(pcm[i], sizeof(pcm[i][0]), FRAMES, track);
        if (frames < FRAMES) {
            if (repeat && !ferror(track) && fseek(track, 0, SEEK_SET) == 0)
                frames += fread(pcm[i] + frames, sizeof(pcm[i][0]), FRAMES - frames, track);
            else
                eof = true;
            if (ferror(track) || (repeat && !frames)) {
                probe_log("MUSIC read failed on %s\n", track_name);
                eof = true;
            }
        }
        if (!frames)
            continue;
        Result flush = DSP_FlushDataCache(pcm[i], frames * sizeof(pcm[i][0]));
        if (R_FAILED(flush)) {
            probe_log("MUSIC PCM cache flush failed (%08lx)\n", (unsigned long)flush);
            music_stop(0);
            return;
        }
        wave->data_pcm16 = &pcm[i][0][0];
        wave->nsamples = frames;
        ndspChnWaveBufAdd(CHANNEL, wave);
        next_buffer = (i + 1) % BUFFERS;
    }
    if (eof) {
        for (unsigned i = 0; i < BUFFERS; ++i)
            if (waves[i].status == NDSP_WBUF_QUEUED || waves[i].status == NDSP_WBUF_PLAYING)
                return;
        music_stop(0);
    }
}

int music_start(void)
{
    if (!track || !audio_device_ready())
        return 1;
    if (active)
        return 0;
    if (fseek(track, 0, SEEK_SET))
        return 1;
    repeat = strcmp(track_name, "m_win") && strcmp(track_name, "m_lose");
    eof = false;
    active = true;
    music_pump();
    if (active)
        probe_log("MUSIC start %s (repeat=%u)\n", track_name, repeat);
    return active ? 0 : 1;
}

int music_playing(void)
{
    return active;
}

static float clamp_volume(float value)
{
    return !(value > 0) ? 0 : value < 1 ? value : 1;
}

int music_volume(float value)
{
    volume = clamp_volume(value);
    apply_volume();
    return 0;
}

int music_master_volume(float value)
{
    master = clamp_volume(value);
    apply_volume();
    return 0;
}

void music_shutdown(void)
{
    music_unload();
    if (pcm) {
        ndspExit();
        linearFree(pcm);
        pcm = NULL;
    }
}
