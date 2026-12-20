#include <3ds.h>
#include <setjmp.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <malloc.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <zlib.h>
#include <unistd.h>
#include "guest.h"
#include "render.h"
#include "music.h"
#include "intro.h"
#include "effects.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define IMAGE_BYTES 0x203000u
#define THUNK_WORDS 4u
#define TOTAL (IMAGE_BYTES + COUNT(calls) * THUNK_WORDS * sizeof(uint32_t))

extern int call_game(uintptr_t address, uintptr_t arg0, uintptr_t arg1, uintptr_t arg2);
extern void call_game_words(uintptr_t address, const uintptr_t args[8]);
extern void bridge_new(void), bridge_host(void), bridge_stack(void), bridge_unresolved(void), invalidate_code(void);

static uint8_t *image;
static FILE *report;
static jmp_buf launch_stop;
static uint32_t pool_class, pool_object, cf_string_class;
static bool pool_live, worker_pool_live;
static uint32_t worker_pool;
static unsigned status_orientation;
static uint32_t run_loop_mode;
static uintptr_t default_run_loop_mode;
static uint8_t accelerometer[24] __attribute__((aligned(8)));
static aptHookCookie lifecycle_hook;
static bool lifecycle_hooked;
enum { PAUSE_HOME = 1, PAUSE_SLEEP = 2 };
static unsigned pause_reasons;
static uint64_t suspended_at, suspended_ms;
static unsigned game_presents;
static bool intro_skipped, touch_down;
static touchPosition last_touch;
static bool idle_timer_disabled;
static uint32_t application, delegate_object[3], screen_class, screen_object, window_class;
static uint32_t window, view, device_class, device, string_class, movie_path, movie;
static uint32_t bundle, bundle_url, path_string;
static uint32_t documents_array, documents_path, save_component, save_path;
static char save_file[128];
static uint32_t defaults_class, defaults, languages, language;
static const char english[] = "en";

static bool flat_save_name(const char *name)
{
    if (!name || !*name || *name == '.')
        return false;
    for (unsigned i = 0; i < 64; ++i) {
        unsigned char ch = name[i];
        if (!ch)
            return true;
        if (!isalnum(ch) && ch != '.' && ch != '-' && ch != '_')
            return false;
    }
    return false;
}

static uintptr_t guest_search_paths(unsigned directory, unsigned domains, unsigned expand)
{
    if (directory != 9 || domains != 1 || expand != 1)
        probe_stop("unsupported Documents directory lookup");
    return (uintptr_t)&documents_array;
}
static uint32_t layer, dictionary_class, number_class, context_class, context;
static uint32_t drawable_dictionary, retained_key, color_key, rgba8, false_number;
static uintptr_t retained_value, color_format, color_property;
static bool layer_opaque, drawable_ready, context_initialized, context_current;
static bool url_live, path_live;
static const char bundle_path[] = "sdmc:/3ds/Asphalt4/ASPHALT4.app";
static uintptr_t thread_entry, thread_arg;
static jmp_buf thread_stop;
static bool on_game_thread, window_ready, view_ready, view_attached, window_visible;
static bool view_multitouch;
static const char device_model[] = "iPhone";
static const char device_version[] = "3.1.3";

#ifdef ASPHALT_HARDWARE
static uint64_t sample_start, sample_previous, sample_worst;
static unsigned sample_frames, sample_previous_present, sample_scene_start;
static bool test_exited;

static void race_sample(void)
{
    unsigned keys = hidKeysDown();
    uint64_t now = svcGetSystemTick();
    unsigned completed = render_completed_frames();
    if (keys & KEY_ZR) {
        sample_start = sample_previous = now;
        sample_previous_present = completed;
        sample_scene_start = render_completed_scene_frames();
        sample_worst = 0;
        sample_frames = 0;
        probe_log("RACE timing enabled by ZR; clock=%llu\n", (unsigned long long)now);
    }
    if (sample_start && completed != sample_previous_present && now > sample_previous) {
        sample_previous_present = completed;
        uint64_t interval = now - sample_previous;
        if (interval > sample_worst)
            sample_worst = interval;
        sample_previous = now;
        ++sample_frames;
        if (now - sample_start >= 2 * SYSCLOCK_ARM11) {
            double elapsed = (now - sample_start) / (double)SYSCLOCK_ARM11;
            unsigned scene = render_completed_scene_frames();
            probe_log("RACE frames=%u scene_frames=%u elapsed_ms=%.2f fps=%.2f scene_fps=%.2f max_ms=%.2f linear_free=%lu\n",
                      sample_frames, scene - sample_scene_start, elapsed * 1000.0,
                      sample_frames / elapsed, (scene - sample_scene_start) / elapsed,
                      sample_worst * 1000.0 / SYSCLOCK_ARM11, (unsigned long)linearSpaceFree());
            sample_start = now;
            sample_scene_start = scene;
            sample_worst = 0;
            sample_frames = 0;
        }
    }
}
#endif

static struct {
    uint64_t ticks, bytes;
    unsigned calls;
} profile_totals[PROFILE_COUNT];
static uint64_t profile_started, profile_previous, profile_last_asset;
static bool profile_verbose, archive_cache_disabled, profile_sync_log;

void profile_work(ProfileWork work, uint64_t ticks, uint64_t bytes)
{
    if (!report)
        return;
    profile_totals[work].ticks += ticks;
    profile_totals[work].bytes += bytes;
    ++profile_totals[work].calls;
    if (work != PROFILE_LOG)
        profile_last_asset = svcGetSystemTick();
}

static void profile_checkpoint(const char *name, unsigned state)
{
    if (!report)
        return;
    static const char *const names[] = {
        "open", "seek", "read", "inflate", "pvrtc", "texture", "log", "archive_refill",
        "texture_tile", "texture_mips", "texture_flush"
    };
    uint64_t now = svcGetSystemTick();
    fprintf(report, "PROFILE %s state=%u frame=%u elapsed_ms=%.2f interval_ms=%.2f last_asset_ms=%.2f linear_free=%lu",
            name, state, game_presents, (now - profile_started) / (double)CPU_TICKS_PER_MSEC,
            (now - profile_previous) / (double)CPU_TICKS_PER_MSEC,
            profile_last_asset ? (profile_last_asset - profile_previous) / (double)CPU_TICKS_PER_MSEC : 0,
            (unsigned long)linearSpaceFree());
    for (unsigned i = 0; i < PROFILE_COUNT; ++i) {
        fprintf(report, " %s=%u/%.2f/%llu", names[i], profile_totals[i].calls,
                profile_totals[i].ticks / (double)CPU_TICKS_PER_MSEC,
                (unsigned long long)profile_totals[i].bytes);
    }
    fputc('\n', report);
    fflush(report);
    memset(profile_totals, 0, sizeof profile_totals);
    profile_previous = svcGetSystemTick();
    profile_last_asset = 0;
}

void probe_log(const char *fmt, ...)
{
    if (!report)
        return;
    if (!strncmp(fmt, "DRAW ", 5) || !strncmp(fmt, "GUEST ", 6) ||
        !strncmp(fmt, "GLES ", 5) || !strncmp(fmt, "NEW ", 4) ||
        !strncmp(fmt, "DELETE ", 7) || !strncmp(fmt, "TEXTURE ", 8) ||
        !strncmp(fmt, "citro3d ", 8) || !strncmp(fmt, "MODEL requested", 15) ||
        !strncmp(fmt, "PICA guest frame", 16) || !strncmp(fmt, "RACE drawing", 12) ||
        !strncmp(fmt, "RACE skipped", 12))
        return;
    if (!profile_verbose &&
        (!strncmp(fmt, "ASSET ", 6) || !strncmp(fmt, "GAME file", 9) ||
         !strncmp(fmt, "PVRTC ", 6) || !strncmp(fmt, "BIND ", 5) ||
         !strncmp(fmt, "UI ", 3)))
        return;
    uint64_t start = svcGetSystemTick();
    va_list args;
    va_start(args, fmt);
    vfprintf(report, fmt, args);
    va_end(args);
    if (profile_sync_log || !strncmp(fmt, "STOP ", 5) ||
        !strncmp(fmt, "ERROR ", 6) || !strncmp(fmt, "UNRESOLVED ", 11) ||
        !strncmp(fmt, "INPUT game ", 11) || !strncmp(fmt, "GARAGE page=", 12) || !strncmp(fmt, "GARAGE PROFILE ", 15) ||
        !strcmp(fmt, "%s page=%d\n") || !strncmp(fmt, "PACE ", 5) ||
        !strncmp(fmt, "APT ", 4) || !strncmp(fmt, "RESULT ", 7) ||
        !strncmp(fmt, "BEGIN RX ", 9) || !strncmp(fmt, "END RX ", 7))
        fflush(report);
    profile_work(PROFILE_LOG, svcGetSystemTick() - start, 0);
}

static uint32_t *slot(uint32_t va)
{
    return (uint32_t *)(void *)(image + va);
}

static bool guest_string(uintptr_t addr, const char *expected)
{
    uintptr_t begin = (uintptr_t)image;
    size_t length = strlen(expected) + 1;
    return addr >= begin + 0x1000 && addr <= begin + IMAGE_BYTES - length &&
           !memcmp((const void *)addr, expected, length);
}

_Noreturn void probe_stop(const char *why)
{
    probe_log("STOP %s\n", why);
    if (on_game_thread)
        longjmp(thread_stop, 1);
    longjmp(launch_stop, 1);
}

void unresolved_import(uint32_t index, uintptr_t return_pc)
{
    probe_log("UNRESOLVED %s from guest return address 0x%08lx\n",
             index < COUNT(calls) ? calls[index].name : "<invalid>",
             (unsigned long)(return_pc - (uintptr_t)image));
    probe_stop("unimplemented function reached");
}

static void game_lifecycle(APT_HookType event, void *unused)
{
    (void)unused;
    unsigned previous = pause_reasons;
    switch (event) {
    case APTHOOK_ONSUSPEND: pause_reasons |= PAUSE_HOME; break;
    case APTHOOK_ONRESTORE: pause_reasons &= ~PAUSE_HOME; break;
    case APTHOOK_ONSLEEP: pause_reasons |= PAUSE_SLEEP; break;
    case APTHOOK_ONWAKEUP: pause_reasons &= ~PAUSE_SLEEP; break;
    default: return;
    }
    if (!previous && pause_reasons) {
        suspended_at = osGetTime();
        render_suspend();
        probe_log("APT suspended at present %u\n", game_presents);
    } else if (previous && !pause_reasons) {
        uint64_t now = osGetTime();
        uint64_t elapsed = now >= suspended_at ? now - suspended_at : 0;
        suspended_ms += elapsed;
        probe_log("APT resumed after %llu ms at present %u\n",
                  (unsigned long long)elapsed, game_presents);
    }
}

static void emit_touch(unsigned id, unsigned x, unsigned y, bool was_down, bool down)
{
    /* UpdateTouchPress/Release transform using Gapi's mode, not UIKit's
     * separate status-bar orientation. Invert the guest transform here. */
    unsigned orientation = *slot(0x20104c);
    unsigned portrait_x = x, portrait_y = y;
    if (orientation == 4) {
        portrait_x = 320 - y;
        portrait_y = x;
    } else if (orientation == 2) {
        portrait_x = y;
        portrait_y = 480 - x;
    }
    uint32_t entry = down ? (was_down ? 0x5c670 : 0x5cbb8) : 0x5cc5c;
    call_game((uintptr_t)image + entry, id, portrait_x, portrait_y);
    probe_log("TOUCH %s at landscape %u,%u (present %u, mode %u, id %u)\n",
              down ? (was_down ? "move" : "press") : "release",
              x, y, game_presents, orientation, id);
}

static uint8_t *game_instance(void)
{
    const uintptr_t *manager = (const void *)(uintptr_t)*slot(0xfa230);
    const uintptr_t *instances = manager ? (const void *)manager[1] : NULL;
    return instances ? (void *)instances[1] : NULL;
}

static unsigned race_state(void)
{
    const uint8_t *game = game_instance();
    return game ? *(const uint32_t *)(const void *)(game + 0x309c) : 0;
}

bool game_race_hud_active(void)
{
    return race_state() == 11;
}

int game_companion(void)
{
    const uint8_t *game = game_instance();
    return game ? *(const int32_t *)(game + 0x55e4) : -1;
}

bool game_race_telemetry(RaceTelemetry *sample)
{
    const uint8_t *game = game_instance();
    if (!game || race_state() != 11)
        return false;
    const uint8_t *playing = *(const void *const *)(game + 0x2f94);
    if (!playing)
        return false;
    const uint8_t *race = *(const void *const *)(playing + 0x4c8);
    if (!race)
        return false;
    const uint8_t *const *cars = (const void *)(playing + 0x4cc);
    unsigned entrants = *(const uint32_t *)(race + 0x08);
    unsigned player = *(const uint32_t *)(race + 0x0c);
    if (entrants > COUNT(sample->cars) || player >= entrants || !cars[player])
        return false;
    const uint8_t *car = cars[player];
    sample->laps = *(const uint32_t *)(game + 0x4fe8);
    sample->lap = *(const uint32_t *)(car + 0xb54) + 1;
    if (sample->lap > sample->laps)
        sample->lap = sample->laps;
    sample->position = *(const uint32_t *)(car + 0xbdc);
    sample->count = 0;
    for (unsigned i = 0; i < entrants; ++i) {
        if (!cars[i])
            continue;
        if (i == player)
            sample->player = sample->count;
        const int32_t *position = (const void *)cars[i];
        sample->cars[sample->count++] = (RaceMapPoint){position[1], position[3]};
    }
    return true;
}

static void enforce_screen_tap(void)
{
    /* The guest's controlsStringsId table maps mode 0 to SCREEN TAP. */
    uint8_t *game = game_instance();
    if (game && game[0x5194] != 0) {
        probe_log("INPUT restored Screen Tap from guest mode %u\n", game[0x5194]);
        game[0x5194] = 0;
    }
}

static unsigned physical_steering;
static bool throttle_held, request_player_drive, suppress_countdown_release;
uintptr_t race_steering_resume;
extern void bridge_race_steering(void);

