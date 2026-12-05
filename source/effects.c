#include <3ds.h>
#include <stdint.h>
#include <string.h>

#include "effects.h"
#include "music.h"
#include "render.h"

/* Channel zero remains reserved for streamed music. Sample indices come
 * from the pinned executable's SoundManager asset table. */
typedef struct {
    const char *name;
    void *pcm;
    unsigned frames, rate, channels, voice;
    float pitch, level;
    bool loop, pitch_reported;
    ndspWaveBuf wave;
} Effect;

static Effect effects[] = {
    {.name = "pick_up_item"},
    {.name = "pick_up_nitro"},
    {.name = "big_crash"},
    {.name = "brake"},
    {.name = "clutch"},
    {.name = "drift"},
    {.name = "engine_4K"},
    {.name = "engine_8k"},
    {.name = "engine_motorbike"},
    {.name = "engine_muscle"},
    {.name = "engine_roar"},
    {.name = "engine_start"},
    {.name = "helicopter_loop"},
    {.name = "impact_wall"},
    {.name = "nitro_boost"},
    {.name = "object_impact_woodblock"},
    {.name = "police_siren_slow"},
    {.name = "sfx_car_jump"},
    {.name = "sfx_car_pass_by"},
    {.name = "superdrift"},
    {.name = "back"},
    {.name = "confirm"},
    {.name = "move"},
    {.name = "1"},
    {.name = "1st"},
    {.name = "2"},
    {.name = "2nd"},
    {.name = "3"},
    {.name = "3rd"},
    {.name = "go"},
    {.name = "last_place"},
    {.name = "you_win"},
    {.name = "sfx_grind_loop"},
    {.name = "vfx_girl1"},
    {.name = "vfx_girl2"},
    {.name = "vfx_girl3"},
};
#define EFFECT_COUNT (sizeof(effects) / sizeof(effects[0]))

/* NDSP has 24 channels. Channel 0 belongs to music. Effects retain their
 * original source IDs independently of the channel playing them. */
static Effect *voices[24];
static float volume = 1, master = 1;
static bool initialized;

static uint32_t read_le(const uint8_t *p, unsigned width)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i)
        value |= (uint32_t)p[i] << (i * 8);
    return value;
}

static bool decode_pcm(Effect *effect, const uint8_t *wav, size_t length)
{
    if (!wav || length < 12 || memcmp(wav, "RIFF", 4) || memcmp(wav + 8, "WAVE", 4))
        return false;
    size_t riff_size = read_le(wav + 4, 4);
    if (riff_size < 4 || riff_size > length - 8)
        return false;
    length = riff_size + 8;
    const uint8_t *format = NULL, *samples = NULL;
    unsigned size = 0;
    for (size_t offset = 12; length - offset >= 8;) {
        const uint8_t *header = wav + offset;
        size_t chunk = read_le(header + 4, 4);
        offset += 8;
        if (chunk > length - offset)
            return false;
        if (!memcmp(header, "fmt ", 4) && chunk >= 16)
            format = wav + offset;
        else if (!memcmp(header, "data", 4)) {
            samples = wav + offset;
            size = chunk;
        }
        offset += chunk;
        if ((chunk & 1) && offset < length)
            ++offset;
    }
    if (!format || !size || size > 512 * 1024 || read_le(format, 2) != 1)
        return false;
    unsigned channels = read_le(format + 2, 2);
    unsigned rate = read_le(format + 4, 4);
    unsigned bits = read_le(format + 14, 2);
    if ((channels != 1 && channels != 2) || rate < 4000 || rate > 48000 ||
        (bits != 8 && bits != 16))
        return false;
    unsigned align = channels * (bits / 8);
    if (align != read_le(format + 12, 2) || size % align)
        return false;
    unsigned pcm_size = bits == 8 ? size * 2 : size;
    int16_t *pcm = linearAlloc(pcm_size);
    if (!pcm)
        return false;
    if (bits == 8)
        for (unsigned i = 0; i < size; ++i)
            pcm[i] = ((int)samples[i] - 128) * 256;
    else
        memcpy(pcm, samples, size);

    Result result = DSP_FlushDataCache(pcm, pcm_size);
    if (R_FAILED(result)) {
        linearFree(pcm);
        return false;
    }
    *effect = (Effect){
        .name = effect->name, .pcm = pcm,
        .frames = size / align, .channels = channels, .rate = rate,
        .pitch = 1, .level = 1,
    };
    return true;
}

void effects_load(void *wrapper, unsigned sample, const void *bytes, unsigned length)
{
    uint8_t *state = wrapper;
    if (sample >= EFFECT_COUNT || state[1])
        return;
    unsigned source = 0;
    if (initialized) {
        Effect *effect = &effects[sample];
        if (effect->pcm || decode_pcm(effect, bytes, length)) {
            source = sample + 1;
            probe_log("SFX loaded %s (%u Hz, %u channels, %u frames)\n",
                      effect->name, effect->rate, effect->channels, effect->frames);
        } else {
            probe_log("SFX could not decode %s (%u bytes)\n", effect->name, length);
        }
    }
    memcpy(state + 40 + 4 * sample, &source, sizeof(source));
    state[2 + sample] = 1;
}

