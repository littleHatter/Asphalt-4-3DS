#pragma once
#include <stdbool.h>
#include <stdint.h>

uintptr_t render_import(const char *name);
bool render_drawable_storage(unsigned target);
bool render_present(unsigned target, bool racing, bool menu, bool paused, bool tuning);
bool render_pause_on_bottom(void);
unsigned render_bottom_crop_origin(void);
bool game_race_hud_active(void);
void render_pause_focus(unsigned y, unsigned half_height, unsigned inset, bool top);
unsigned render_completed_frames(void);
unsigned render_completed_scene_frames(void);
void render_asset_request(const char *path);
bool render_hidden_menu_touch(unsigned x, unsigned y);
void render_suspend(void);
void render_shutdown(void);
void probe_log(const char *fmt, ...);
typedef enum {
    PROFILE_OPEN, PROFILE_SEEK, PROFILE_READ, PROFILE_INFLATE,
    PROFILE_PVRTC, PROFILE_TEXTURE, PROFILE_LOG, PROFILE_ARCHIVE_REFILL,
    PROFILE_TEXTURE_TILE, PROFILE_TEXTURE_MIPS, PROFILE_TEXTURE_FLUSH, PROFILE_COUNT
} ProfileWork;
void render_set_reference_tiling(bool enable);
void profile_work(ProfileWork work, uint64_t ticks, uint64_t bytes);
_Noreturn void probe_stop(const char *why);
_Noreturn void probe_render_checkpoint(void);

typedef struct { int32_t x, z; } RaceMapPoint;
typedef struct {
    unsigned lap, laps, position, count, player;
    RaceMapPoint cars[8];
} RaceTelemetry;
bool game_race_telemetry(RaceTelemetry *sample);

int game_companion(void);

bool game_tuning_active(void);
typedef enum { UI_ALIGNMENT_NONE, UI_ALIGNMENT_CITY, UI_ALIGNMENT_PAUSE, UI_ALIGNMENT_TUNING,
               UI_ALIGNMENT_RACE, UI_ALIGNMENT_RESULTS } UiAlignmentPage;
UiAlignmentPage game_ui_alignment_page(void);

bool game_garage_profile_active(void);
bool game_garage_reuse_enabled(void);
bool game_race_reuse_enabled(void);