void update_race_car(uintptr_t car, unsigned flags, uintptr_t cars, uintptr_t road,
                     unsigned collide, uintptr_t player_car)
{
    const unsigned steering = car == player_car ? physical_steering : 0;
    unsigned combined = flags;
    if (steering)
        combined = (flags & ~3u) | (steering == 3 ? 0 : steering);

    /* Bit 2 requests engine drive. Leave braking, boost and AI inputs intact. */
    if (car == player_car) {
        if (!throttle_held)
            combined &= ~4u;
        else if (request_player_drive && !(flags & 8u))
            combined |= 4u;
        if (suppress_countdown_release)
            combined &= ~0x20u;
    }

    const uintptr_t args[8] = {car, combined, cars, road, collide};
    call_game_words((uintptr_t)image + 0xe240, args);
#ifndef ASPHALT_HARDWARE
    if (car == player_car) {
        static unsigned previous_steering, previous_flags;
        static unsigned throttle_sample;
        if (game_presents >= throttle_sample) {
            const int32_t *data = (const void *)car;
            probe_log("THROTTLE held=%u native=%#x effective=%#x speed=%ld present=%u\n",
                      throttle_held, flags, combined, (long)data[0x114 / 4], game_presents);
            throttle_sample = game_presents + 10;
        }
        const unsigned observed = combined & 0x23u;
        if (steering != previous_steering || observed != previous_flags) {
            const int32_t *data = (const void *)car;
            probe_log("DRIVE held=%u effective=%u blue=%u turn=%ld angle=%ld present=%u\n",
                      steering, combined & 3u, (combined >> 5) & 1u,
                      (long)data[0xafc / 4], (long)data[0x908 / 4], game_presents);
            previous_steering = steering;
            previous_flags = observed;
        }
    }
#endif
}

/* All three IGP menu actions push the current screen before requesting
 * menu 46. Skip the entire action so a stray tap cannot alter either the
 * menu stack or the game state. The original executable on disk is untouched. */
static void disable_play_more_games(void)
{
    static const struct {
        unsigned address;
        uint32_t original[6];
    } actions[] = {
        {0x66020, {0xe5950020, 0xeb001977, 0xe5950020, 0xe3a0102e, 0xe3a02000, 0xeb006cee}},
        {0x85ca4, {0xe5960014, 0xebff9a56, 0xe5960014, 0xe3a0102e, 0xe3a02000, 0xebffedcd}},
        {0x97c58, {0xe5960014, 0xebff5269, 0xe5960014, 0xe3a0102e, 0xe3a02000, 0xebffa5e0}},
    };
    for (unsigned i = 0; i < COUNT(actions); ++i) {
        uint32_t *site = slot(actions[i].address);
        if (memcmp(site, actions[i].original, sizeof(actions[i].original)))
            probe_stop("unexpected Play More Games action");
        /* ARM branches are relative to PC + 8. Resume six words ahead. */
        site[0] = 0xea000004;
    }
    probe_log("MENU disabled 3 Play More Games actions\n");
}

static void remove_info_entries(void)
{
    /* The Info menu adds Options first, then Help (229) and About (60).
     * Omit both additions so the guest creates neither a row nor a touch zone. */
    static const uint32_t original[] = {
        0xe3a010e5, 0xe3a02000, 0xe1a0000a, 0xeb006560,
        0xe3a0103c, 0xe3a02000, 0xe1a0000a, 0xeb00655c,
    };
    uint32_t *site = slot(0x7d5bc);
    if (memcmp(site, original, sizeof(original)))
        probe_stop("unexpected Info menu entries");
    site[0] = 0xea000006; /* Branch past the two MenuButtonsSet::add calls. */
    probe_log("MENU removed Info Help and About entries\n");
}

static void remove_unavailable_menu_actions(void)
{
    static const struct { unsigned address; uint32_t original, replacement; } patches[] = {
        /* The shared sidebar button action for Multiplayer (button type 4). */
        {0x66074, 0xe5950020, 0xeaffff84},
        /* Jump past the Vibration row in the pause and garage options builders. */
        {0x75a40, 0xe51f32d4, 0xea000016},
        {0x76ec0, 0xe59f3c18, 0xea000022},
    };
    for (unsigned i = 0; i < COUNT(patches); ++i) {
        uint32_t *site = slot(patches[i].address);
        if (*site != patches[i].original)
            probe_stop("unexpected Multiplayer or Vibration menu code");
        *site = patches[i].replacement;
    }
    probe_log("MENU blocked Multiplayer action and removed Vibration rows\n");
}

static void configure_race_menus(void)
{
    static const struct { unsigned address; uint32_t original, replacement; } patches[] = {
        /* Pause Help row. */
        {0x783d8, 0xeb0079dc, 0xe1a00000},
        /* Options Controls row. */
        {0x75aa0, 0xe598305c, 0xea000030},
        /* Draw call for the race Pause sprite. Its hit zone remains live. */
        {0x37db0, 0xeb002908, 0xe1a00000},
        /* Race HUD control icon and touch zone. */
        {0x37db4, 0xe3a03065, 0xea00000f},
        /* Run the normal countdown setup on the first race, too. */
        {0x34518, 0x05c65040, 0xe1a00000},
        {0x3451c, 0x0afffe4d, 0xe1a00000},
        /* Skip the shortcut and first-race control prompt checks. */
        {0x33940, 0xe5950024, 0xea000006},
        /* Route remaining pause requests to the ordinary pause menu. */
        {0x337e4, 0xe5950024, 0xea000061},
    };
    for (unsigned i = 0; i < COUNT(patches); ++i) {
        uint32_t *site = slot(patches[i].address);
        if (*site != patches[i].original)
            probe_stop("unexpected race controls or menu code");
        *site = patches[i].replacement;
    }
    probe_log("MENU locked Screen Tap and removed race control selectors\n");
}

static void install_race_steering(void)
{
    /* CPlayingGame::UpdateGame calls car physics here during the race. */
    uint32_t *site = slot(0x35a20);
    const uint32_t original[] = {0xe59d1030, 0xe1a0300b, 0xebff6204, 0xe59b2004};
    if (memcmp(site, original, sizeof(original)))
        abort();
    race_steering_resume = (uintptr_t)slot(0x35a30);
    site[0] = 0xe51ff004; /* ldr pc, [pc, #-4] */
    site[1] = (uintptr_t)bridge_race_steering;
}

static const uint8_t *playing_game(void)
{
    const uint8_t *game = game_instance();
    return game ? *(const void *const *)(game + 0x2f94) : NULL;
}

static bool race_intro_active(void)
{
    const uint8_t *playing = playing_game();
    return playing && *(const uint32_t *)(playing + 0x2c4) == 23;
}

static void dispatch_race_buttons(unsigned held, unsigned pressed)
{
    static const struct { unsigned keys, x, y; } targets[] = {
        {KEY_B | KEY_L | KEY_Y, 390, 264},
        {KEY_R | KEY_X, 457, 226},
        {KEY_START, 17, 21},
    };
    static unsigned active;
    static unsigned previous_state;
    static uint64_t first_a_press;
    static bool a_nitro, a_revving;
    unsigned state = race_state();
    if (state != previous_state) {
        probe_log("INPUT game state %u -> %u at present %u\n", previous_state, state, game_presents);
        previous_state = state;
    }
    unsigned desired = 0;
    physical_steering = 0;
    bool driving = state == 11 && !race_intro_active();
    const uint8_t *playing = driving ? playing_game() : NULL;
    /* The original HUD switches from 1 to GO at 4000 on this timer. */
    bool countdown = playing && *(const uint32_t *)(playing + 0x484) < 4000;
    throttle_held = driving && (held & KEY_A);
    request_player_drive = throttle_held && !countdown &&
                           !(held & (targets[0].keys | KEY_START));
    if (!driving || countdown || (pressed & KEY_START)) {
        first_a_press = 0;
        a_nitro = false;
    } else {
        if (!throttle_held)
            a_nitro = false;
        if (pressed & KEY_A) {
            uint64_t now = osGetTime();
            a_nitro = first_a_press && now - first_a_press <= 500;
            first_a_press = a_nitro ? 0 : now;
        }
    }
    /* Releasing the shared touch at GO can look like a new nitro input. */
    suppress_countdown_release = a_revving && driving && !countdown &&
                                 !(held & targets[1].keys) && !a_nitro;
    a_revving = countdown && (held & KEY_A) && !(pressed & KEY_START);
    if (driving) {
        if (held & KEY_LEFT)
            physical_steering |= 1;
        if (held & KEY_RIGHT)
            physical_steering |= 2;
        for (unsigned i = 0; i < COUNT(targets) - 1; ++i)
            if (held & targets[i].keys)
                desired |= 1u << i;
        if (a_nitro || a_revving)
            desired |= 1u << 1;
        if (pressed & KEY_START) {
            physical_steering = 0;
            desired = 1u << (COUNT(targets) - 1);
        }
    }
    for (unsigned i = 0; i < COUNT(targets); ++i)
        if ((active & ~desired) & (1u << i))
            emit_touch(i + 3, targets[i].x, targets[i].y, true, false);
    for (unsigned i = 0; i < COUNT(targets); ++i)
        if ((desired & ~active) & (1u << i))
            emit_touch(i + 3, targets[i].x, targets[i].y, false, true);
    active = desired;
}

enum {
    PAUSE_ROOT = 16, PAUSE_RESTART = 17, PAUSE_OPTIONS = 18,
    PAUSE_EXIT = 20, PAUSE_SOUND = 23,
};
enum { PAUSE_BUTTON_TOUCH = 0 };

static void adjust_pause_volume(const uint8_t *menu, unsigned row, int delta)
{
    /* MenuContainer owns the two MenuSlider objects. Use the same data and
       callback as dragging the native slider, then recompute its thumb. */
    uintptr_t *slider = *(void *const *)(menu + 0x130 + row * 4);
    if (!slider)
        return;
    uint8_t *value = (void *)slider[0x48 / 4];
    uintptr_t callback = slider[0x50 / 4];
    int minimum = (int)slider[0x3c / 4], maximum = (int)slider[0x40 / 4];
    int span = (int)slider[0x34 / 4] - (int)slider[0x30 / 4];
    if (!value || !callback || minimum != 0 || maximum <= 0 || maximum > 255 || span < maximum) {
        probe_log("PAUSE slider unavailable row=%u range=%d..%d cursor_span=%d\n", row, minimum, maximum, span);
        return;
    }
    int next = *value + delta;
    if (next < minimum)
        next = minimum;
    if (next > maximum)
        next = maximum;
    if (next == *value)
        return;
    *value = next;
    const uintptr_t args[8] = {(uintptr_t)slider, (uintptr_t)value,
                              ((const uint8_t *)slider)[0x4c], callback};
    call_game_words((uintptr_t)image + 0x94694, args);
    /* The native update rounds the cursor down to a volume value. Use the
       first cursor pixel that maps back to the requested value. */
    if ((next * span) % maximum) {
        ++slider[0x78 / 4];
        int16_t x;
        memcpy(&x, (uint8_t *)slider + 4, sizeof x);
        ++x;
        memcpy((uint8_t *)slider + 4, &x, sizeof x);
    }
    call_game(callback, next, 0, 0);
    probe_log("PAUSE volume row=%u value=%d/%d\n", row, next, maximum);
}

static void cancel_pause_hold(unsigned *held_y)
{
    if (!*held_y)
        return;
    /* Moving outside the menu releases the old zone without activating it. */
    emit_touch(PAUSE_BUTTON_TOUCH, 0, 0, true, true);
    emit_touch(PAUSE_BUTTON_TOUCH, 0, 0, true, false);
    *held_y = 0;
}

typedef struct { unsigned x, y; } MenuPoint;
static const MenuPoint sidebar[] = {{450, 34}, {450, 86}, {450, 153}, {450, 216}};

enum {
    GARAGE_RACE = 0, GARAGE_CAR = 1, GARAGE_TUNING = 2, GARAGE_TUNING_ITEMS = 3, GARAGE_MAP = 4, GARAGE_GIRL = 5,
    GARAGE_RECORDS = 36, GARAGE_INFO = 37, GARAGE_OPTIONS = 38,
    GARAGE_LANGUAGE = 39, GARAGE_GAMEPLAY = 42, GARAGE_RESET = 43, GARAGE_SOUND = 45,
    GARAGE_NEW_CAR = 47, GARAGE_BET = 49, GARAGE_BUY_CAR = 52, GARAGE_BUY_ITEM = 53,
};

static const uint8_t *current_menu(void)
{
    const uintptr_t *manager = (const void *)(uintptr_t)*slot(0xfa230);
    const uintptr_t *instances = manager ? (const void *)manager[1] : NULL;
    return instances ? (const void *)instances[0] : NULL;
}

static bool tuning_page(int page)
{
    return page == GARAGE_TUNING || page == GARAGE_TUNING_ITEMS || page == GARAGE_BUY_ITEM;
}

static bool garage_reuse_enabled = true;
static bool race_reuse_enabled;

bool game_race_reuse_enabled(void)
{
    return race_reuse_enabled;
}

bool game_garage_reuse_enabled(void)
{
    return garage_reuse_enabled;
}

bool game_garage_profile_active(void)
{
    const uint8_t *menu = race_state() == 9 ? current_menu() : NULL;
    return menu && *(const int *)(menu + 0x7c) == GARAGE_CAR;
}

UiAlignmentPage game_ui_alignment_page(void)
{
    unsigned state = race_state();
    if (state == 11)
        return UI_ALIGNMENT_RACE;
    if (state == 12)
        return UI_ALIGNMENT_RESULTS;
    if (state == 25)
        return UI_ALIGNMENT_PAUSE;
    const uint8_t *menu = state == 9 ? current_menu() : NULL;
    if (!menu)
        return UI_ALIGNMENT_NONE;
    int page = *(const int *)(menu + 0x7c);
    if (page == GARAGE_MAP)
        return UI_ALIGNMENT_CITY;
    return tuning_page(page) ? UI_ALIGNMENT_TUNING : UI_ALIGNMENT_NONE;
}

bool game_tuning_active(void)
{
    const uint8_t *menu = race_state() == 9 ? current_menu() : NULL;
    return menu && tuning_page(*(const int *)(menu + 0x7c));
}

static bool press_unlock_ok(const uint8_t *menu)
{
    const uintptr_t *elements = *(const void *const *)(menu + 0x64);
    unsigned count = *(const uint16_t *)(menu + 0x68);
    if (!elements || count > 64)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const uintptr_t *button = (const void *)elements[i];
        if (button && button[0] == (uintptr_t)slot(0x1d9270) && button[0x1c / 4] == 47) {
            call_game((uintptr_t)slot(0x88694), (uintptr_t)button, 0, 0);
            call_game((uintptr_t)slot(0x87dac), (uintptr_t)button, 0, 0);
            probe_log("GARAGE new car OK\n");
            return true;
        }
    }
    return false;
}

static uintptr_t confirmation_buttons(const uint8_t *menu)
{
    /* The guest's active elements include a MenuButtonsSet for Yes/No.
       Read its actual row order instead of guessing popup hit boxes. */
    const uintptr_t *elements = *(const void *const *)(menu + 0x64);
    unsigned count = *(const uint16_t *)(menu + 0x68);
    if (!elements || count > 64)
        return 0;
    for (unsigned i = 0; i < count; ++i) {
        const uintptr_t *buttons = (const void *)elements[i];
        if (!buttons || buttons[0] != (uintptr_t)slot(0x1d94c4) || buttons[0x30 / 4] != 2)
            continue;
        const uint32_t *labels = (const void *)buttons[0x24 / 4];
        if (labels && labels[0] == 168 && labels[1] == 157)
            return (uintptr_t)buttons;
    }
    return 0;
}

