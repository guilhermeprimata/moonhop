#ifndef MHP_HAL_H
#define MHP_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "mhp/types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MHP_DISP_W 240u
#define MHP_DISP_H 240u
#define MHP_DEFAULT_SAMPLE_RATE 44118u

typedef void (*mhp_audio_cb_t)(float *out_lr, uint32_t frames, void *user);

typedef enum {
    MHP_EVT_NONE = 0,
    MHP_EVT_BTN_DOWN,
    MHP_EVT_BTN_UP,
    MHP_EVT_KEY_DOWN,
    MHP_EVT_KEY_UP,
    MHP_EVT_ENC_DELTA
} mhp_event_type_t;

typedef struct {
    mhp_event_type_t type;
    uint16_t         code;
    int16_t          value;
    uint32_t         time_us;
} mhp_input_event_t;

typedef enum {
    MHP_MIDI_USB = 0,
    MHP_MIDI_TRS = 1
} mhp_midi_port_t;

/* Audio */
uint32_t mhp_hal_audio_sample_rate(void);
bool     mhp_hal_audio_start(mhp_audio_cb_t cb, uint32_t sample_rate, uint32_t block_frames, void *user);
void     mhp_hal_audio_stop(void);

/* Display */
uint16_t *mhp_hal_display_framebuffer(void);
void      mhp_hal_display_flush_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h);

/* Input & LEDs */
bool mhp_hal_input_poll(mhp_input_event_t *out_evt);
void mhp_hal_led_set_level(uint16_t id, uint8_t level);

/* MIDI */
size_t mhp_hal_midi_send(mhp_midi_port_t port, const uint8_t *data, size_t len);
size_t mhp_hal_midi_recv(mhp_midi_port_t port, uint8_t *dst, size_t max_len);

/* Persistent Flash A/B storage */
size_t mhp_hal_storage_sector_size(void);
size_t mhp_hal_storage_slot_count(void);
bool   mhp_hal_storage_read(uint32_t slot, uint32_t offset, void *dst, size_t len);
bool   mhp_hal_storage_erase_slot(uint32_t slot);
bool   mhp_hal_storage_write(uint32_t slot, uint32_t offset, const void *src, size_t len);

/* Time & Diagnostics */
uint32_t mhp_hal_time_us(void);
uint32_t mhp_hal_cycles_now(void);
uint8_t  mhp_hal_cpu_load_pct(void);

#ifdef __cplusplus
}
#endif

#endif /* MHP_HAL_H */
