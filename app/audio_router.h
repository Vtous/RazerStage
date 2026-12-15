#ifndef AUDIO_ROUTER_H
#define AUDIO_ROUTER_H

#include <stdbool.h>
#include <stdint.h>

#define RS_MAX_TAP_SLOTS 8

typedef enum {
    RS_MODE_CINEMA_31   = 0,
    RS_MODE_MUSIC_SYNC  = 1,
    RS_MODE_NOMMO_ONLY  = 2,
    RS_MODE_LEVI_ONLY   = 3
} rs_mode_t;

typedef struct {
    bool driver_present;
    bool driver_is_default;
    bool nommo_connected;
    bool leviathan_connected;
    bool builtin_speaker_present;
    bool alert_uses_builtin;
    bool running;
    bool sleeping;
    bool surround_active;

    float master_volume;    // 0.0 .. 1.0
    bool master_muted;

    float nommo_gain;       // 0.0 .. 1.5
    float leviathan_gain;   // 0.0 .. 1.5
    float delay_ms;         // -60.0 .. +60.0
    rs_mode_t mode;

    float peak_nommo;       // 0.0 .. 1.0+
    float peak_leviathan;   // 0.0 .. 1.0+
} rs_router_state_t;

typedef void (*rs_state_callback_t)(void);

bool router_init(rs_state_callback_t on_change);
void router_shutdown(bool restore_default_output);
void router_refresh_devices(void);
bool router_set_as_default_output(void);
rs_router_state_t router_get_state(void);

void router_set_master_volume(float scalar);
void router_set_master_mute(bool muted);
void router_set_mode(rs_mode_t mode);
void router_set_nommo_gain(float gain);
void router_set_leviathan_gain(float gain);
void router_set_delay_ms(float delay_ms);
void router_play_test_tone(void);

// System alert sound routing & volume
void router_set_alert_use_builtin_speaker(bool use_builtin);
float router_get_system_alert_volume(void);
void router_set_system_alert_volume(float scalar);

// Per-app Process Tap audio injection (48kHz interleaved 6ch float32, dynamically allocated)
void router_tap_alloc_slot(int slot);
void router_tap_free_slot(int slot);
void router_tap_push_6ch(int slot, const float *interleaved_6ch, uint32_t frame_count);
void router_tap_clear_slot(int slot);

#endif