static void dispatch_confirmation(const uint8_t *menu, unsigned held, unsigned pressed,
                                  unsigned *selection, unsigned default_row)
{
    static uintptr_t highlighted;
    uintptr_t buttons = menu ? confirmation_buttons(menu) : 0;
    bool touch = (held & KEY_TOUCH) || touch_down;
    if (highlighted && buttons == highlighted && touch)
        call_game((uintptr_t)slot(0x96ec4), buttons, 41 + *selection, 0);
    if (!buttons || touch) {
        highlighted = 0;
        return;
    }
    if (buttons != highlighted) {
        *selection = default_row;
        highlighted = buttons;
    }
    unsigned row = *selection;
    if (pressed & (KEY_UP | KEY_DOWN | KEY_LEFT | KEY_RIGHT))
        *selection ^= 1;
    if (pressed & KEY_B)
        *selection = 1;
    if (row != *selection)
        call_game((uintptr_t)slot(0x96ec4), buttons, 41 + row, 0);
    call_game((uintptr_t)slot(0x96ee4), buttons, 41 + *selection, 0);
    if (pressed & (KEY_A | KEY_B)) {
        call_game((uintptr_t)slot(0x96f20), buttons, 41 + *selection, 0);
        probe_log("GARAGE confirmation %s\n", *selection ? "no" : "yes");
    }
}

static unsigned map_current_event(const uint8_t *menu)
{
    const uintptr_t *events = *(const void *const *)(menu + 0x16c);
    if (events) {
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t *event = (const void *)events[i];
            if (event && event[0x24])
                return i;
        }
    }
    unsigned event = *(const uint32_t *)(menu + 0x150);
    return event < 4 ? event : 0;
}

static unsigned move_map_focus(unsigned selection, unsigned pressed)
{
    static const unsigned up[]    = {0, 1, 0, 1, 1, 1};
    static const unsigned down[]  = {2, 3, 2, 3, 4, 5};
    static const unsigned left[]  = {0, 0, 2, 2, 3, 4};
    static const unsigned right[] = {1, 4, 3, 4, 5, 5};
    if (pressed & KEY_UP)
        return up[selection];
    if (pressed & KEY_DOWN)
        return down[selection];
    if (pressed & KEY_LEFT)
        return left[selection];
    if (pressed & KEY_RIGHT)
        return right[selection];
    return selection;
}

static bool press_car_purchase(const uint8_t *menu)
{
    const uintptr_t *elements = *(const void *const *)(menu + 0x64);
    unsigned count = *(const uint16_t *)(menu + 0x68);
    if (!elements || count > 64)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        const uintptr_t *button = (const void *)elements[i];
        if (!button || button[0] != (uintptr_t)slot(0x1d8f68) || button[0x18 / 4] != 9)
            continue;
        const uint8_t *flags = (const void *)button;
        if (!flags[0x28] || flags[0x27])
            continue;
        /* Dispatch the visible Key's own action so the guest checks ownership and funds. */
        call_game((uintptr_t)slot(0x65dcc), (uintptr_t)button, 0, 0);
        probe_log("GARAGE car-key action\n");
        return true;
    }
    return false;
}

static void dispatch_bet(const uint8_t *menu, unsigned held, unsigned pressed,
                         unsigned *selection)
{
    static bool focused, release_ok;
    uintptr_t *amounts = menu ? *(void *const *)(menu + 0x190) : NULL;
    const uintptr_t *ok = menu ? *(const void *const *)(menu + 0xd4) : NULL;
    if (!amounts || !ok || amounts[0] != (uintptr_t)slot(0x1d94c4) ||
        ok[0] != (uintptr_t)slot(0x1d9270) || ok[0x1c / 4] != 47 ||
        amounts[0x30 / 4] > 3) {
        focused = release_ok = false;
        return;
    }
    unsigned count = amounts[0x30 / 4];
    if ((held & KEY_TOUCH) || touch_down) {
        if (release_ok)
            call_game((uintptr_t)slot(0x87da0), (uintptr_t)ok, 0, 0);
        focused = release_ok = false;
        return;
    }
    if (release_ok) {
        call_game((uintptr_t)slot(0x87dac), (uintptr_t)ok, 0, 0);
        release_ok = false;
        probe_log("GARAGE bet OK row=%u choices=%u\n", *selection, count);
        return;
    }
    if (!focused) {
        unsigned amount = *(const uint32_t *)(menu + 0x1e4);
        *selection = amount < count ? amount : 0;
        focused = true;
    }
    if (count && (pressed & (KEY_UP | KEY_LEFT)))
        *selection = (*selection + count - 1) % count;
    else if (count && (pressed & (KEY_DOWN | KEY_RIGHT)))
        *selection = (*selection + 1) % count;
    if (count) {
        /* The guest reads the stake row on its next update. That update
           runs before the pending OK release, including on a combined input. */
        amounts[0x34 / 4] = *selection;
        amounts[0x38 / 4] = 0;
    }
    if (pressed & KEY_A) {
        call_game((uintptr_t)slot(0x88694), (uintptr_t)ok, 0, 0);
        release_ok = true;
    }
}

/* Read the native category/item list so navigation follows the vehicle's
 * available upgrades, row spacing, and current scroll position. */
static void dispatch_tuning_buttons(const uint8_t *menu, int page, unsigned pressed,
                                   unsigned *selection, bool *focused, bool *restore_focus)
{
    uint8_t *list = *(uint8_t *const *)(menu + (page == GARAGE_TUNING ? 0xf8 : 0xfc));
    if (!list || !list[0x54])
        return;
    const uint8_t *const *rows = *(const void *const *)(list + 0x18);
    unsigned count = *(const uint32_t *)(list + 0x1c);
    int top = *(const int16_t *)(list + 6);
    int height = *(const int16_t *)(list + 10);
    float *scroll = (void *)(list + 0x2c);
    unsigned selectable[64];
    int row_tops[64], content = 0;
    unsigned size = 0;
    if (!rows || !count || count > COUNT(selectable) || height < 35 || !isfinite(*scroll))
        return;
    for (unsigned i = 0; i < count; ++i) {
        if (rows[i] && !(rows[i][0x1d] & 1)) {
            selectable[size] = i;
            row_tops[size++] = content;
        }
        content += rows[i] ? 35 : 15;
    }
    if (!size)
        return;

    unsigned buttons = pressed & (KEY_UP | KEY_DOWN | KEY_A);
    if (!*focused && !buttons)
        return;
    if (!*focused || *selection >= size) {
        *selection = 0;
        while (*selection + 1 < size && row_tops[*selection] + *scroll + 18 < 0)
            ++*selection;
        *focused = true;
    }
    bool up = (buttons & KEY_UP) != 0, down = (buttons & KEY_DOWN) != 0;
    if (up && !down && *selection)
        --*selection;
    if (down && !up && *selection + 1 < size)
        ++*selection;

    int row_top = row_tops[*selection];
    if (buttons || *restore_focus) {
        *restore_focus = false;
        float position = fmaxf(height - (row_top + 35), fminf(-row_top, *scroll));
        *scroll = fminf(0, fmaxf(fminf(0, height - content), position));
        *(float *)(list + 0x30) = 0;
        *(float *)(list + 0x34) = 0;
        *(float *)(list + 0x38) = *scroll;
        *(float *)(list + 0x3c) = 0;
    }

    int center = top + (int)*scroll + row_top + 17;
    if (center >= top && center < top + height)
        render_pause_focus(center * 240 / 320, 12, 5, false);
    if ((pressed & KEY_A) && *(int32_t *)(list + 0x24) <= 0) {
        /* Use the same pending row and confirmation delay as a touch. */
        *(uint32_t *)(list + 0x20) = selectable[*selection];
        *(uint32_t *)(list + 0x24) = 3;
        probe_log("TUNING selected page=%d row=%u\n", page, selectable[*selection]);
    }
}

typedef struct {
    float start, end;
    unsigned frame;
    int target;
} CarouselStep;

static bool step_carousel(const uint8_t *menu, int page, int direction, CarouselStep *step)
{
    enum { STEP_FRAMES = 6 };
    if (!direction && !step->frame)
        return false;

    bool car = page == GARAGE_CAR;
    uint8_t *view = *(uint8_t *const *)(menu + (car ? 0xf0 : 0x1c4));
    if (!view) {
        step->frame = 0;
        return false;
    }
    float *position = (void *)(view + (car ? 0x260 : 0x34));
    int width = car ? 305 : *(const int32_t *)(view + 0x14);
    int origin = car ? 156 : *(const int32_t *)(view + 0x18) - width;
    int limit_lo = car ? *(const int32_t *)(view + 0x254) : 0;
    int limit_hi = car ? *(const int32_t *)(view + 0x258) : 2;
    int32_t *position_pixels = car ? *(int32_t **)(view + 0x25c) : NULL;
    if (!isfinite(*position) || width <= 0 || width > 1024 ||
        limit_lo < 0 || limit_hi > 27 || limit_lo > limit_hi || (car && !position_pixels)) {
        step->frame = 0;
        return false;
    }
    if (direction) {
        float spacing = car ? width : -width;
        int current = step->frame ? step->target : (int)lroundf((*position - origin) / spacing);
        int next = current + direction;
        if (next >= limit_lo && next <= limit_hi) {
            step->start = *position;
            step->end = origin + spacing * next;
            step->target = next;
            step->frame = 1;
            probe_log("CAROUSEL page=%d %d -> %d\n", page, current, next);
        }
    }
    if (!step->frame)
        return direction != 0;

    float t = (float)step->frame / STEP_FRAMES;
    *position = step->start + (step->end - step->start) * t * t * (3 - 2 * t);
    if (car) {
        *position_pixels = -(int32_t)*position;
        *(float *)(view + 0x264) = *position;
        *(float *)(view + 0x268) = 0;
        *(float *)(view + 0x26c) = 0;
        *(float *)(view + 0x270) = 0;
    } else {
        *(float *)(view + 0x38) = *position;
        *(float *)(view + 0x3c) = 0;
        *(float *)(view + 0x40) = 0;
        *(float *)(view + 0x44) = 0;
    }
    step->frame = step->frame == STEP_FRAMES ? 0 : step->frame + 1;
    return true;
}

