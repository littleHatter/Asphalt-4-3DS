#include <3ds.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "intro.h"
#include "render.h"

enum {
    WIDTH = 360, HEIGHT = 240, SCREEN_WIDTH = 400, FPS = 20, RATE = 24000,
    FRAME_BYTES = WIDTH * HEIGHT * 2, SCREEN_BYTES = SCREEN_WIDTH * HEIGHT * 2,
    AUDIO_BYTES_PER_SAMPLE = 4
};

bool play_opening_movie(void)
{
    FILE *file = fopen("sdmc:/3ds/Asphalt4/intro.a4v", "rb");
    if (!file) {
        probe_log("MOVIE no prepared intro; continuing\n");
        return true;
    }
    uint32_t header[3];
    if (fread(header, sizeof header, 1, file) != 1 ||
        memcmp(header, "A4V1", 4) || !header[1] || header[1] > FPS * 90 ||
        header[2] != header[1] * (RATE / FPS) ||
        fseek(file, 0, SEEK_END) != 0 ||
        ftell(file) != (long)(sizeof header + header[2] * AUDIO_BYTES_PER_SAMPLE +
                              header[1] * FRAME_BYTES) ||
        fseek(file, sizeof header, SEEK_SET) != 0) {
        fclose(file);
        probe_log("MOVIE invalid intro; continuing\n");
        return true;
    }

    const unsigned pcm_size = header[2] * AUDIO_BYTES_PER_SAMPLE;
    void *pcm = NULL;
    bool dsp = R_SUCCEEDED(ndspInit());
    if (dsp) {
        pcm = linearAlloc(pcm_size);
        if (pcm && fread(pcm, 1, pcm_size, file) != pcm_size) {
            linearFree(pcm);
            pcm = NULL;
        }
    }
    const long first_frame = sizeof header + pcm_size;
    if (fseek(file, first_frame, SEEK_SET) != 0) {
        if (dsp) ndspExit();
        if (pcm) linearFree(pcm);
        fclose(file);
        probe_log("MOVIE intro seek failed; continuing\n");
        return true;
    }

    ndspWaveBuf audio = {0};
    if (pcm) {
        float mix[12] = {1, 1};
        ndspSetOutputMode(NDSP_OUTPUT_STEREO);
        ndspChnReset(0);
        ndspChnSetInterp(0, NDSP_INTERP_LINEAR);
        ndspChnSetRate(0, RATE);
        ndspChnSetFormat(0, NDSP_FORMAT_STEREO_PCM16);
        ndspChnSetMix(0, mix);
        audio.data_vaddr = pcm;
        audio.nsamples = header[2];
        DSP_FlushDataCache(pcm, pcm_size);
    }

    GSPGPU_FramebufferFormat previous = gfxGetScreenFormat(GFX_TOP);
    gfxSetScreenFormat(GFX_TOP, GSP_RGB565_OES);
    unsigned next = 0, shown = 0, dropped = 0;
    uint64_t start = 0;
    bool skipped = false, failed = false, exit_requested = false;
    while (true) {
        if (!aptMainLoop()) {
            exit_requested = true;
            break;
        }
        hidScanInput();
        if (hidKeysDown() & (KEY_A | KEY_B | KEY_START | KEY_TOUCH)) {
            skipped = true;
            break;
        }
        unsigned wanted = start ? (unsigned)((osGetTime() - start) * FPS / 1000) : 0;
        if (wanted >= header[1])
            break;
        if (wanted >= next) {
            if (wanted > next && fseek(file, first_frame + (long)wanted * FRAME_BYTES, SEEK_SET)) {
                failed = true;
                break;
            }
            uint8_t *fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, NULL, NULL);
            const unsigned pillar = (SCREEN_WIDTH - WIDTH) / 2 * HEIGHT * 2;
            memset(fb, 0, pillar);
            memset(fb + pillar + FRAME_BYTES, 0, pillar);
            if (fread(fb + pillar, 1, FRAME_BYTES, file) != FRAME_BYTES) {
                failed = true;
                break;
            }
            GSPGPU_FlushDataCache(fb, SCREEN_BYTES);
            gfxScreenSwapBuffers(GFX_TOP, false);
            if (!start) {
                start = osGetTime();
                if (pcm) ndspChnWaveBufAdd(0, &audio);
            }
            dropped += wanted - next;
            ++shown;
            next = wanted + 1;
        }
        gspWaitForVBlank();
    }

    if (pcm) ndspChnWaveBufClear(0);
    if (dsp) ndspExit();
    if (pcm) linearFree(pcm);
    fclose(file);
    gfxSetScreenFormat(GFX_TOP, previous);
    probe_log("MOVIE %s shown=%u dropped=%u total=%u audio=%u\n",
              exit_requested ? "exit" : skipped ? "skipped" : failed ? "read-error" : "complete",
              shown, dropped, header[1], pcm != NULL);
    return !exit_requested;
}
