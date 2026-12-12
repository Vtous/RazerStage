#ifndef AUDIO_ROUTER_H
#define AUDIO_ROUTER_H

#include <stdbool.h>
#include <stdint.h>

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
    bool running;
    bool surround_active;   // true when discrete 5.1 channels are receiving audio

    float master_volume;    // 0.0 .. 1.0 (synced with macOS system volume on RazerStage)
    bool master_muted;

    float nommo_gain;       // 0.0 .. 1.5
    float leviathan_gain;   // 0.0 .. 1.5
    float delay_ms;         // -60.0 .. +60.0 (negative delays Leviathan, positive delays Nommo)
    rs_mode_t mode;

    float peak_nommo;       // 0.0 .. 1.0 live level meter
    float peak_leviathan;   // 0.0 .. 1.0 live level meter
} rs_router_state_t;

typedef void (*rs_state_callback_t)(void);

// Initialize CoreAudio listeners and start routing if driver is installed
bool router_init(rs_state_callback_t on_change);

// Stop routing and restore physical output nicely on quit
void router_shutdown(bool restore_default_output);

// Refresh devices / reconnect after hot-plug or wake
void router_refresh_devices(void);

// Make RazerStage virtual device the macOS default output device
bool router_set_as_default_output(void);

// Read current router state
rs_router_state_t router_get_state(void);

// Set macOS system volume (0..1) and mute on RazerStage virtual device
void router_set_master_volume(float scalar);
void router_set_master_mute(bool muted);

// DSP parameters
void router_set_mode(rs_mode_t mode);
void router_set_nommo_gain(float gain);
void router_set_leviathan_gain(float gain);
void router_set_delay_ms(float delay_ms);

// Play Left -> Center (Leviathan) -> Right -> Sync Chord test tone
void router_play_test_tone(void);

#endif