static bool dispatch_menu_buttons(unsigned state, unsigned held, unsigned pressed)
{
    static unsigned selection, held_y, held_x, settle_until;
    static bool release_pending, arrow_held, map_event_pending, tuning_focused;
    static unsigned arrow_quiet_until;
    static unsigned tuning_category = UINT32_MAX, tuning_item = UINT32_MAX;
    static bool restore_tuning_focus;
    static CarouselStep carousel;
    static int shown = -1;
    bool paused = state == 25 && render_pause_on_bottom();
    if (!paused && state != 9) {
        cancel_pause_hold(&held_y);
        shown = -1;
        tuning_category = tuning_item = UINT32_MAX;
        restore_tuning_focus = false;
        tuning_focused = false;
        release_pending = arrow_held = map_event_pending = false;
        arrow_quiet_until = 0;
        carousel.frame = 0;
        render_pause_focus(0, 0, 0, false);
        return false;
    }

    const uint8_t *menu = current_menu();
    int page = menu ? *(const int *)(menu + 0x7c) : -1;
    bool confirm = paused && (page == PAUSE_RESTART || page == PAUSE_EXIT);
    bool garage_confirm = !paused && (page == GARAGE_RESET || page == GARAGE_BUY_CAR ||
                                      page == GARAGE_BUY_ITEM);
    if (page != shown) {
        cancel_pause_hold(&held_y);
        int previous_page = shown;
        if (!paused && previous_page == GARAGE_TUNING && page == GARAGE_TUNING_ITEMS) {
            tuning_category = tuning_focused ? selection : UINT32_MAX;
            tuning_item = UINT32_MAX;
        } else if (!paused && previous_page == GARAGE_TUNING_ITEMS &&
                   page == GARAGE_BUY_ITEM) {
            tuning_item = tuning_focused ? selection : UINT32_MAX;
        } else if (paused || !tuning_page(page)) {
            tuning_category = tuning_item = UINT32_MAX;
        }
        shown = page;
        restore_tuning_focus = false;
        carousel.frame = 0;
        tuning_focused = false;
        render_pause_focus(0, 0, 0, false);
        selection = !paused && page == GARAGE_MAP ? map_current_event(menu) :
                    (confirm || (!paused && page == GARAGE_RACE)) ? 1 : 0;
        if (!paused && (page == GARAGE_TUNING || page == GARAGE_TUNING_ITEMS)) {
            tuning_focused = true;
            selection = page == GARAGE_TUNING &&
                        (previous_page == GARAGE_TUNING_ITEMS || previous_page == GARAGE_BUY_ITEM)
                        ? tuning_category
                        : page == GARAGE_TUNING_ITEMS && previous_page == GARAGE_BUY_ITEM
                        ? tuning_item : UINT32_MAX;
            restore_tuning_focus = selection != UINT32_MAX;
        }
        release_pending = arrow_held = map_event_pending = false;
        arrow_quiet_until = 0;
        settle_until = game_presents + 3;
        probe_log("%s page=%d\n", paused ? "PAUSE" : "GARAGE", page);
    }

    if (garage_confirm) {
        render_pause_focus(0, 0, 0, false);
        if (game_presents >= settle_until)
            dispatch_confirmation(menu, held, pressed, &selection, page == GARAGE_RESET);
        return false;
    }
    dispatch_confirmation(NULL, held, pressed, &selection, 0);
    if (!paused && page == GARAGE_BET) {
        if (game_presents >= settle_until)
            dispatch_bet(menu, held, pressed, &selection);
        return false;
    }
    dispatch_bet(NULL, held, pressed, &selection);

    static const MenuPoint root_rows[] = {{240,64}, {240,106}, {240,148}, {240,191}, {240,233}, {240,275}};
    static const MenuPoint option_rows[] = {{240,104}, {240,148}, {240,192}, {240,236}};
    static const MenuPoint sound_rows[] = {{240,30}, {240,113}, {240,220}, {240,299}};
    static const MenuPoint confirm_rows[] = {{240,132}, {240,188}};
    static const MenuPoint race_rows[] = {{30,290}, {208,290}, {387,290}};
    static const MenuPoint map_rows[] = {{40,101}, {111,101}, {40,208}, {111,208}, {182,243}, {385,243}};
    static const MenuPoint info_rows[] = {{208,185}, {99,24}};
    static const MenuPoint garage_options[] = {{208,102}, {208,157}, {208,214}, {208,270}, {99,24}};
    static const MenuPoint garage_gameplay[] = {{208,130}, {208,186}, {208,242}, {99,24}};
    static const MenuPoint garage_language[] = {{208,74}, {208,118}, {208,162}, {208,206},
                                                {208,250}, {208,294}, {99,24}};
    static const MenuPoint garage_sound[] = {{208,74}, {208,155}, {208,264}, {99,24}};
    const MenuPoint *rows = NULL;
    unsigned count = 0, tab = COUNT(sidebar);
    if (paused) {
        switch (page) {
        case PAUSE_ROOT: rows = root_rows; count = COUNT(root_rows); break;
        case PAUSE_OPTIONS: rows = option_rows; count = COUNT(option_rows); break;
        case PAUSE_SOUND: rows = sound_rows; count = COUNT(sound_rows); break;
        case PAUSE_RESTART:
        case PAUSE_EXIT: rows = confirm_rows; count = COUNT(confirm_rows); break;
        }
    } else {
        switch (page) {
        case GARAGE_RACE: tab = 0; rows = race_rows; count = COUNT(race_rows); break;
        case GARAGE_CAR: tab = 1; break;
        case GARAGE_MAP: tab = 2; rows = map_rows; count = COUNT(map_rows); break;
        case GARAGE_GIRL: tab = 3; break;
        case GARAGE_INFO: rows = info_rows; count = COUNT(info_rows); break;
        case GARAGE_OPTIONS: rows = garage_options; count = COUNT(garage_options); break;
        case GARAGE_GAMEPLAY: rows = garage_gameplay; count = COUNT(garage_gameplay); break;
        case GARAGE_LANGUAGE: rows = garage_language; count = COUNT(garage_language); break;
        case GARAGE_SOUND: rows = garage_sound; count = COUNT(garage_sound); break;
        }
    }

    if ((held & KEY_TOUCH) || touch_down) {
        tuning_focused = restore_tuning_focus = false;
        cancel_pause_hold(&held_y);
        release_pending = arrow_held = map_event_pending = false;
        arrow_quiet_until = 0;
        carousel.frame = 0;
        render_pause_focus(0, 0, 0, false);
        return false;
    }
    if (game_presents < settle_until)
        return false;
    if (release_pending) {
        emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, true, false);
        held_y = 0;
        release_pending = false;
        if (map_event_pending) {
            selection = 4;
            map_event_pending = false;
        }
        settle_until = game_presents + 4;
        return true;
    }

    MenuPoint shortcut = {0};
    if (tab < COUNT(sidebar) && (pressed & (KEY_L | KEY_R))) {
        if ((pressed & (KEY_L | KEY_R)) == KEY_L)
            shortcut = sidebar[(tab + COUNT(sidebar) - 1) % COUNT(sidebar)];
        else if ((pressed & (KEY_L | KEY_R)) == KEY_R)
            shortcut = sidebar[(tab + 1) % COUNT(sidebar)];
    } else if (!paused && page == GARAGE_NEW_CAR && (pressed & (KEY_A | KEY_B))) {
        return press_unlock_ok(menu);
    } else if (!paused && tuning_page(page) && (pressed & KEY_B)) {
        shortcut = (MenuPoint){99,24};
    } else if (!paused && page == GARAGE_RECORDS && (pressed & (KEY_A | KEY_B))) {
        shortcut = (MenuPoint){99,24};
    } else if (!paused && (page == GARAGE_CAR || page == GARAGE_GIRL)) {
        unsigned arrow_y = page == GARAGE_CAR ? 161 : 195;
        if (page == GARAGE_CAR && (pressed & KEY_A) && !carousel.frame) {
            cancel_pause_hold(&held_y);
            arrow_held = false;
            if (press_car_purchase(menu))
                return true;
            shortcut = (MenuPoint){386,26};
        } else {
            int direction = !!(pressed & KEY_DRIGHT) - !!(pressed & KEY_DLEFT);
            if ((direction || carousel.frame) && arrow_held) {
                cancel_pause_hold(&held_y);
                arrow_held = false;
            }
            if (step_carousel(menu, page, direction, &carousel))
                return false;
            bool left = (held & KEY_CPAD_LEFT) != 0;
            bool right = (held & KEY_CPAD_RIGHT) != 0;
            unsigned arrow_x = left == right ? 0 : left ? 18 : 400;
            if (arrow_held && held_x != arrow_x) {
                if (arrow_x || (left && right))
                    cancel_pause_hold(&held_y);
                else {
                    emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, true, false);
                    held_y = 0;
                }
                arrow_held = false;
                /* Give the guest carousel time to consume the old release. */
                arrow_quiet_until = game_presents + 5;
            }
            if (arrow_x && !arrow_held && game_presents >= arrow_quiet_until) {
                held_x = arrow_x;
                held_y = arrow_y;
                emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, false, true);
                arrow_held = true;
            }
            return false;
        }
    } else if (!paused && page == GARAGE_MAP && (pressed & KEY_B)) {
        shortcut = sidebar[0];
    }
    if (shortcut.y) {
        carousel.frame = 0;
        cancel_pause_hold(&held_y);
        arrow_held = false;
        held_x = shortcut.x;
        held_y = shortcut.y;
        emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, false, true);
        release_pending = true;
        return true;
    }
    if (!paused && (page == GARAGE_TUNING || page == GARAGE_TUNING_ITEMS)) {
        dispatch_tuning_buttons(menu, page, pressed, &selection, &tuning_focused, &restore_tuning_focus);
        return false;
    }
    if (!rows) {
        cancel_pause_hold(&held_y);
        render_pause_focus(0, 0, 0, false);
        return false;
    }

    bool horizontal = confirm || (!paused && (page == GARAGE_RACE || page == GARAGE_MAP));
    unsigned previous = pressed & (KEY_UP | (horizontal ? KEY_LEFT : 0));
    unsigned next = pressed & (KEY_DOWN | (horizontal ? KEY_RIGHT : 0));
    if (!paused && page == GARAGE_MAP)
        selection = move_map_focus(selection, pressed);
    else if (previous && !next)
        selection = (selection + count - 1) % count;
    else if (next && !previous)
        selection = (selection + 1) % count;

    bool back = (pressed & (paused ? KEY_B | KEY_START : KEY_B)) != 0;
    if (!paused && page == GARAGE_RACE)
        back = false;
    if (back)
        selection = paused && page == PAUSE_ROOT ? 0 : count - 1;

    bool sound_page = paused ? page == PAUSE_SOUND : page == GARAGE_SOUND;
    bool slider_row = sound_page && (selection == 1 || selection == 2);
    render_pause_focus(slider_row ? rows[selection].y * 240 / 320 : 0,
                       slider_row ? 37 : 0, 8, !paused);
    MenuPoint desired = slider_row ? (MenuPoint){0} : rows[selection];
    bool already_held = held_y && held_x == desired.x && held_y == desired.y;
    if (!already_held)
        cancel_pause_hold(&held_y);

    if (slider_row) {
        bool left = (pressed & KEY_LEFT) != 0;
        bool right = (pressed & KEY_RIGHT) != 0;
        if (left != right)
            adjust_pause_volume(menu, selection - 1, right ? 5 : -5);
    } else if (already_held && (back || (pressed & KEY_A))) {
        emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, true, false);
        held_y = 0;
        if (!paused && page == GARAGE_MAP && selection < 4)
            selection = 4;
        settle_until = game_presents + 4;
        return true;
    } else if (!already_held) {
        held_x = desired.x;
        held_y = desired.y;
        emit_touch(PAUSE_BUTTON_TOUCH, held_x, held_y, false, true);
        release_pending = back || (pressed & KEY_A);
        map_event_pending = !paused && page == GARAGE_MAP && selection < 4 && release_pending;
    }
    return false;
}

static bool dispatch_continue(unsigned state, unsigned pressed)
{
    static unsigned tap_x, tap_y;
    if (tap_y) {
        emit_touch(0, tap_x, tap_y, true, false);
        tap_y = 0;
        return true;
    }
    if (!(pressed & (KEY_A | KEY_B | KEY_X | KEY_Y | KEY_TOUCH)) || touch_down)
        return false;
    const uint8_t *menu = state == 9 ? current_menu() : NULL;
    if (menu && *(const int *)(menu + 0x7c) == 51) {
        tap_x = 240;
        tap_y = 138;
    } else if (state == 30 || state == 4 || state == 12 || state == 24) {
        tap_x = 240;
        tap_y = 259;
    } else if (state == 11 && (pressed & (KEY_A | KEY_TOUCH)) && race_intro_active()) {
        tap_x = 240;
        tap_y = 240;
    } else if (state == 10) {
        tap_x = 312;
        tap_y = 278;
    } else {
        return false;
    }
    emit_touch(0, tap_x, tap_y, false, true);
    return true;
}

/* Sample on the game worker to serialize input with the guest's frame. */
static void dispatch_touch(void)
{
    hidScanInput();
#ifdef ASPHALT_HARDWARE
    race_sample();
#endif
    if (!intro_skipped || (status_orientation != 3 && status_orientation != 4))
        return;
    unsigned held = hidKeysHeld();
    unsigned pressed = hidKeysDown();
    unsigned state = race_state();
    dispatch_race_buttons(held, pressed);
    if (dispatch_continue(state, pressed))
        return;
    unsigned crop = render_bottom_crop_origin();
    if (dispatch_menu_buttons(state, crop ? held : held & ~KEY_TOUCH, pressed))
        return;
    static unsigned last_crop, last_x, last_y;
    static bool wait_touch_release;
    bool down = (held & KEY_TOUCH) != 0;
    if (crop != last_crop) {
        if (touch_down) {
            emit_touch(0, 0, 0, true, true);
            emit_touch(0, 0, 0, true, false);
            touch_down = false;
        }
        wait_touch_release = down;
        last_crop = crop;
    }
    if (!down)
        wait_touch_release = false;
    if (!crop || wait_touch_release)
        return;
    touchPosition point = last_touch;
    if (down)
        hidTouchRead(&point);
    if (down == touch_down && (!down || (point.px == last_touch.px && point.py == last_touch.py)))
        return;
    if (down) {
        last_x = crop == 20 ? point.px * 347u * 480u / (320u * 400u)
                            : (point.px + crop) * 480u / 400u;
        last_y = point.py * 320u / 240u;
    }
    emit_touch(0, last_x, last_y, touch_down, down);
    touch_down = down;
    last_touch = point;
}

