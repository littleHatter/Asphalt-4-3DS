#pragma once

void effects_load(void *wrapper, unsigned sample, const void *bytes, unsigned length);
int effects_start(unsigned source, unsigned loop);
int effects_stop(unsigned source);
int effects_playing(unsigned source);
int effects_pitch(unsigned source, float pitch) __attribute__((pcs("aapcs")));
int effects_level(unsigned source, float level) __attribute__((pcs("aapcs")));
int effects_volume(float level) __attribute__((pcs("aapcs")));
int effects_master_volume(float level) __attribute__((pcs("aapcs")));
int effects_initialize(unsigned rate);
int effects_teardown(void);
void effects_free(void);
