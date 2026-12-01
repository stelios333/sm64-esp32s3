/*
 * Experimental audio output: the MAX98357A I2S amplifier on the T-Deck Plus.
 *
 * Only compiled when -DESP_AUDIO is set (see platformio.ini, env
 * tdeck-soft-160x2). The engine's own synthesis still produces the samples;
 * this file owns the I2S peripheral and a ring buffer, and a task on core 0
 * feeds the DMA so the frame loop never blocks on the amplifier.
 */
#ifndef ESP_AUDIO_H
#define ESP_AUDIO_H

#include <stdbool.h>

#include "audio/audio_api.h"

// Synthesis and I2S sample rate (D22). The engine resamples its 32 kHz assets
// to this rate (gAudioSessionPresets[].frequency), so pitch is unchanged; only
// the synthesiser cost and the I2S clock scale. 22.05 kHz is 69 % of the work
// of 32 kHz and its 11 kHz Nyquist limit is above what the T-Deck speaker
// reproduces. Override with -DESP_AUDIO_SAMPLE_RATE=... to re-take the A/B.
// Defined outside the ESP_AUDIO guard because the frame producer uses it to
// size its PCM blocks even in silent builds.
#ifndef ESP_AUDIO_SAMPLE_RATE
#define ESP_AUDIO_SAMPLE_RATE 22050
#endif
// Stereo s16 bytes per millisecond of audio. Ring pacing targets are written in
// milliseconds and converted with this, so they stay meaningful at any rate.
#define ESP_AUDIO_BYTES_PER_MS ((ESP_AUDIO_SAMPLE_RATE * 4) / 1000)

#ifdef ESP_AUDIO

// Bring up the amplifier. Returns false if the I2S channel or the ring buffer
// cannot be allocated; the caller then keeps audio_null and the game is silent.
bool esp_audio_i2s_init(void);

// The AudioAPI implementation. play() is non-blocking: it copies (and scales)
// into the ring and wakes the feeder task.
extern struct AudioAPI audio_i2s;

// Instrumentation for the frame report: time spent in the synthesiser (it runs
// on core 0, so this is wall time and may include preemption), blocks produced,
// bytes the ring had to drop, and the shape of the last kick (duration, blocks,
// enabled voices). A long kick or a voice count at its cap means the mixer is
// near real time, which is what the polyphony cap in esp_pc_main.c guards.
uint32_t esp_audio_synth_us(void);
uint32_t esp_audio_last_kick_us(void);
uint32_t esp_audio_max_kick_us(void);
uint32_t esp_audio_last_kick_blocks(void);
uint32_t esp_audio_slow_kicks(void);
int esp_audio_note_count(void);
uint32_t esp_audio_synth_blocks(void);
uint32_t esp_audio_dropped_bytes(void);

// Runtime volume, one step per call. The initial value is
// ESP_AUDIO_VOLUME_SHIFT (default 3 = 1/8); the keys only change it after boot.
// Up = one step louder (shift - 1), down = one step quieter (shift + 1).
void esp_audio_volume_up(void);
void esp_audio_volume_down(void);
int esp_audio_volume_shift(void);

#endif /* ESP_AUDIO */

#endif /* ESP_AUDIO_H */