static uintptr_t objc_send(uintptr_t receiver, uintptr_t selector, uintptr_t arg,
                           uint32_t fourth, const uint32_t *guest_stack, uintptr_t caller)
{
    if (receiver == (uintptr_t)&defaults_class && guest_string(selector, "standardUserDefaults"))
        return (uintptr_t)&defaults;
    if (receiver == (uintptr_t)&defaults && arg == (uintptr_t)slot(0x1d9d30) &&
        guest_string(selector, "objectForKey:"))
        return (uintptr_t)&languages;
    if (receiver == (uintptr_t)&languages && !arg && guest_string(selector, "objectAtIndex:"))
        return (uintptr_t)&language;
    if (receiver == (uintptr_t)&language && guest_string(selector, "UTF8String"))
        return (uintptr_t)english;
    if (receiver == (uintptr_t)&application &&
        guest_string(selector, "setIdleTimerDisabled:")) {
        idle_timer_disabled = arg != 0;
        probe_log("OBJC UIApplication setIdleTimerDisabled:%u\n", idle_timer_disabled);
        return 0;
    }
    if (receiver == (uintptr_t)&screen_class && guest_string(selector, "mainScreen"))
        return (uintptr_t)&screen_object;
    if (guest_string(selector, "alloc")) {
        if (receiver == (uintptr_t)&context_class)
            return (uintptr_t)&context;
        if (receiver == (uintptr_t)&window_class)
            return (uintptr_t)&window;
        if (receiver == (uintptr_t)slot(0x1d7694))
            return (uintptr_t)&view;
        if (receiver == (uintptr_t)&string_class)
            return caller == (uintptr_t)slot(0x5d138) ? (uintptr_t)&save_component : (uintptr_t)&movie_path;
        if (receiver == (uintptr_t)slot(0x1d7bc0))
            return (uintptr_t)&movie;
    }
    if (guest_string(selector, "initWithFrame:") &&
        (receiver == (uintptr_t)&window || receiver == (uintptr_t)&view)) {
        if (arg || fourth || guest_stack[0] != 0x43a00000 || guest_stack[1] != 0x43f00000)
            probe_stop("unexpected Darwin CGRect argument");
        if (receiver == (uintptr_t)&window)
            window_ready = true;
        else {
            view_ready = true;
            /* Model the layer object normally created by UIView startup. */
            *slot(0x201488) = (uintptr_t)&layer;
        }
        probe_log("MODEL %s frame 320x480\n", receiver == (uintptr_t)&window ? "UIWindow" : "UIGLView");
        return receiver;
    }
    if (receiver == (uintptr_t)&view && view_ready &&
        guest_string(selector, "setMultipleTouchEnabled:")) {
        view_multitouch = arg != 0;
        return 0;
    }
    if (receiver == (uintptr_t)&window && window_ready &&
        guest_string(selector, "addSubview:") && arg == (uintptr_t)&view && view_ready) {
        view_attached = true;
        return 0;
    }
    if (receiver == (uintptr_t)&window && view_attached &&
        guest_string(selector, "makeKeyAndVisible")) {
        window_visible = true;
        probe_log("MODEL UIWindow key and visible\n");
        return 0;
    }
    if (receiver == (uintptr_t)&device_class && guest_string(selector, "currentDevice"))
        return (uintptr_t)&device;
    if (receiver == (uintptr_t)&device && guest_string(selector, "model"))
        return (uintptr_t)device_model;
    if (receiver == (uintptr_t)&device && guest_string(selector, "systemVersion"))
        return (uintptr_t)device_version;
    if ((receiver == (uintptr_t)device_model || receiver == (uintptr_t)device_version) &&
        guest_string(selector, "cString"))
        return receiver;
    if (receiver == (uintptr_t)&save_component &&
        guest_string(selector, "initWithUTF8String:") && arg == (uintptr_t)slot(0x200ae4) &&
        ((const char *)arg)[0] == '/' && flat_save_name((const char *)arg + 1)) {
        snprintf(save_file, sizeof save_file, "sdmc:/3ds/Asphalt4%s", (const char *)arg);
        return receiver;
    }
    if (receiver == (uintptr_t)&documents_array && guest_string(selector, "objectAtIndex:") && !arg)
        return (uintptr_t)&documents_path;
    if (receiver == (uintptr_t)&documents_path && arg == (uintptr_t)&save_component &&
        guest_string(selector, "stringByAppendingPathComponent:"))
        return (uintptr_t)&save_path;
    if (receiver == (uintptr_t)&save_path && guest_string(selector, "UTF8String"))
        return (uintptr_t)save_file;
    if ((receiver == (uintptr_t)&save_path || receiver == (uintptr_t)&save_component) &&
        guest_string(selector, "release"))
        return 0;
    if (receiver == (uintptr_t)&movie_path && guest_string(selector, "initWithUTF8String:") &&
        guest_string(arg, "asphalt4.mp4"))
        return receiver;
    if (receiver == (uintptr_t)&movie && guest_string(selector, "initWithFile:") &&
        arg == (uintptr_t)&movie_path) {
        probe_log("MODEL deferred movie request asphalt4.mp4 (no playback)\n");
        return receiver;
    }
    if (receiver == (uintptr_t)&layer && guest_string(selector, "setOpaque:")) {
        layer_opaque = arg != 0;
        return 0;
    }
    if (receiver == (uintptr_t)&number_class && guest_string(selector, "numberWithBool:") && !arg)
        return (uintptr_t)&false_number;
    if (receiver == (uintptr_t)&dictionary_class &&
        guest_string(selector, "dictionaryWithObjectsAndKeys:") &&
        arg == (uintptr_t)&false_number && fourth == (uintptr_t)&retained_key &&
        guest_stack[0] == (uintptr_t)&rgba8 && guest_stack[1] == (uintptr_t)&color_key &&
        !guest_stack[2])
        return (uintptr_t)&drawable_dictionary;
    if (receiver == (uintptr_t)&layer && guest_string(selector, "setDrawableProperties:") &&
        arg == (uintptr_t)&drawable_dictionary && layer_opaque) {
        drawable_ready = true;
        probe_log("MODEL CAEAGLLayer opaque, RGBA8, retained backing off\n");
        return 0;
    }
    if (receiver == (uintptr_t)&context && guest_string(selector, "initWithAPI:") && arg == 1 &&
        drawable_ready) {
        context_initialized = true;
        probe_log("REACHED EAGLContext initWithAPI:1 (OpenGL ES 1.x)\n");
        return receiver;
    }
    if (receiver == (uintptr_t)&context_class && guest_string(selector, "setCurrentContext:") &&
        arg == (uintptr_t)&context && context_initialized) {
        context_current = true;
        probe_log("MODEL current EAGL context (no GPU context created)\n");
        return 1;
    }
    if (receiver == (uintptr_t)&context && context_current &&
        guest_string(selector, "renderbufferStorage:fromDrawable:") &&
        fourth == (uintptr_t)&layer)
        return render_drawable_storage(arg);
    if (receiver == (uintptr_t)&context && context_current &&
        guest_string(selector, "presentRenderbuffer:")) {
        enforce_screen_tap();
        unsigned state = race_state();
        bool tuning = game_tuning_active();
        if (render_present(arg, state == 11, state == 9, state == 25, tuning)) {
            if (!lifecycle_hooked) {
                aptHook(&lifecycle_hook, game_lifecycle, NULL);
                lifecycle_hooked = true;
            }
            if (!aptMainLoop()) {
#ifdef ASPHALT_HARDWARE
                test_exited = true;
#endif
                probe_stop("APT requested application close");
            }
            ++game_presents;
            static unsigned profiled_state;
            if (game_presents == 1 || state != profiled_state) {
                profile_checkpoint(game_presents == 1 ? "first_present" : "state", state);
                profiled_state = state;
            }
            music_pump();
            dispatch_touch();
            if (game_presents == 1)
                probe_log("REACHED first natural guest present\n");
            return 1;
        }
        probe_stop("guest present failed");
    }
    if (receiver == (uintptr_t)&movie) {
        if (guest_string(selector, "playMovie")) {
            intro_skipped = true;
            probe_log("INTRO skip requested: model remains in completed playback state\n");
            return 0;
        }
        if (guest_string(selector, "isPlaying") || guest_string(selector, "isPaused") ||
            guest_string(selector, "stopMovie") || guest_string(selector, "freeMovie") ||
            guest_string(selector, "release"))
            return 0;
    }
    if (receiver == (uintptr_t)slot(0x1d78fc) &&
        guest_string(selector, "getSharedInstance")) {
        const double gravity_x = 1.0;
        memcpy(accelerometer + 4, &gravity_x, sizeof gravity_x);
        return (uintptr_t)accelerometer;
    }
    if (receiver == (uintptr_t)&pool_class && on_game_thread &&
        !worker_pool_live && guest_string(selector, "alloc"))
        return (uintptr_t)&worker_pool;
    if (receiver == (uintptr_t)&worker_pool && guest_string(selector, "init")) {
        worker_pool_live = true;
        return receiver;
    }
    if (receiver == (uintptr_t)&worker_pool && worker_pool_live && guest_string(selector, "release")) {
        worker_pool_live = false;
        return 0;
    }
    if (receiver == (uintptr_t)&application && guest_string(selector, "setStatusBarOrientation:") &&
        arg >= 1 && arg <= 4) {
        status_orientation = (unsigned)arg;
        probe_log("MODEL requested status orientation %u\n", status_orientation);
        return 0;
    }
    if (receiver == (uintptr_t)&pool_class && !pool_live &&
        guest_string(selector, "new")) {
        pool_live = true;
        probe_log("OBJC NSAutoreleasePool new\n");
        return (uintptr_t)&pool_object;
    }
    if (receiver == (uintptr_t)&pool_object && pool_live &&
        guest_string(selector, "release")) {
        pool_live = false;
        probe_log("OBJC NSAutoreleasePool release\n");
        return 0;
    }
    uintptr_t begin = (uintptr_t)image;
    if (selector >= begin + 0x1000 && selector <= begin + IMAGE_BYTES - 64)
        probe_log("UNRESOLVED selector %.63s receiver=%08lx\n", (const char *)selector,
                 (unsigned long)receiver);
    probe_log("OBJC raw receiver=%08lx selector=%08lx guest-return=%08lx\n", (unsigned long)receiver, (unsigned long)selector, (unsigned long)(caller - (uintptr_t)image));
    probe_stop("unimplemented Objective-C receiver or selector");
    return 0;
}

static void objc_send_stret(float result[4], uintptr_t receiver, uintptr_t selector)
{
    if ((receiver != (uintptr_t)&screen_object && receiver != (uintptr_t)&layer) ||
        !guest_string(selector, "bounds"))
        probe_stop("unimplemented Objective-C struct return");
    const float bounds[] = {0, 0, 320, 480};
    memcpy(result, bounds, sizeof bounds);
    probe_log("OBJC bounds {0,0,320,480} through Darwin stret\n");
}

static void game_worker(void *unused)
{
    (void)unused;
    on_game_thread = true;
    if (!setjmp(thread_stop)) {
        probe_log("ENTER original game thread at 0x%08lx\n",
                 (unsigned long)(thread_entry - (uintptr_t)image));
        call_game(thread_entry, thread_arg, 0, 0);
        probe_log("ERROR game thread returned before its startup checkpoint\n");
    }
    if (lifecycle_hooked) {
        aptUnhook(&lifecycle_hook);
        lifecycle_hooked = false;
    }
    on_game_thread = false;
}

static uintptr_t cf_main_bundle(void)
{
    if (!on_game_thread)
        probe_stop("unexpected bundle call outside game thread");
    probe_log("REACHED CFBundleGetMainBundle from original game thread\n");
    return (uintptr_t)&bundle;
}

static uintptr_t cf_bundle_url(uintptr_t object)
{
    if (object != (uintptr_t)&bundle || url_live)
        probe_stop("unexpected bundle URL request");
    url_live = true;
    return (uintptr_t)&bundle_url;
}

static uintptr_t cf_url_path(uintptr_t object, unsigned style)
{
    if (object != (uintptr_t)&bundle_url || !url_live || path_live || style != 0)
        probe_stop("unexpected URL path request");
    path_live = true;
    return (uintptr_t)&path_string;
}

static unsigned cf_string_copy(uintptr_t object, char *dest, unsigned cap, unsigned encoding)
{
    if (object != (uintptr_t)&path_string || !path_live || encoding != 0x600)
        probe_stop("unexpected CFString conversion");
    if (cap < sizeof(bundle_path))
        return 0;
    memcpy(dest, bundle_path, sizeof(bundle_path));
    return 1;
}

static void cf_release(uintptr_t object)
{
    if (object == (uintptr_t)&bundle_url && url_live)
        url_live = false;
    else if (object == (uintptr_t)&path_string && path_live)
        path_live = false;
    else
        probe_stop("unexpected CFRelease target");
}

static int change_directory(const char *path)
{
    if (strcmp(path, "sdmc:/3ds/Asphalt4"))
        probe_stop("unexpected bundle parent path");
    int result = chdir(path);
    if (result)
        probe_stop("bundle parent chdir failed");
    probe_log("REACHED bundle parent chdir\n");
    return 0;
}

_Noreturn void probe_render_checkpoint(void)
{
    if (!on_game_thread || !context_current)
        probe_stop("render helpers requested outside original game thread");
    probe_log("ENTER original OGLRefresh3D diagnostic call\n");
    call_game((uintptr_t)image + GAME_CLEAR_HELPER, 0, 0, 0);
    /* Bounded synthetic Lib3DGL and singleton state for the original immediate
     * sprite routine. The guest builds the client arrays and submits the draw. */
    static uint32_t object[10], singleton[2], child[2];
    static uint32_t dimensions[0x308c / 4];
    static int16_t positions[0x9c40 / 2];
    static uint8_t colors[0x9c40];
    static float uv_store[0x13880 / 4];
    static uint32_t texture_slots[0x2710 / 4];
    static uint16_t indices[4];
    uint8_t rgba[16 * 16 * 4];
    for (unsigned y = 0; y < 16; ++y) {
        for (unsigned x = 0; x < 16; ++x) {
            uint8_t *pixel = rgba + 4 * (16 * y + x);
            pixel[0] = x < 8 ? 255 : 0;
            pixel[1] = y < 8 ? 255 : 0;
            pixel[2] = x >= 8 && y >= 8 ? 255 : 0;
            pixel[3] = 255;
        }
    }
    unsigned texture = 0;
    uintptr_t upload[8] = {(uintptr_t)&texture, 16, 16, (uintptr_t)rgba,
                            0x1908, 0x1908, 0x1401, 0};
    probe_log("ENTER original CreateGLTexture with 16x16 RGBA fixture\n");
    call_game_words((uintptr_t)image + GAME_UPLOAD_HELPER, upload);
    if (!texture)
        probe_stop("original texture uploader did not return a texture");
    object[1] = (uintptr_t)positions;
    object[2] = (uintptr_t)colors;
    object[3] = (uintptr_t)uv_store;
    object[4] = (uintptr_t)texture_slots;
    object[7] = (uintptr_t)indices;
    object[9] = UINT32_MAX;
    singleton[1] = (uintptr_t)child;
    child[1] = (uintptr_t)dimensions;
    dimensions[0x3084 / 4] = 320;
    dimensions[0x3088 / 4] = 480;
    *slot(0xfa230) = (uintptr_t)singleton;
    const float uv[4] = {0, 0, 1, 1};
    uintptr_t quad[8] = {(uintptr_t)object, 64, 96, 192, 288, texture, (uintptr_t)uv, 0};
    probe_log("ENTER original paint2DModuleImmediateMode with fixture state\n");
    call_game_words((uintptr_t)image + GAME_QUAD_HELPER, quad);
    /* The first byte read by UIViewEndRender must be in mapped DATA. */
    if (*slot(0xfa008) != (uintptr_t)slot(0x1d7418))
        probe_stop("UIViewEndRender local data pointer is not rebased");
    probe_log("PASS UIViewEndRender local data pointer\n");
    probe_log("ENTER original UIViewEndRender diagnostic call\n");
    call_game((uintptr_t)image + GAME_PRESENT_HELPER, 0, 0, 0);
    probe_stop("original present helper returned without presenting");
}

static int start_game_thread(uintptr_t out, uintptr_t attributes, uintptr_t entry, uintptr_t arg)
{
    if (out != (uintptr_t)slot(0x201074) || entry != (uintptr_t)slot(0x5d1d4) ||
        attributes || arg || !window_visible || !view_multitouch || !idle_timer_disabled ||
        delegate_object[1] != (uintptr_t)&window || delegate_object[2] != (uintptr_t)&view)
        probe_stop("unexpected pthread_create arguments or delegate state");
    probe_log("REACHED pthread_create, validated window and view state\n");
    thread_entry = entry;
    thread_arg = arg;
    Thread worker = threadCreate(game_worker, NULL, 64 * 1024, 0x30, -2, false);
    if (!worker)
        probe_stop("3DS game worker creation failed");
    Result joined = threadJoin(worker, U64_MAX);
    if (R_FAILED(joined))
        probe_stop("3DS game worker join failed");
    threadFree(worker);
    probe_stop("game worker checkpoint finished");
    return 0;
}

static int ui_application_main(int argc, char **argv, uintptr_t principal, uintptr_t delegate)
{
    if (delegate != (uintptr_t)slot(0x1d9cd0) ||
        slot(0x1d9cd0)[0] != (uintptr_t)&cf_string_class ||
        slot(0x1d9cd0)[3] != 8 || !guest_string(slot(0x1d9cd0)[2], "GLoftApp") ||
        argc != 1 || !argv || !argv[0] || principal || !pool_live)
        probe_stop("unexpected UIApplicationMain arguments");
    probe_log("REACHED UIApplicationMain argc=%d delegate=GLoftApp principal=nil\n", argc);
    probe_log("ENTER original delegate at 0x%08lx\n", (unsigned long)GAME_DELEGATE);
    call_game((uintptr_t)image + GAME_DELEGATE, (uintptr_t)&delegate_object,
              (uintptr_t)(image + GAME_DELEGATE_SELECTOR), (uintptr_t)&application);
    probe_stop("delegate returned before game thread creation");
    return 0;
}

static bool load_image(void)
{
    FILE *game = fopen("sdmc:/3ds/Asphalt4/ASPHALT4", "rb");
    if (!game) {
        probe_log("ERROR input executable missing\n");
        return false;
    }
    uint8_t *file = malloc(EXPECTED_SIZE);
    bool read_ok = file && fread(file, 1, EXPECTED_SIZE, game) == EXPECTED_SIZE &&
                   fgetc(game) == EOF && !ferror(game);
    fclose(game);
    if (!read_ok) {
        free(file);
        probe_log("ERROR input read or size mismatch\n");
        return false;
    }
    uint32_t fnv = 2166136261u;
    for (size_t i = 0; i < EXPECTED_SIZE; ++i)
        fnv = (fnv ^ file[i]) * 16777619u;
    if (fnv != EXPECTED_FNV) {
        free(file);
        probe_log("ERROR input checksum mismatch\n");
        return false;
    }

    memset(image, 0, TOTAL);
    for (size_t i = 0; i < COUNT(segments); ++i) {
        const uint32_t *s = segments[i];
        memcpy(image + s[0], file + s[2], s[3]);
        probe_log("MAP vm=0x%08lx bytes=0x%lx file=0x%lx\n",
                 (unsigned long)s[0], (unsigned long)s[1], (unsigned long)s[3]);
    }
    free(file);
    for (size_t i = 0; i < COUNT(relocations); ++i) {
        uint32_t *address = slot(relocations[i][0]);
        if (*address != relocations[i][1]) {
            probe_log("ERROR rebase source mismatch at 0x%08lx\n",
                     (unsigned long)relocations[i][0]);
            return false;
        }
        *address += (uint32_t)(uintptr_t)image;
    }
    probe_log("REBASE %u startup/stub slots\n", (unsigned)COUNT(relocations));
    return true;
}

