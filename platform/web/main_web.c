/* MOONHOP Emscripten WebAssembly Bridge for Browser Simulator */
#include "mhp/engine.h"
#include "mhp/ui.h"
#include <stdint.h>
#include <string.h>

static mhp_engine_t g_eng;
static mhp_ui_t     g_ui;
static uint16_t     g_fb565[MHP_UI_W * MHP_UI_H];
static uint8_t      g_fb_rgba[MHP_UI_W * MHP_UI_H * 4u];

void mhp_web_init(uint32_t sample_rate)
{
    mhp_engine_init(&g_eng, sample_rate ? sample_rate : 44100u);
    mhp_ui_init(&g_ui, g_fb565);
    mhp_ui_render(&g_ui, &g_eng);
}

void mhp_web_process(float *out_lr, uint32_t frames)
{
    mhp_engine_process(&g_eng, out_lr, frames);
}

void mhp_web_service(uint32_t dt_ms)
{
    mhp_ui_service(&g_ui, &g_eng, dt_ms);
}

void mhp_web_render(void)
{
    mhp_ui_render(&g_ui, &g_eng);
    if (g_ui.gfx.dirty) {
        for (uint32_t i = 0u; i < MHP_UI_W * MHP_UI_H; ++i) {
            uint16_t c = g_fb565[i];
            uint8_t r = (uint8_t)(((c >> 11) & 0x1Fu) * 255u / 31u);
            uint8_t g = (uint8_t)(((c >> 5)  & 0x3Fu) * 255u / 63u);
            uint8_t b = (uint8_t)(( c        & 0x1Fu) * 255u / 31u);
            g_fb_rgba[i * 4u + 0u] = r;
            g_fb_rgba[i * 4u + 1u] = g;
            g_fb_rgba[i * 4u + 2u] = b;
            g_fb_rgba[i * 4u + 3u] = 255u;
        }
        mhp_gfx_clear_dirty(&g_ui.gfx);
    }
}

uint8_t *mhp_web_fb_rgba(void) { return g_fb_rgba; }
void mhp_web_button(uint32_t btn, uint32_t pressed) { mhp_ui_on_button(&g_ui, &g_eng, (uint16_t)btn, pressed != 0u); }
void mhp_web_key(uint32_t key, uint32_t pressed) { mhp_ui_on_key(&g_ui, &g_eng, (uint16_t)key, pressed != 0u); }
void mhp_web_encoder(uint32_t enc, int32_t delta) { mhp_ui_on_encoder(&g_ui, &g_eng, (uint16_t)enc, (int16_t)delta); }
uint32_t mhp_web_btn_led(uint32_t btn) { return mhp_ui_btn_led(&g_ui, &g_eng, (uint16_t)btn); }
uint32_t mhp_web_key_led(uint32_t key) { return mhp_ui_key_led(&g_ui, &g_eng, (uint16_t)key); }

int main(void) { return 0; }
