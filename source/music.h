#include <stdbool.h>

bool audio_device_ready(void);
#pragma once

int music_load(const char *path, unsigned queue, unsigned preload);
int music_start(void);
int music_stop(unsigned at_end);
int music_playing(void);
int music_unload(void);
int music_volume(float volume) __attribute__((pcs("aapcs")));
int music_master_volume(float volume) __attribute__((pcs("aapcs")));
void music_pump(void);
void music_shutdown(void);