static int guest_timeofday(int32_t out[2], const void *zone)
{
    struct timeval now;
    if (!out || zone || gettimeofday(&now, NULL) != 0 ||
        now.tv_sec < INT32_MIN || now.tv_sec > INT32_MAX)
        probe_stop("Darwin timeval request unsupported");
    int64_t elapsed_us = (int64_t)now.tv_sec * 1000000 + now.tv_usec -
                         (int64_t)suspended_ms * 1000;
    out[0] = (int32_t)(elapsed_us / 1000000);
    out[1] = (int32_t)(elapsed_us % 1000000);
    return 0;
}

static void *guest_audio_device(const char *name)
{
    (void)name;
    probe_log("AUDIO no output device available in feasibility build\n");
    return NULL;
}

static int guest_al_error(void)
{
    /* A failed ALC device open does not set an AL context error. */
    return 0;
}

static int guest_audio_queue_parameter(const void *queue, unsigned parameter, unsigned value)
{
    (void)queue;
    (void)parameter;
    (void)value;
    return -50; /* No AudioQueue exists in the feasibility build. */
}

static float __attribute__((pcs("aapcs"))) guest_atan2f(float y, float x)
{
    return atan2f(y, x);
}

static double __attribute__((pcs("aapcs"))) guest_atan2(double y, double x)
{
    return atan2(y, x);
}

static double __attribute__((pcs("aapcs"))) guest_cos(double x)
{
    return cos(x);
}

static double __attribute__((pcs("aapcs"))) guest_sin(double x)
{
    return sin(x);
}

static int32_t guest_divide(int32_t numerator, int32_t denominator)
{
    if (!denominator || (numerator == INT32_MIN && denominator == -1))
        probe_stop("invalid guest signed division");
    return numerator / denominator;
}

static uint32_t guest_unsigned_remainder(uint32_t numerator, uint32_t denominator)
{
    if (!denominator)
        probe_stop("invalid guest unsigned remainder");
    return numerator % denominator;
}

static int32_t guest_signed_remainder(int32_t numerator, int32_t denominator)
{
    if (!denominator)
        probe_stop("invalid guest signed remainder");
    return denominator == -1 ? 0 : numerator % denominator;
}

static uint32_t guest_unsigned_divide(uint32_t numerator, uint32_t denominator)
{
    if (!denominator)
        probe_stop("invalid guest unsigned division");
    return numerator / denominator;
}

/* qsort's comparator crosses back into the Darwin ARM ABI. */
static uintptr_t sort_comparator;

static int compare_guest_items(const void *left, const void *right)
{
    return call_game(sort_comparator, (uintptr_t)left, (uintptr_t)right, 0);
}

static void guest_qsort(void *base, size_t count, size_t size, uintptr_t comparator)
{
    if (!on_game_thread || !base || !size || !comparator)
        probe_stop("unsupported guest qsort request");
    uintptr_t previous = sort_comparator;
    sort_comparator = comparator;
    qsort(base, count, size, compare_guest_items);
    sort_comparator = previous;
}

/* Darwin libstdc++ stores next and previous pointers at offsets 0 and 4. */
typedef struct GuestListNode {
    struct GuestListNode *next, *previous;
} GuestListNode;

static void guest_list_hook(GuestListNode *node, GuestListNode *position)
{
    node->next = position;
    node->previous = position->previous;
    position->previous->next = node;
    position->previous = node;
}

static void guest_list_unhook(GuestListNode *node)
{
    node->previous->next = node->next;
    node->next->previous = node->previous;
}

static void *guest_new(size_t bytes, uintptr_t caller)
{
    if (caller != (uintptr_t)slot(0x2e40))
        probe_log("NEW %u bytes from guest return %08lx\n", (unsigned)bytes,
                  (unsigned long)(caller - (uintptr_t)image));
    void *result = malloc(bytes ? bytes : 1);
    if (!result)
        probe_stop("guest allocation failed");
    return result;
}

/* Host locks are keyed by the address of the guest's opaque mutex. */
static struct { const void *guest; LightLock host; } guest_mutexes[64];

static LightLock *mutex_lookup(const void *guest)
{
    for (size_t i = 0; i < COUNT(guest_mutexes); ++i)
        if (guest && guest_mutexes[i].guest == guest)
            return &guest_mutexes[i].host;
    probe_stop("uninitialized guest mutex");
}

static int guest_mutex_init(const void *guest, const void *attr)
{
    probe_log("Darwin default mutex init\n");
    if (!guest || attr)
        probe_stop("unsupported Darwin mutex initialization");
    for (size_t i = 0; i < COUNT(guest_mutexes); ++i)
        if (guest_mutexes[i].guest == guest) {
            if (LightLock_TryLock(&guest_mutexes[i].host) != 0)
                probe_stop("guest reinitialized a busy mutex");
            LightLock_Unlock(&guest_mutexes[i].host);
            return 0;
        }
    for (size_t i = 0; i < COUNT(guest_mutexes); ++i) {
        if (!guest_mutexes[i].guest) {
            LightLock_Init(&guest_mutexes[i].host);
            guest_mutexes[i].guest = guest;
            return 0;
        }
    }
    probe_stop("guest mutex table full");
}

static int guest_mutex_lock(const void *guest)
{
    LightLock_Lock(mutex_lookup(guest));
    return 0;
}

static int guest_mutex_unlock(const void *guest)
{
    LightLock_Unlock(mutex_lookup(guest));
    return 0;
}

static int guest_run_loop(uintptr_t mode, uint32_t seconds_low, uint32_t seconds_high,
                          unsigned return_after_source)
{
    if (mode != (uintptr_t)&run_loop_mode || seconds_low != 0xd2f1a9fc ||
        seconds_high != 0x3f50624d || return_after_source)
        probe_stop("unsupported guest run loop request");
    svcSleepThread(1000000);
    return 3; /* kCFRunLoopRunTimedOut */
}

static bool loading_language;

static char *guest_strstr(const char *text, const char *needle)
{
    if (!text || !needle)
        probe_stop("null guest substring argument");
    if (!strcmp(needle, "user")) {
        size_t length = strlen(text);
        loading_language = !strncasecmp(text, "game\\lang", 9) &&
                           (length == 13 || length == 15) &&
                           !strcasecmp(text + length - 4, ".txt");
        render_asset_request(text);
        probe_log("GAME file request %.180s\n", text);
    }
    return strstr(text, needle);
}

/* The Darwin binary accesses the old 12-byte libstdc++ COW header directly. */
typedef struct { uint32_t size, capacity; int32_t refs; char bytes[]; } CowRep;
static uint32_t empty_cow[4];
static char cow_terminal;
_Static_assert(sizeof(CowRep) == 12, "COW data ABI");

static void guest_cow_destroy(CowRep *rep)
{
    if ((void *)rep != empty_cow)
        free(rep);
}

static void guest_cow_reserve(char **object, uint32_t capacity)
{
    CowRep *old = (void *)(*object - sizeof(CowRep));
    if (old->size > old->capacity || old->size > 4096 || capacity > 4096 || old->refs > 0)
        probe_stop("unsupported COW string reserve");
    if (capacity < old->size)
        capacity = old->size;
    CowRep *replacement = malloc(sizeof *replacement + capacity + 1);
    if (!replacement)
        probe_stop("COW allocation failed");
    replacement->size = old->size;
    replacement->capacity = capacity;
    replacement->refs = 0;
    memcpy(replacement->bytes, old->bytes, old->size + 1);
    guest_cow_destroy(old);
    *object = replacement->bytes;
}

static char **guest_cow_append(char **object, const char *data, uint32_t len)
{
    CowRep *old = (void *)(*object - sizeof(CowRep));
    uint32_t previous = old->size;
    if (!data || previous > 4096 || len > 4096 - previous)
        probe_stop("unsupported COW string append");
    char saved[4096];
    memcpy(saved, data, len);
    guest_cow_reserve(object, previous + len);
    CowRep *rep = (void *)(*object - sizeof(CowRep));
    memcpy(rep->bytes + previous, saved, len);
    rep->size = previous + len;
    rep->bytes[rep->size] = 0;
    return object;
}

static void guest_cow_construct(char **object, const char *text)
{
    if (!object || !text)
        probe_stop("invalid guest string construction");
    size_t length = strnlen(text, 4097);
    if (length > 4096)
        probe_stop("guest string exceeds supported capacity");
    *object = (char *)empty_cow + sizeof(CowRep);
    if (length)
        guest_cow_append(object, text, length);
}

static void guest_cow_copy(char **object, char *const *source)
{
    if (!source)
        probe_stop("invalid guest string copy");
    guest_cow_construct(object, *source);
}

static int guest_sprintf(char *out, const char *fmt, uintptr_t a, uintptr_t b,
                         const uintptr_t *guest_stack, uintptr_t caller)
{
    (void)guest_stack;
    if (guest_string((uintptr_t)fmt, "%03d")) {
        /* The pinned guest uses a stack buffer of at least 12 bytes here. */
        return snprintf(out, 12, "%03d", (int)a);
    }
    if (out == (char *)slot(0x200ae4) && guest_string((uintptr_t)fmt, "%s%s"))
        return snprintf(out, 128, "%s%s", (const char *)a, (const char *)b);
    if (out == (char *)slot(0x200ae4) && guest_string((uintptr_t)fmt, "/%s") &&
        flat_save_name((const char *)a))
        return snprintf(out, 128, "/%s", (const char *)a);
    if (out == (char *)slot(0x200ae4) && guest_string((uintptr_t)fmt, "%s") &&
        a == (uintptr_t)save_file)
        return snprintf(out, 128, "%s", save_file);
    if (guest_string((uintptr_t)fmt, "wheelfile%d"))
        return snprintf(out, 32, "wheelfile%d", (int)a);
    if (guest_string((uintptr_t)fmt, "palette%d"))
        return snprintf(out, 32, "palette%d", (int)a);
    if (guest_string((uintptr_t)fmt, "Cars\\%s.%02d.p"))
        return snprintf(out, 32, "Cars\\%s.%02d.p", (const char *)a, (int)b);
    if (guest_string((uintptr_t)fmt, "Cars\\%s_t%d.obj"))
        return snprintf(out, 32, "Cars\\%s_t%d.obj", (const char *)a, (int)b);
    if (a == (uintptr_t)english && guest_string((uintptr_t)fmt, "%s")) {
        memcpy(out, english, sizeof english);
        return sizeof english - 1;
    }
    if (guest_string((uintptr_t)fmt, "%d"))
        return snprintf(out, 12, "%d", (int)a);
    if (guest_string((uintptr_t)fmt, "cars\\%s.cfg") && flat_save_name((const char *)a) && strlen((const char *)a) <= 22)
        return snprintf(out, 32, "cars\\%s.cfg", (const char *)a);
    if (guest_string((uintptr_t)fmt, "Cars\\%s%d.rle")) {
        /* Both wheel loaders format into 64-byte stack buffers. */
        uintptr_t offset = caller - (uintptr_t)image;
        size_t capacity = offset == 0x34f4 || offset == 0x45b4 ? 64 : 32;
        return snprintf(out, capacity, "Cars\\%s%d.rle", (const char *)a, (int)b);
    }
    if (guest_string((uintptr_t)fmt, "%s%02d.obj"))
        return snprintf(out, 32, "%s%02d.obj", (const char *)a, (int)b);
    if (guest_string((uintptr_t)fmt, "%c"))
        return snprintf(out, 2, "%c", (int)a);
    if (a <= 99 && guest_string((uintptr_t)fmt, "tracks\\track%02d\\"))
        return snprintf(out, 32, "tracks\\track%02d\\", (int)a);
    const char *const track_formats[] = {
        "tracks\\track%02d\\track%02d.trk", "tracks\\track%02d\\track%02d.cfg",
        "tracks\\track%02d\\track%02dr.trk", "tracks\\track%02d\\track%02dr.cfg",
        "tracks\\track%02d\\track%02d.bg",
    };
    for (unsigned i = 0; i < COUNT(track_formats); ++i)
        if (a <= 99 && b <= 99 && guest_string((uintptr_t)fmt, track_formats[i]))
            return snprintf(out, 32, track_formats[i], (int)a, (int)b);
    const char *const low_detail_formats[] = {
        "Cars\\%s.%02dn.p", "Cars\\%s_l.%02d.p", "Cars\\%s_l.%02dn.p",
    };
    for (unsigned i = 0; i < COUNT(low_detail_formats); ++i)
        if (guest_string((uintptr_t)fmt, low_detail_formats[i]))
            return snprintf(out, 32, low_detail_formats[i], (const char *)a, (int)b);
    uintptr_t offset = (uintptr_t)fmt - (uintptr_t)image;
    if (offset >= 0x1000 && offset < IMAGE_BYTES) {
        unsigned limit = IMAGE_BYTES - offset;
        probe_log("UNRESOLVED sprintf format %.*s from guest return 0x%08lx\n",
                  limit < 120 ? (int)limit : 120, fmt,
                  (unsigned long)(caller - (uintptr_t)image));
    } else {
        probe_log("UNRESOLVED sprintf format address 0x%08lx from guest return 0x%08lx\n",
                  (unsigned long)(uintptr_t)fmt, (unsigned long)(caller - (uintptr_t)image));
    }
    probe_stop("unsupported Darwin variadic format");
}

enum { ARCHIVE_WINDOW = 8 * 1024, ARCHIVE_WINDOWS = 4, ARCHIVE_CACHE_LIMIT = 24 };
static unsigned cached_archives;

#ifdef __LARGE64_FILES
typedef _fpos64_t ArchiveOffset;
#else
typedef fpos_t ArchiveOffset;
#endif

typedef struct {
    long start;
    size_t used;
    uint8_t data[ARCHIVE_WINDOW];
} ArchiveWindow;

typedef struct {
    FILE *backing;
    long size, position;
    unsigned next_window;
    ArchiveWindow windows[ARCHIVE_WINDOWS];
} ArchiveReader;