static Effect *get_effect(unsigned source)
{
    return source && source <= EFFECT_COUNT && effects[source - 1].pcm ?
        &effects[source - 1] : NULL;
}

static float clamp_gain(float value)
{
    return !(value > 0) ? 0 : value < 1 ? value : 1;
}

static void apply_gain(const Effect *effect)
{
    float gain = effect->level * volume * master * 0.65f;
    float mix[12] = {gain, gain};
    ndspChnSetMix(effect->voice, mix);
}

static void apply_rate(const Effect *effect)
{
    float rate = effect->rate * effect->pitch;
    ndspChnSetRate(effect->voice, rate > 96000 ? 96000 : rate);
}

static bool voice_playing(const Effect *effect)
{
    return effect->voice &&
        (effect->wave.status == NDSP_WBUF_QUEUED || effect->wave.status == NDSP_WBUF_PLAYING);
}

int effects_playing(unsigned source)
{
    const Effect *effect = get_effect(source);
    return effect && voice_playing(effect);
}

static void release_voice(Effect *effect)
{
    if (!effect->voice)
        return;
    if (effect->loop)
        probe_log("SFX stop %s\n", effect->name);
    ndspChnWaveBufClear(effect->voice);
    voices[effect->voice] = NULL;
    effect->voice = 0;
}

int effects_stop(unsigned source)
{
    Effect *effect = get_effect(source);
    if (effect)
        release_voice(effect);
    return 0;
}

static unsigned allocate_voice(void)
{
    for (unsigned channel = 1; channel < sizeof(voices) / sizeof(voices[0]); ++channel) {
        Effect *owner = voices[channel];
        if (owner && voice_playing(owner))
            continue;
        if (owner)
            release_voice(owner);
        return channel;
    }
    return 0;
}

int effects_start(unsigned source, unsigned loop)
{
    Effect *effect = get_effect(source);
    if (!effect || !initialized)
        return 0;
    if (effects_playing(source) && loop && effect->loop)
        return 0;
    release_voice(effect);
    unsigned channel = allocate_voice();
    if (!channel) {
        probe_log("SFX no channel for %s\n", effect->name);
        return 0;
    }
    voices[channel] = effect;
    effect->voice = channel;
    ndspChnReset(channel);
    ndspChnSetInterp(channel, NDSP_INTERP_LINEAR);
    ndspChnSetFormat(channel, effect->channels == 1 ?
                    NDSP_FORMAT_MONO_PCM16 : NDSP_FORMAT_STEREO_PCM16);
    apply_rate(effect);
    apply_gain(effect);
    effect->wave = (ndspWaveBuf){
        .data_vaddr = effect->pcm, .nsamples = effect->frames, .looping = loop != 0
    };
    ndspChnWaveBufAdd(channel, &effect->wave);
    effect->loop = loop != 0;
    probe_log("SFX start %s loop=%u pitch=%.3f\n", effect->name, effect->loop, (double)effect->pitch);
    return 0;
}

int effects_pitch(unsigned source, float pitch)
{
    Effect *effect = get_effect(source);
    if (effect && pitch >= 0.125f && pitch <= 4.0f && effect->pitch != pitch) {
        effect->pitch = pitch;
        if (voice_playing(effect)) {
            apply_rate(effect);
            if (!effect->pitch_reported) {
                probe_log("SFX live pitch %s %.3f\n", effect->name, (double)pitch);
                effect->pitch_reported = true;
            }
        }
    }
    return 0;
}

int effects_level(unsigned source, float level)
{
    Effect *effect = get_effect(source);
    if (effect) {
        effect->level = clamp_gain(level);
        if (voice_playing(effect))
            apply_gain(effect);
    }
    return 0;
}

static void update_gains(void)
{
    for (unsigned i = 0; i < EFFECT_COUNT; ++i)
        if (voice_playing(&effects[i]))
            apply_gain(&effects[i]);
}

int effects_volume(float level)
{
    volume = clamp_gain(level);
    update_gains();
    return 0;
}

int effects_master_volume(float level)
{
    master = clamp_gain(level);
    update_gains();
    return music_master_volume(level);
}

int effects_initialize(unsigned rate)
{
    (void)rate;
    initialized = audio_device_ready();
    return initialized ? 0 : -1;
}

int effects_teardown(void)
{
    for (unsigned i = 0; i < EFFECT_COUNT; ++i) {
        effects_stop(i + 1);
        effects[i].pitch = effects[i].level = 1;
        effects[i].pitch_reported = false;
    }
    initialized = false;
    return 0;
}

/* DSP is shut down before these buffers are released. */
void effects_free(void)
{
    for (unsigned i = 0; i < EFFECT_COUNT; ++i)
        if (effects[i].pcm)
            linearFree(effects[i].pcm);
}