static int archive_read(void *cookie, char *out, _READ_WRITE_BUFSIZE_TYPE requested)
{
    ArchiveReader *reader = cookie;
    size_t remaining = requested;
    size_t copied = 0;
    while (remaining && reader->position < reader->size) {
        long start = reader->position & ~(long)(ARCHIVE_WINDOW - 1);
        ArchiveWindow *window = NULL;
        for (unsigned i = 0; i < ARCHIVE_WINDOWS; ++i) {
            if (reader->windows[i].used && reader->windows[i].start == start) {
                window = &reader->windows[i];
                break;
            }
        }
        if (!window) {
            window = &reader->windows[reader->next_window];
            reader->next_window = (reader->next_window + 1) % ARCHIVE_WINDOWS;
            uint64_t tick = svcGetSystemTick();
            window->start = start;
            window->used = 0;
            if (fseek(reader->backing, start, SEEK_SET) == 0)
                window->used = fread(window->data, 1, sizeof window->data, reader->backing);
            profile_work(PROFILE_ARCHIVE_REFILL, svcGetSystemTick() - tick, window->used);
        }
        size_t offset = (size_t)(reader->position - start);
        if (offset >= window->used) {
            errno = EIO;
            return copied ? (int)copied : -1;
        }
        size_t available = window->used - offset;
        size_t take = remaining < available ? remaining : available;
        memcpy(out + copied, window->data + offset, take);
        reader->position += take;
        copied += take;
        remaining -= take;
    }
    return (int)copied;
}

static ArchiveOffset archive_seek(void *cookie, ArchiveOffset offset, int origin)
{
    ArchiveReader *reader = cookie;
    long base = 0;
    switch (origin) {
    case SEEK_SET: break;
    case SEEK_CUR: base = reader->position; break;
    case SEEK_END: base = reader->size; break;
    default: errno = EINVAL; return -1;
    }
    if (offset < -(ArchiveOffset)base || offset > LONG_MAX - base) {
        errno = EINVAL;
        return -1;
    }
    reader->position = base + offset;
    return reader->position;
}

static int archive_close(void *cookie)
{
    ArchiveReader *reader = cookie;
    int result = fclose(reader->backing);
    free(reader);
    --cached_archives;
    return result;
}

static FILE *archive_buffered(FILE *file, const char *path, const char *mode)
{
    const char *suffix = strrchr(path, '.');
    if (archive_cache_disabled || !file || strcmp(mode, "rb") ||
        !suffix || strcasecmp(suffix, ".bar") || cached_archives == ARCHIVE_CACHE_LIMIT ||
        race_state() != 10)
        return file;
    struct stat info;
    if (fstat(fileno(file), &info) != 0 || info.st_size <= 0 || info.st_size > LONG_MAX)
        return file;
    ArchiveReader *reader = calloc(1, sizeof *reader);
    if (!reader)
        return file;
    reader->backing = file;
    reader->size = (long)info.st_size;
    FILE *stream = funopen(reader, archive_read, NULL, archive_seek, archive_close);
    if (!stream) {
        free(reader);
        return file;
    }
    ++cached_archives;
    return stream;
}

static FILE *guest_fopen(const char *path, const char *mode)
{
    if (!path || !mode)
        probe_stop("null guest fopen argument");
    char local[512];
    size_t count = strnlen(path, sizeof local);
    if (count == sizeof local || strstr(path, ".."))
        probe_stop("unsupported guest file path");
    for (size_t i = 0; i <= count; ++i)
        local[i] = path[i] == '\\' ? '/' : path[i];
    if (local[0] == '/' || (strchr(local, ':') &&
        strncmp(local, "sdmc:/3ds/Asphalt4/",
                sizeof("sdmc:/3ds/Asphalt4/") - 1)))
        probe_stop("guest request outside staged bundle");
    uint64_t start = svcGetSystemTick();
    FILE *file = archive_buffered(fopen(local, mode), local, mode);
    profile_work(PROFILE_OPEN, svcGetSystemTick() - start, 0);
    probe_log("ASSET fopen %s mode=%s %s\n", local, mode, file ? "OK" : "MISS");
    return file;
}

static size_t guest_fread(void *buffer, size_t size, size_t count, FILE *file)
{
    uint64_t start = svcGetSystemTick();
    size_t read = fread(buffer, size, count, file);
    profile_work(PROFILE_READ, svcGetSystemTick() - start, (uint64_t)read * size);
    return read;
}

static int guest_fseek(FILE *file, long offset, int origin)
{
    uint64_t start = svcGetSystemTick();
    int result = fseek(file, offset, origin);
    profile_work(PROFILE_SEEK, svcGetSystemTick() - start, 0);
    return result;
}

static void guest_save_path(const char *path, char out[128])
{
    const char prefix[] = "sdmc:/3ds/Asphalt4/";
    if (path && !strncmp(path, prefix, sizeof prefix - 1))
        path += sizeof prefix - 1;
    if (!flat_save_name(path))
        probe_stop("file operation outside the save directory");
    snprintf(out, 128, "%s%s", prefix, path);
}

static int guest_remove(const char *path)
{
    char local[128];
    guest_save_path(path, local);
    return remove(local);
}

static int guest_rename(const char *from, const char *to)
{
    char source[128], destination[128];
    guest_save_path(from, source);
    guest_save_path(to, destination);
    return rename(source, destination);
}

static int guest_exchange_add(int *address, int delta)
{
    return __atomic_fetch_add(address, delta, __ATOMIC_RELAXED);
}

/* Both 32-bit libstdc++ tree nodes use color, parent, left and right
 * at offsets 0, 4, 8 and 12. These routines use only that node base. */
extern void host_rb_insert(bool, void *, void *, void *)
    __asm__("_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_");
extern void *host_rb_increment(void *) __asm__("_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base");
extern void *host_rb_decrement(void *) __asm__("_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base");

static int guest_uncompress(void *workspace, unsigned char *dest, uint32_t *length,
                            const unsigned char *source, const uintptr_t *stack)
{
    (void)workspace;
    if (!dest || !length || !source || *length > 32u * 1024u * 1024u ||
        stack[0] > 32u * 1024u * 1024u)
        probe_stop("invalid archive decompression request");
    unsigned long actual = *length;
    uint64_t start = svcGetSystemTick();
    int status = uncompress(dest, &actual, source, stack[0]);
    profile_work(PROFILE_INFLATE, svcGetSystemTick() - start, actual);
    probe_log("ASSET inflate %u -> %lu bytes, status=%d\n", (unsigned)stack[0], actual, status);
    if (status != Z_OK)
        probe_stop("archive decompression did not complete");
    if (loading_language) {
        /* All supported language tables use entry 760 for the IGP caption. */
        loading_language = false;
        uint32_t count = 0, offset = 0, next = 0;
        if (actual >= 4)
            memcpy(&count, dest, sizeof count);
        if (count == 784 && actual >= 4u * (count + 1)) {
            memcpy(&offset, dest + 4u * (760 + 1), sizeof offset);
            memcpy(&next, dest + 4u * (761 + 1), sizeof next);
            if (offset >= 4u * (count + 1) && next <= actual &&
                offset <= next && next - offset >= 4) {
                /* The guest UTF-16 copier reads past an empty string's first
                 * code unit. Give it one invisible glyph and a terminator. */
                const uint16_t blank[] = {0x20, 0};
                memcpy(dest + offset, blank, sizeof blank);
                probe_log("MENU suppressed localized promotion caption\n");
            }
        }
    }
    *length = (uint32_t)actual;
    return status;
}

static void install_archive_inflate(void)
{
    uint32_t *stub = slot(0x5b10c);
    if (stub[0] != 0xe92d40b0 || stub[1] != 0xe28d7008)
        abort();
    stub[0] = 0xe59fc000;
    stub[1] = 0xe59ff000;
    stub[2] = (uintptr_t)guest_uncompress;
    stub[3] = (uintptr_t)bridge_stack;
}

static void install_audio_hooks(void)
{
    /* Preserve the restored build’s in-memory WAV input and effect semantics. */
    const struct { uint32_t address, first, second; uintptr_t target; } hooks[] = {
        {0x5ce24, 0xe92d40b0, 0xe28d7008, (uintptr_t)effects_load},
        {0x61c6c, 0xe92d40f0, 0xe28d700c, (uintptr_t)effects_initialize},
        {0x6207c, 0xe59f3220, 0xe92d40f0, (uintptr_t)effects_teardown},
        {0x6136c, 0xe59f30f4, 0xe92d40f0, (uintptr_t)effects_start},
        {0x61480, 0xe59f3088, 0xe92d4090, (uintptr_t)effects_stop},
        {0x6151c, 0xe92d4080, 0xe28d7000, (uintptr_t)effects_playing},
        {0x615b4, 0xe59f3070, 0xe92d4080, (uintptr_t)effects_pitch},
        {0x61634, 0xe59f30c8, 0xe92d40f0, (uintptr_t)effects_volume},
        {0x6197c, 0xe59f3080, 0xe92d4080, (uintptr_t)effects_level},
        {0x622b8, 0xe92d40f0, 0xe28d700c, (uintptr_t)music_load},
        {0x611f4, 0xe59f005c, 0xe92d40b0, (uintptr_t)music_start},
        {0x61264, 0xe6ef2070, 0xe59f003c, (uintptr_t)music_stop},
        {0x612b4, 0xe92d4080, 0xe28d7000, (uintptr_t)music_playing},
        {0x61710, 0xe92d40f0, 0xe28d700c, (uintptr_t)music_unload},
        {0x61308, 0xee070a10, 0xe59f0038, (uintptr_t)music_volume},
        {0x61864, 0xe92d40f0, 0xee070a10, (uintptr_t)effects_master_volume},
    };
    for (unsigned i = 0; i < COUNT(hooks); ++i) {
        uint32_t *entry = slot(hooks[i].address);
        if (entry[0] != hooks[i].first || entry[1] != hooks[i].second)
            abort();
        entry[0] = 0xe59fc000;
        entry[1] = 0xe59ff000;
        entry[2] = hooks[i].target;
        entry[3] = (uintptr_t)bridge_host;
    }
}

static void guest_release(void *addr, uintptr_t caller)
{
    if (caller >= (uintptr_t)image + 0x41000 && caller < (uintptr_t)image + 0x45000)
        probe_log("DELETE from guest %08lx\n", (unsigned long)(caller - (uintptr_t)image));
    free(addr);
}

static void bind_calls(void)
{
    unsigned bridged = 0;
    for (size_t i = 0; i < COUNT(calls); ++i) {
        uint32_t *thunk = slot(IMAGE_BYTES + i * THUNK_WORDS * 4);
        uintptr_t target = render_import(calls[i].name);
        uintptr_t bridge = (uintptr_t)bridge_host;
        if (!strcmp(calls[i].name, "_glTexImage2D") ||
            !strcmp(calls[i].name, "_glCompressedTexImage2D") ||
            !strcmp(calls[i].name, "_glFramebufferTexture2DOES") ||
            !strcmp(calls[i].name, "_glOrthof") || !strcmp(calls[i].name, "_glFrustumf"))
            bridge = (uintptr_t)bridge_stack;
        if (!strcmp(calls[i].name, "_objc_msgSend")) {
            target = (uintptr_t)objc_send;
            bridge = (uintptr_t)bridge_stack;
        }
        if (!strcmp(calls[i].name, "_pthread_create"))
            target = (uintptr_t)start_game_thread;
        if (!strcmp(calls[i].name, "_NSSearchPathForDirectoriesInDomains"))
            target = (uintptr_t)guest_search_paths;
        if (!strcmp(calls[i].name, "_CFBundleGetMainBundle"))
            target = (uintptr_t)cf_main_bundle;
        if (!strcmp(calls[i].name, "_CFBundleCopyBundleURL"))
            target = (uintptr_t)cf_bundle_url;
        if (!strcmp(calls[i].name, "_CFURLCopyFileSystemPath"))
            target = (uintptr_t)cf_url_path;
        if (!strcmp(calls[i].name, "_CFStringGetCString"))
            target = (uintptr_t)cf_string_copy;
        if (!strcmp(calls[i].name, "_CFRelease"))
            target = (uintptr_t)cf_release;
        if (!strcmp(calls[i].name, "_chdir"))
            target = (uintptr_t)change_directory;
        if (!strcmp(calls[i].name, "_strcat"))
            target = (uintptr_t)strcat;
        if (!strcmp(calls[i].name, "__ZNSt15_List_node_base4hookEPS_"))
            target = (uintptr_t)guest_list_hook;
        if (!strcmp(calls[i].name, "__ZNSt15_List_node_base6unhookEv"))
            target = (uintptr_t)guest_list_unhook;
        if (!strcmp(calls[i].name, "_qsort"))
            target = (uintptr_t)guest_qsort;
        if (!strcmp(calls[i].name, "_strchr"))
            target = (uintptr_t)strchr;
        if (!strcmp(calls[i].name, "_strrchr"))
            target = (uintptr_t)strrchr;
        if (!strcmp(calls[i].name, "__Znwm") || !strcmp(calls[i].name, "__Znam")) {
            target = (uintptr_t)guest_new;
            bridge = (uintptr_t)bridge_new;
        }
        if (!strcmp(calls[i].name, "__ZdlPv") || !strcmp(calls[i].name, "__ZdaPv")) {
            target = (uintptr_t)guest_release;
            bridge = (uintptr_t)bridge_new;
        }
        if (!strcmp(calls[i].name, "___umodsi3"))
            target = (uintptr_t)guest_unsigned_remainder;
        if (!strcmp(calls[i].name, "___modsi3"))
            target = (uintptr_t)guest_signed_remainder;
        if (!strcmp(calls[i].name, "___udivsi3"))
            target = (uintptr_t)guest_unsigned_divide;
        if (!strcmp(calls[i].name, "___divsi3"))
            target = (uintptr_t)guest_divide;
        if (!strcmp(calls[i].name, "__ZNSsC1EPKcRKSaIcE"))
            target = (uintptr_t)guest_cow_construct;
        if (!strcmp(calls[i].name, "__ZNSsC1ERKSs"))
            target = (uintptr_t)guest_cow_copy;
        if (!strcmp(calls[i].name, "_strncmp"))
            target = (uintptr_t)strncmp;
        if (!strcmp(calls[i].name, "_strncpy"))
            target = (uintptr_t)strncpy;
        if (!strcmp(calls[i].name, "_AudioQueueSetParameter") ||
            !strcmp(calls[i].name, "_AudioSessionSetActive"))
            target = (uintptr_t)guest_audio_queue_parameter;
        if (!strcmp(calls[i].name, "_alcOpenDevice"))
            target = (uintptr_t)guest_audio_device;
        if (!strcmp(calls[i].name, "_alGetError"))
            target = (uintptr_t)guest_al_error;
        if (!strcmp(calls[i].name, "_atan2"))
            target = (uintptr_t)guest_atan2;
        if (!strcmp(calls[i].name, "_cos"))
            target = (uintptr_t)guest_cos;
        if (!strcmp(calls[i].name, "_sin"))
            target = (uintptr_t)guest_sin;
        if (!strcmp(calls[i].name, "_atan2f"))
            target = (uintptr_t)guest_atan2f;
        if (!strcmp(calls[i].name, "_rand"))
            target = (uintptr_t)rand;
        if (!strcmp(calls[i].name, "_srand"))
            target = (uintptr_t)srand;
        if (!strcmp(calls[i].name, "_strdup"))
            target = (uintptr_t)strdup;
        if (!strcmp(calls[i].name, "_strcpy"))
            target = (uintptr_t)strcpy;
        if (!strcmp(calls[i].name, "_strcat"))
            target = (uintptr_t)strcat;
        if (!strcmp(calls[i].name, "_memset"))
            target = (uintptr_t)memset;
        if (!strcmp(calls[i].name, "_memcpy"))
            target = (uintptr_t)memcpy;
        if (!strcmp(calls[i].name, "_pthread_mutex_init"))
            target = (uintptr_t)guest_mutex_init;
        if (!strcmp(calls[i].name, "_pthread_mutex_lock"))
            target = (uintptr_t)guest_mutex_lock;
        if (!strcmp(calls[i].name, "_pthread_mutex_unlock"))
            target = (uintptr_t)guest_mutex_unlock;
        if (!strcmp(calls[i].name, "_malloc"))
            target = (uintptr_t)malloc;
        if (!strcmp(calls[i].name, "_calloc"))
            target = (uintptr_t)calloc;
        if (!strcmp(calls[i].name, "_realloc"))
            target = (uintptr_t)realloc;
        if (!strcmp(calls[i].name, "_free"))
            target = (uintptr_t)free;
        if (!strcmp(calls[i].name, "_memmove"))
            target = (uintptr_t)memmove;
        if (!strcmp(calls[i].name, "_memcmp"))
            target = (uintptr_t)memcmp;
        if (!strcmp(calls[i].name, "_CFRunLoopRunInMode"))
            target = (uintptr_t)guest_run_loop;
        if (!strcmp(calls[i].name, "_sched_yield"))
            target = (uintptr_t)sched_yield;
        if (!strcmp(calls[i].name, "_usleep"))
            target = (uintptr_t)usleep;
        if (!strcmp(calls[i].name, "_strstr"))
            target = (uintptr_t)guest_strstr;
        if (!strcmp(calls[i].name, "__ZNSs7reserveEm"))
            target = (uintptr_t)guest_cow_reserve;
        if (!strcmp(calls[i].name, "__ZNSs6appendEPKcm"))
            target = (uintptr_t)guest_cow_append;
        if (!strcmp(calls[i].name, "__ZNSs4_Rep10_M_destroyERKSaIcE"))
            target = (uintptr_t)guest_cow_destroy;
        if (!strcmp(calls[i].name, "_sprintf")) {
            target = (uintptr_t)guest_sprintf;
            bridge = (uintptr_t)bridge_stack;
        }
        if (!strcmp(calls[i].name, "_remove"))
            target = (uintptr_t)guest_remove;
        if (!strcmp(calls[i].name, "_rename"))
            target = (uintptr_t)guest_rename;
        if (!strcmp(calls[i].name, "_fopen"))
            target = (uintptr_t)guest_fopen;
        if (!strcmp(calls[i].name, "_fclose"))
            target = (uintptr_t)fclose;
        if (!strcmp(calls[i].name, "_fwrite"))
            target = (uintptr_t)fwrite;
        if (!strcmp(calls[i].name, "_fflush"))
            target = (uintptr_t)fflush;
        if (!strcmp(calls[i].name, "_fread"))
            target = (uintptr_t)guest_fread;
        if (!strcmp(calls[i].name, "_fseek"))
            target = (uintptr_t)guest_fseek;
        if (!strcmp(calls[i].name, "_ftell"))
            target = (uintptr_t)ftell;
        if (!strcmp(calls[i].name, "__ZN9__gnu_cxx18__exchange_and_addEPVii"))
            target = (uintptr_t)guest_exchange_add;
        if (!strcmp(calls[i].name, "___tolower") || !strcmp(calls[i].name, "_tolower"))
            target = (uintptr_t)tolower;
        if (!strcmp(calls[i].name, "__ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_"))
            target = (uintptr_t)host_rb_insert;
        if (!strcmp(calls[i].name, "__ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base"))
            target = (uintptr_t)host_rb_increment;
        if (!strcmp(calls[i].name, "__ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base"))
            target = (uintptr_t)host_rb_decrement;
        if (!strcmp(calls[i].name, "_strlen"))
            target = (uintptr_t)strlen;
        if (!strcmp(calls[i].name, "_gettimeofday"))
            target = (uintptr_t)guest_timeofday;
        if (!strcmp(calls[i].name, "_strcpy"))
            target = (uintptr_t)strcpy;
        if (!strcmp(calls[i].name, "_strcmp"))
            target = (uintptr_t)strcmp;
        if (!strcmp(calls[i].name, "_objc_msgSend_stret"))
            target = (uintptr_t)objc_send_stret;
        if (!strcmp(calls[i].name, "_UIApplicationMain"))
            target = (uintptr_t)ui_application_main;
        thunk[0] = 0xe59fc000; /* ldr ip, [pc] */
        thunk[1] = 0xe59ff000; /* ldr pc, [pc] */
        thunk[2] = target ? target : i;
        thunk[3] = target ? bridge : (uintptr_t)bridge_unresolved;
        *slot(calls[i].slot) = (uintptr_t)thunk;
        if (target) {
            ++bridged;
            probe_log("BIND %s\n", calls[i].name);
        }
    }
    retained_value = (uintptr_t)&retained_key;
    color_format = (uintptr_t)&rgba8;
    color_property = (uintptr_t)&color_key;
    default_run_loop_mode = (uintptr_t)&run_loop_mode;
    *slot(0xfa120) = (uintptr_t)&default_run_loop_mode;
    *slot(0xfa064) = (uintptr_t)empty_cow;
    *slot(0xfa0e4) = (uintptr_t)&cow_terminal;
    *slot(0xfa124) = (uintptr_t)&retained_value;
    *slot(0xfa128) = (uintptr_t)&color_format;
    *slot(0xfa12c) = (uintptr_t)&color_property;
    *slot(0x1d97b4) = (uintptr_t)&dictionary_class;
    *slot(0x1d97b8) = (uintptr_t)&number_class;
    *slot(0x1d97bc) = (uintptr_t)&context_class;
    *slot(0x1d97ac) = (uintptr_t)&device_class;
    *slot(0x1d979c) = (uintptr_t)&string_class;
    *slot(0x1d97f4) = (uintptr_t)&string_class;
    *slot(0x1d97a0) = (uintptr_t)&screen_class;
    *slot(0x1d97a4) = (uintptr_t)&window_class;
    *slot(0x1d9848) = (uintptr_t)&defaults_class;
    *slot(0x1d984c) = (uintptr_t)&pool_class;
    *slot(0x1d97c4) = (uintptr_t)&pool_class;
    *slot(0x1d9cd0) = (uintptr_t)&cf_string_class;
    probe_log("BIND %u call slots bridged, %u stop on invocation; 12 data tokens\n",
             bridged, (unsigned)COUNT(calls) - bridged);
}

static void run_guest(void)
{
    if (setjmp(launch_stop))
        return;
    for (size_t i = 0; i < COUNT(constructors); ++i) {
        probe_log("ENTER initializer %u at 0x%08lx\n",
                 (unsigned)i + 1, (unsigned long)constructors[i]);
        call_game((uintptr_t)image + constructors[i], 0, 0, 0);
        probe_log("RETURN initializer %u\n", (unsigned)i + 1);
    }
    if (*(uint16_t *)(void *)(image + 0x1ea010) != 0xffff ||
        *(uint16_t *)(void *)(image + 0x1e32b0) != 0xffff ||
        *slot(0x200ee8 + 0x164) != 1)
        probe_stop("initializer state verification failed");
    probe_log("PASS original initializer state\n");

    char app[] = "ASPHALT4";
    char *argv[] = {app, NULL};
    probe_log("ENTER game main at 0x%08lx\n", (unsigned long)GAME_MAIN);
    call_game((uintptr_t)image + GAME_MAIN, 1, (uintptr_t)argv, 0);
    probe_stop("main returned before UIApplicationMain");
}

#ifdef ASPHALT_HARDWARE
extern void clean_data(void);

static bool protect_code(Handle process, uint32_t base, uint32_t size)
{
    MemInfo mem;
    PageInfo page;
    probe_log("BEGIN RX %08lx + %lx\n", (unsigned long)base, (unsigned long)size);
    Result set = svcControlProcessMemory(process, base, 0, size, MEMOP_PROT, MEMPERM_READEXECUTE);
    Result query = svcQueryMemory(&mem, &page, base);
    probe_log("END RX set=%08lx query=%08lx perm=%lu\n",
              (unsigned long)set, (unsigned long)query,
              R_SUCCEEDED(query) ? (unsigned long)mem.perm : 0ul);
    return R_SUCCEEDED(set) && R_SUCCEEDED(query) &&
           (mem.perm == MEMPERM_READEXECUTE || mem.perm == MEMPERM_READ);
}

static bool prepare_hardware_code(void)
{
    uint32_t pid;
    Handle process;
    if (R_FAILED(svcGetProcessId(&pid, CUR_PROCESS_HANDLE)) ||
        R_FAILED(svcOpenProcess(&process, pid)))
        return false;
    uint32_t base = (uint32_t)(uintptr_t)image;
    probe_log("BEGIN whole data-cache flush\n");
    clean_data();
    probe_log("END whole data-cache flush\n");
    bool ok = protect_code(process, base + segments[0][0], segments[0][1]) &&
              protect_code(process, base + IMAGE_BYTES, (TOTAL - IMAGE_BYTES + 4095) & ~4095u);
    svcCloseHandle(process);
    return ok;
}
#endif

static void close_report(void)
{
    if (report) {
        fclose(report);
        report = NULL;
    }
}

int main(void)
{
    gfxInitDefault();
    aptSetHomeAllowed(true);
    mkdir("sdmc:/3ds", 0777);
    mkdir("sdmc:/3ds/Asphalt4", 0777);
    FILE *log_flag = fopen("sdmc:/3ds/Asphalt4/profile-enable-log.txt", "r");
    if (log_flag) {
        fclose(log_flag);
        report = fopen("sdmc:/3ds/Asphalt4/render.log", "w");
    }
    uint64_t start = osGetTime();
    FILE *no_reuse = fopen("sdmc:/3ds/Asphalt4/profile-no-garage-reuse.txt", "r");
    if (no_reuse) {
        garage_reuse_enabled = false;
        fclose(no_reuse);
    }
    FILE *race_reuse = fopen("sdmc:/3ds/Asphalt4/profile-no-race-reuse.txt", "r");
    race_reuse_enabled = race_reuse == NULL;
    if (race_reuse)
        fclose(race_reuse);
    FILE *verbose = fopen("sdmc:/3ds/Asphalt4/profile-verbose.txt", "r");
    profile_verbose = verbose != NULL;
    if (verbose)
        fclose(verbose);
    FILE *cache = fopen("sdmc:/3ds/Asphalt4/profile-no-archive-cache.txt", "r");
    archive_cache_disabled = cache != NULL;
    if (cache)
        fclose(cache);
    FILE *sync_log = fopen("sdmc:/3ds/Asphalt4/profile-sync-log.txt", "r");
    profile_sync_log = sync_log != NULL || profile_verbose;
    if (sync_log)
        fclose(sync_log);
    FILE *reference = fopen("sdmc:/3ds/Asphalt4/profile-reference-tiling.txt", "r");
    bool reference_tiling = reference != NULL;
    if (reference)
        fclose(reference);
    render_set_reference_tiling(reference_tiling);
    if (report && !profile_sync_log)
        setvbuf(report, NULL, _IOFBF, 16 * 1024);
    profile_started = profile_previous = svcGetSystemTick();
    probe_log("PROFILE race reuse=%s\n", race_reuse_enabled ? "on" : "off");
    probe_log("PROFILE mode verbose=%u archive_cache=%s sync_log=%u tiling=%s\n",
              profile_verbose, archive_cache_disabled ? "off" : "race-loading", profile_sync_log,
              reference_tiling ? "reference" : "lookup");
#ifdef ASPHALT_HARDWARE
    bool new3ds = false;
    probe_log("Asphalt 4 / New 3DS race diagnostic\n");
    if (R_SUCCEEDED(APT_CheckNew3DS(&new3ds))) {
        if (new3ds)
            osSetSpeedupEnable(true);
        image = memalign(4096, (TOTAL + 4095) & ~4095u);
        probe_log("PROFILE hardware new3ds=%u\n", new3ds);
    } else
        probe_log("ERROR could not identify the 3DS model\n");
#else
    probe_log("Asphalt 4 Stage 2 / Azahar-only textured draw probe\n");
    image = malloc(TOTAL);
#endif
    probe_log("IMAGE reservation %u bytes (temporary input %u bytes)\n",
             (unsigned)TOTAL, EXPECTED_SIZE);
    if (image && load_image()) {
        if (!play_opening_movie()) {
            close_report();
            gfxExit();
            return 0;
        }
        profile_checkpoint("image_loaded", 0);
        bind_calls();
        install_archive_inflate();
        install_audio_hooks();
        install_race_steering();
        disable_play_more_games();
        remove_info_entries();
        configure_race_menus();
        remove_unavailable_menu_actions();
#ifdef ASPHALT_HARDWARE
        if (prepare_hardware_code()) {
            probe_log("BEGIN whole instruction-cache invalidate\n");
            invalidate_code();
            probe_log("END whole instruction-cache invalidate\n");
            run_guest();
        } else {
            probe_log("ERROR code permission transition failed\n");
        }
#else
        invalidate_code();
        run_guest();
#endif
    } else if (!image) {
        probe_log("ERROR image allocation failed\n");
    }
    probe_log("ELAPSED %llu ms system clock (load to stop)\n",
             (unsigned long long)(osGetTime() - start));
#ifdef ASPHALT_HARDWARE
    probe_log("RESULT %s (hardware race diagnostic)\n", test_exited ? "USER EXIT" : "STOPPED");
#else
    probe_log("RESULT FAIL (normal engine startup trace stopped)\n");
#endif
    effects_teardown();
    music_shutdown();
    effects_free();
    close_report();
#ifndef ASPHALT_HARDWARE
    free(image);
#endif
#ifdef ASPHALT_HARDWARE
    if (test_exited) {
        render_shutdown();
        gfxExit();
        return 0;
    }
#endif
    while (aptMainLoop()) {
        gspWaitForVBlank();
    }
    render_shutdown();
    gfxExit();
    return 0;
}
