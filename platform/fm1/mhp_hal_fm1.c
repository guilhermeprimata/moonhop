/* MOONHOP HAL implementation for M-VAVE FM-1 over felucca-bsp (MPL-2.0)
 * Product ID: FM-1_704 | Isolated Flash: 0x0D7000..0x0DF000 (2 x 16 KiB A/B slots)
 * Native 44,117.647 Hz (24 MHz / 544) audio engine, 256-frame DMA halves, 1ms RAM wait_tick. */
#include "mhp_hal.h"
#include "mhp/ui.h"
#include "fm1_master_gain.h"

#define FELUCCA_CDC 0
#define FELUCCA_OTA 1
#define FELUCCA_ID "FM-1_704"
#define FELUCCA_USB_MANUFACTURER "Projeto Primata"
#define FELUCCA_USB_PRODUCT      "MOONHOP FM-1"
#define RING_PUBLISH() __asm__ volatile("" ::: "memory")

static uint32_t g_jedec_id = 0u;
#define OTA_FLASH_ID() g_jedec_id

#include "fm1_time.h"
#include "fm1_sys.h"
#include "fm1_irq.h"
#include "fm1_guard.h"
#include "fm1_clock.h"
#include "fm1_timer.h"
#include "fm1_input.h"
#include "fm1_adc.h"
#include "fm1_lcd.h"
#include "fm1_audio.h"
#include "fm1_flash.h"
#include "fm1_uart.h"
#include "libc.c"
#include "usb.c"
#include "ota.c"

extern uint32_t _data_start[], _data_end[], _data_load[], _bss_start[], _bss_end[];
extern uint32_t _rt_start[], _rt_end[], _rt_load[];
extern int main(void);
extern void isr_alnk0(void);
extern void isr_timer5(void);

#define FM1_BLOCK_FRAMES 256u
#define FM1_PERIOD_TICKS 139264u /* 256 * 544 ticks @ 24 MHz = 5.8027 ms */
#define FM1_HALF_WORDS   (FM1_BLOCK_FRAMES * FM1_AUDIO_CHANNELS)

static int32_t g_dma_buf[2u * FM1_HALF_WORDS] __attribute__((aligned(4)));
static float   g_flt_buf[FM1_HALF_WORDS];

static volatile float g_master_target;
static float          g_master_current;
static uint16_t       g_master_raw = 0xFFFFu;
static int32_t        g_master_filtered_q4;
static uint32_t       g_master_last_poll, g_master_last_valid;
static uint8_t        g_master_adc_pending;

static void master_accept(uint16_t raw)
{
    if (raw > 1023u) return;
    if (g_master_raw == 0xFFFFu) g_master_filtered_q4 = (int32_t)raw * 16;
    else g_master_filtered_q4 += ((int32_t)raw * 16 - g_master_filtered_q4) / 2;
    g_master_raw = raw;
    uint16_t filtered = (uint16_t)((g_master_filtered_q4 + 8) / 16);
    if (raw <= 12u || raw >= 1008u) filtered = raw;
    g_master_target = fm1_master_gain(filtered);
}
unsigned mhp_fm1_master_raw(void) { return g_master_raw; }
unsigned mhp_fm1_master_pct(void) { return (unsigned)(g_master_target * 100.0f + 0.5f); }

static uint32_t g_audio_late, g_audio_blocks, g_tick_hist[64];
static uint32_t g_prev_isr_t0, g_isr_gap_max;
static uint8_t  g_cpu_peak, g_dsp_peak, g_cpu_load;
static uint32_t g_midi_tx_drops, g_midi_rx_drops;
static uint16_t g_fb[MHP_DISP_W * MHP_DISP_H];
static volatile uint8_t g_trs_ring[256] __attribute__((aligned(16)));
static uint32_t g_trs_r = 0u, g_trs_w = 0u;

static mhp_audio_cb_t    g_audio_cb = NULL;
static void             *g_audio_user = NULL;
static int               g_audio_last_rc = 0;
static volatile uint32_t g_ms = 0u;
static uint8_t           g_flash_ok = 0u, g_boots_ok = 0u;
static volatile uint8_t  g_audio_muted = 0u;
static uint32_t          g_btn_pend = 0u, g_btn_up_pend = 0u;
static uint32_t          g_prev_notes = 0u, g_key_pend = 0u, g_key_up_pend = 0u;

volatile struct {
    uint32_t magic;
    uint32_t pending;
    uint32_t failed;
} mhp_boot_guard __attribute__((section(".noinit")));

static void mhp_fm1_show_banner(const char *title, const char *sub, uint16_t bg)
{
    mhp_gfx_t g;
    mhp_gfx_init(&g, g_fb);
    mhp_gfx_fill_rect(&g, 0u, 0u, MHP_DISP_W, MHP_DISP_H, bg);
    mhp_gfx_draw_rect(&g, 8u, 76u, 224u, 88u, 0xFFFFu);
    mhp_gfx_draw_text(&g, 18u, 96u, title, 0xFFFFu, bg, 1u);
    mhp_gfx_draw_text(&g, 18u, 124u, sub, 0xFE68u, bg, 1u);
    (void)fm1_lcd_blit(0u, 0u, MHP_DISP_W, MHP_DISP_H, g_fb, MHP_DISP_W * MHP_DISP_H);
}

static void mhp_audio_silence_dma(void)
{
    g_audio_muted = 1u;
    g_master_current = 0.0f;
    for (uint32_t i = 0u; i < 2u * FM1_HALF_WORDS; ++i) g_dma_buf[i] = 0;
    __asm__ volatile("csync" ::: "memory");
}

void fm1_fault(uint32_t vec, uint32_t pc, uint32_t psr, uint32_t sp, uint32_t rets)
{
    (void)vec; (void)pc; (void)psr; (void)sp; (void)rets;
    mhp_audio_silence_dma();
    mhp_fm1_show_banner("MOONHOP FAULT", "REBOOTING...", 0xF800u);
    fm1_delay_ms(1200u);
    fm1_clock_restore();
    fm1_reboot();
    for (;;) {}
}

void fm1_cstart(void)
{
    fm1_time_init();
    fm1_wdt_arm(0x0Du);
    if (mhp_boot_guard.magic == MHP_PROJECT_MAGIC) {
        if (mhp_boot_guard.pending) mhp_boot_guard.failed++;
        if (mhp_boot_guard.failed >= 2u) {
            mhp_boot_guard.pending = 0u;
            mhp_boot_guard.failed = 0u;
            fm1_clock_restore();
            fm1_enter_uboot();
        }
    } else {
        mhp_boot_guard.magic = MHP_PROJECT_MAGIC;
        mhp_boot_guard.failed = 0u;
    }
    mhp_boot_guard.pending = 1u;

    fm1_irq_init();
    for (uint32_t *p = _bss_start; p < _bss_end; ++p) *p = 0u;
    for (uint32_t *d = _data_start, *s = _data_load; d < _data_end; ++d, ++s) *d = *s;
    for (uint32_t *d = _rt_start, *s = _rt_load; d < _rt_end; ++d, ++s) *d = *s;

    fm1_guard_enable(FM1_GUARD_STACK | FM1_GUARD_WRITE | FM1_GUARD_BUS | FM1_GUARD_PC);
    (void)main();
    fm1_clock_restore();
    fm1_reboot();
    for (;;) {}
}

/* ==================== AUDIO & TIMER5 ISRs ==================== */

void fm1_alnk0_irq(void)
{
    uint32_t p = fm1_audio_pending();
    fm1_audio_ack_aux(p);
    if (!(p & FM1_AUDIO_HALF)) return;

    uint32_t t0 = fm1_ticks();
    if (g_prev_isr_t0 != 0u) {
        uint32_t gap = t0 - g_prev_isr_t0;
        if (gap > g_isr_gap_max) g_isr_gap_max = gap;
    }
    g_prev_isr_t0 = t0;

    int32_t *half = fm1_audio_free_half();
    if (g_audio_muted || !g_audio_cb) {
        for (uint32_t i = 0u; i < FM1_HALF_WORDS; ++i) half[i] = 0;
        fm1_audio_ack_half();
        return;
    }

    g_audio_cb(g_flt_buf, FM1_BLOCK_FRAMES, g_audio_user);
    uint32_t t_dsp = fm1_ticks();

    float g_tgt = g_master_target;
    float g_cur = g_master_current;
    float diff = g_tgt - g_cur;
    if (diff < 0.0f) diff = -diff;

    /* Fast path when master pot is steady (99.9% of blocks): single constant scale! */
    if (diff < 0.0005f) {
        g_cur = g_tgt;
        float scale = g_cur * 8388607.0f;
        for (uint32_t i = 0u; i < FM1_HALF_WORDS; ++i) {
            float v = g_flt_buf[i];
            if (v >  1.0f) v =  1.0f;
            if (v < -1.0f) v = -1.0f;
            half[i] = (int32_t)(v * scale);
        }
    } else {
        float step = (g_tgt - g_cur) * (1.0f / (float)FM1_BLOCK_FRAMES);
        for (uint32_t i = 0u; i < FM1_BLOCK_FRAMES; ++i) {
            g_cur += step;
            float scale = g_cur * 8388607.0f;
            float vl = g_flt_buf[i * 2u];
            float vr = g_flt_buf[i * 2u + 1u];
            if (vl >  1.0f) vl =  1.0f; else if (vl < -1.0f) vl = -1.0f;
            if (vr >  1.0f) vr =  1.0f; else if (vr < -1.0f) vr = -1.0f;
            half[i * 2u]      = (int32_t)(vl * scale);
            half[i * 2u + 1u] = (int32_t)(vr * scale);
        }
        g_cur = g_tgt;
    }
    g_master_current = g_cur;
    fm1_audio_ack_half();

    uint32_t dt = fm1_ticks() - t0;
    uint32_t dt_dsp = t_dsp - t0;
    if (dt >= FM1_PERIOD_TICKS) g_audio_late++;
    g_tick_hist[g_audio_blocks & 63u] = dt;
    g_audio_blocks++;

    uint32_t pct = (dt * 100u) / FM1_PERIOD_TICKS;
    if (pct > 255u) pct = 255u;
    g_cpu_load = (uint8_t)pct;
    if (g_cpu_load > g_cpu_peak) g_cpu_peak = g_cpu_load;

    uint32_t dpct = (dt_dsp * 100u) / FM1_PERIOD_TICKS;
    if (dpct > 255u) dpct = 255u;
    if ((uint8_t)dpct > g_dsp_peak) g_dsp_peak = (uint8_t)dpct;
}

void fm1_timer5_irq(void)
{
    static uint8_t sub_ms = 0u, sub_usb = 0u;
    fm1_timer5_ack();
    fm1_input_tick();
    if (++sub_ms >= 10u) {
        sub_ms = 0u;
        g_ms++;
    }
    if (++sub_usb >= 5u) {
        sub_usb = 0u;
        usb_poll();
    }
}

/* ==================== HAL INTERFACE IMPLEMENTATION ==================== */

uint32_t mhp_hal_audio_sample_rate(void) { return FM1_AUDIO_RATE; }

bool mhp_hal_audio_start(mhp_audio_cb_t cb, uint32_t sample_rate, uint32_t block_frames, void *user)
{
    (void)sample_rate; (void)block_frames;
    g_audio_cb = cb;
    g_audio_user = user;
    g_audio_muted = 0u;
    for (uint32_t i = 0u; i < 2u * FM1_HALF_WORDS; ++i) g_dma_buf[i] = 0;
    g_audio_last_rc = fm1_audio_init_checked(g_dma_buf, 2u * FM1_HALF_WORDS, FM1_HALF_WORDS,
                                             FM1_AUDIO_RATE, isr_alnk0, 3u);
    return (g_audio_last_rc == 0);
}

void mhp_hal_audio_stop(void)
{
    mhp_audio_silence_dma();
}

/* Physical encoder map verified on FM-1 hardware */
static const uint8_t k_enc_map[7] = { 6, 4, 0, 1, 2, 3, 5 };

bool mhp_hal_input_poll(mhp_input_event_t *out_evt)
{
    if (!out_evt) return false;
    uint32_t released = 0u;
    g_btn_pend |= fm1_input_edges(&released);
    g_btn_up_pend |= released;
    if (g_btn_pend) {
        for (uint16_t b = 0u; b < 14u; ++b) if (g_btn_pend & (1u << b)) {
            g_btn_pend &= ~(1u << b);
            out_evt->type = MHP_EVT_BTN_DOWN; out_evt->code = b;
            out_evt->value = 1; out_evt->time_us = mhp_hal_time_us(); return true;
        }
        g_btn_pend = 0u;
    }
    if (g_btn_up_pend) {
        for (uint16_t b = 0u; b < 14u; ++b) if (g_btn_up_pend & (1u << b)) {
            g_btn_up_pend &= ~(1u << b);
            out_evt->type = MHP_EVT_BTN_UP; out_evt->code = b;
            out_evt->value = 0; out_evt->time_us = mhp_hal_time_us(); return true;
        }
        g_btn_up_pend = 0u;
    }
    uint32_t notes = fm1_in.notes;
    g_key_pend |= fm1_input_note_edges() | (notes & ~g_prev_notes);
    g_key_up_pend |= (g_prev_notes & ~notes);
    g_prev_notes = notes;
    if (g_key_pend) {
        for (uint16_t k = 0u; k < 27u; ++k) if (g_key_pend & (1u << k)) {
            g_key_pend &= ~(1u << k);
            out_evt->type = MHP_EVT_KEY_DOWN; out_evt->code = k;
            out_evt->value = 1; out_evt->time_us = mhp_hal_time_us(); return true;
        }
        g_key_pend = 0u;
    }
    if (g_key_up_pend) {
        for (uint16_t k = 0u; k < 27u; ++k) if (g_key_up_pend & (1u << k)) {
            g_key_up_pend &= ~(1u << k);
            out_evt->type = MHP_EVT_KEY_UP; out_evt->code = k;
            out_evt->value = 0; out_evt->time_us = mhp_hal_time_us(); return true;
        }
        g_key_up_pend = 0u;
    }
    for (uint16_t e = 0u; e < FM1_NENC; ++e) {
        int32_t d = fm1_enc_take(e);
        if (d != 0) {
            out_evt->type = MHP_EVT_ENC_DELTA; out_evt->code = k_enc_map[e];
            out_evt->value = (int16_t)d; out_evt->time_us = mhp_hal_time_us(); return true;
        }
    }
    return false;
}

void mhp_hal_led_set_level(uint16_t id, uint8_t level)
{
    static uint8_t prev[FM1_NKEY], ready;
    if (!ready) { for (unsigned i = 0u; i < FM1_NKEY; ++i) prev[i] = 255u; ready = 1u; }
    if (id >= FM1_NKEY || prev[id] == level) return;
    prev[id] = level;
    for (unsigned p = 0u; p < FM1_NCOL; ++p) for (unsigned r = 1u; r < 5u; ++r) {
        if (FM1_KEYMAP[r][p] != (int8_t)id) continue;
        uint8_t bit = (uint8_t)(1u << r);
        fm1_led[p] &= (uint8_t)~bit; fm1_led_dim[p] &= (uint8_t)~bit;
        fm1_led_mid[p] &= (uint8_t)~bit; fm1_led_breath[p] &= (uint8_t)~bit;
        if (level == 1u) fm1_led_dim[p] |= bit;
        else if (level == 2u) fm1_led_mid[p] |= bit;
        else if (level >= 3u) fm1_led[p] |= bit;
        return;
    }
}

uint16_t *mhp_hal_display_framebuffer(void) { return g_fb; }
void mhp_hal_display_flush_rect(uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (w == 0u || h == 0u || x >= MHP_DISP_W || y >= MHP_DISP_H) return;
    if ((uint32_t)x + w > MHP_DISP_W) w = (uint16_t)(MHP_DISP_W - x);
    if ((uint32_t)y + h > MHP_DISP_H) h = (uint16_t)(MHP_DISP_H - y);
    int rc = 0;
    if ((x == 0u && w == MHP_DISP_W) || (h > 1u && w >= 128u)) {
        rc = fm1_lcd_blit(0u, y, MHP_DISP_W, h, &g_fb[(uint32_t)y * MHP_DISP_W], (uint32_t)MHP_DISP_W * (uint32_t)h);
    } else {
        for (uint16_t r = 0u; r < h; ++r) {
            rc = fm1_lcd_blit(x, (uint16_t)(y + r), w, 1u, &g_fb[(uint32_t)(y + r) * MHP_DISP_W + x], w);
            if (rc == -1) break;
        }
    }
    if (rc == -1) (void)fm1_lcd_init();
}

size_t mhp_hal_midi_send(mhp_midi_port_t port, const uint8_t *data, size_t len)
{
    if (!data || len == 0u) return 0u;
    if (port == MHP_MIDI_USB) {
        size_t sent = 0u;
        for (size_t i = 0u; i < len; ++i) {
            uint8_t b = data[i];
            if (b >= 0xF8u) {
                uint8_t pkt[4] = { 0x0Fu, b, 0u, 0u };
                if (midi_send_raw(pkt)) sent++; else g_midi_tx_drops++;
            }
        }
        return sent;
    }
    return 0u;
}

size_t mhp_hal_midi_recv(mhp_midi_port_t port, uint8_t *dst, size_t max_len)
{
    if (!dst || max_len == 0u) return 0u;
    size_t n = 0u;
    if (port == MHP_MIDI_USB) {
        while (n < max_len && mi_r != mi_w) {
            dst[n++] = mi_buf[mi_r];
            mi_r = (uint8_t)((mi_r + 1u) & (MI_SZ - 1u));
        }
    } else {
        uint32_t w = fm1_uart1_midi_pos();
        while (n < max_len && g_trs_r != w) {
            dst[n++] = g_trs_ring[g_trs_r & 255u];
            g_trs_r++;
        }
    }
    return n;
}

bool mhp_fm1_midi_consume_panic(void)
{
    bool panic = false;
    if (midi_usb_lost) { midi_usb_lost = 0u; panic = true; }
    if (midi_in_overflow) { midi_in_overflow = 0u; mi_r = mi_w; g_midi_rx_drops++; panic = true; }
    return panic;
}

/* Isolated Flash partition for MOONHOP (FM-1_704): 0x0D7000..0x0DF000 (2 x 16 KiB A/B slots)
 * Zero collision with MoonAcid (0x097000), MoonLoFi (0x0B1000), MoonDrum (0x0C3000) or FL_OTA (0x0E0000)! */
#define FM1_SLOT_BASE 0x0D7000u
#define FM1_SLOT_SIZE (16u * 1024u)

size_t mhp_hal_storage_sector_size(void) { return 4096u; }
size_t mhp_hal_storage_slot_count(void) { return 2u; }
bool mhp_hal_storage_read(uint32_t slot, uint32_t off, void *dst, size_t len)
{
    if (slot >= 2u || !g_flash_ok || !dst || off + len > FM1_SLOT_SIZE) return false;
    return fl_read(FM1_SLOT_BASE + slot * FM1_SLOT_SIZE + off, (uint8_t *)dst, (uint32_t)len) == 0;
}
bool mhp_hal_storage_erase_slot(uint32_t slot)
{
    if (slot >= 2u || !g_flash_ok) return false;
    mhp_audio_silence_dma();
    uint32_t took = 0u;
    bool ok = true;
    for (uint32_t off = 0u; off < FM1_SLOT_SIZE; off += 4096u) {
        if (fl_erase4k(FM1_SLOT_BASE + slot * FM1_SLOT_SIZE + off, &took) != 0) { ok = false; break; }
    }
    g_audio_muted = 0u;
    return ok;
}
bool mhp_hal_storage_write(uint32_t slot, uint32_t off, const void *src, size_t len)
{
    if (slot >= 2u || !g_flash_ok || !src || off + len > FM1_SLOT_SIZE) return false;
    mhp_audio_silence_dma();
    bool ok = (fl_write(FM1_SLOT_BASE + slot * FM1_SLOT_SIZE + off, (const uint8_t *)src, (uint32_t)len) == 0);
    g_audio_muted = 0u;
    return ok;
}

uint32_t mhp_hal_time_us(void) { return g_ms * 1000u; }
uint32_t mhp_hal_cycles_now(void) { return fm1_ticks(); }
uint8_t  mhp_hal_cpu_load_pct(void) { return g_cpu_load; }
uint32_t mhp_fm1_audio_late(void) { return g_audio_late; }
uint8_t  mhp_fm1_cpu_peak(void) { return g_cpu_peak; }
uint8_t  mhp_fm1_dsp_peak(void) { return g_dsp_peak; }

void mhp_fm1_bsp_boot_init(void)
{
    for (uint32_t t = 0u; t < 3u; ++t) {
        fm1_vdc14_raise(7u); fm1_sysvdd_raise(15u);
        if (fm1_vdc14() == 7u && fm1_sysvdd() == 15u) break;
    }
    (void)fm1_power_stock();
    (void)fm1_clock_stock();
    {
        uint32_t id = fl_jedec();
        g_jedec_id = id;
        g_flash_ok = (id == 0x856014u || id == 0xB36014u) ? 1u : 0u;
        if (g_flash_ok) {
            ota_boot_cleanup();
            g_audio_muted = 0u;
            (void)fl_plain_window_init();
        }
    }
    (void)fm1_lcd_init();
    fm1_input_init();
    fm1_uart1_midi_init(g_trs_ring, (uint32_t)sizeof(g_trs_ring)); /* BEFORE fm1_timer5_start() */
    fm1_adc_init();
    fm1_an.con = 0u;
    int32_t initial = fm1_adc_read(FM1_ADC_MASTER);
    if (initial >= 0) master_accept((uint16_t)initial);
}

void mhp_fm1_start_irqs(void)
{
    usb_start();
    fm1_timer5_start(isr_timer5, 4u);
    fm1_guard_lock_top();
    fm1_lcd_backlight(1u);
    fm1_irq_enable_all();

    fm1_delay_ms(30u);
    if (fm1_in.buttons & (1u << 13)) {
        mhp_fm1_show_banner("UPDATE MODE (REC)", "ENTERING UBOOT...", 0x001Fu);
        fm1_delay_ms(300u);
        mhp_boot_guard.pending = 0u; mhp_boot_guard.failed = 0u;
        usb_detach(); fm1_delay_ms(30u); fm1_clock_restore(); fm1_enter_uboot();
    }
}

void mhp_fm1_show_audio_err(void)
{
    mhp_fm1_show_banner("AUDIO INIT WARN", "CHECK CODEC", 0x8200u);
    for (uint32_t i = 0u; i < 20u; ++i) { fm1_wdt_feed(); fm1_delay_ms(50u); }
}

static void master_poll(uint32_t now)
{
    if (g_master_adc_pending) {
        if (fm1_adc_done()) {
            master_accept((uint16_t)fm1_adc_take());
            g_master_adc_pending = 0u; g_master_last_valid = now;
        } else if (now - g_master_last_poll >= 10u) {
            fm1_adc_abort(); g_master_adc_pending = 0u;
        }
    } else if (now - g_master_last_poll >= 10u) {
        g_master_last_poll = now;
        fm1_adc_start(FM1_ADC_MASTER, FM1_ADC_CON_SDK);
        g_master_adc_pending = 1u;
    }
    if (now - g_master_last_valid >= 500u) g_master_target = 0.0f;
}

void mhp_fm1_housekeeping(void)
{
    static uint32_t last_wdt_ms = 0u;
    uint32_t now = g_ms;
    master_poll(now);
    /* Feed WDT every 100 ms (avoids hammering blocking P33 serial bus -> enables fm1-live loop skip!) */
    if (now - last_wdt_ms >= 100u) {
        last_wdt_ms = now;
        fm1_wdt_feed();
    }
    usb_retry(now);
    ota_service();
    if (!g_boots_ok && now >= 2000u) {
        g_boots_ok = 1u;
        mhp_boot_guard.pending = 0u;
        mhp_boot_guard.failed = 0u;
    }
    if (usb.uboot_req) {
        usb.uboot_req = 0u;
        mhp_audio_silence_dma();
        mhp_boot_guard.pending = 0u;
        mhp_boot_guard.failed = 0u;
        usb_detach();
        fm1_delay_ms(30u);
        fm1_clock_restore();
        fm1_enter_uboot();
    }
    if (usb.ota_req) {
        usb.ota_req = 0u;
        if (g_flash_ok) {
            mhp_audio_silence_dma();
            ota_session();
            g_audio_muted = 0u;
        }
    }
}

/* Pure RAM 1ms idle poll: yields cleanly so fm1-live skips idle cycles at >5x real time! */
void mhp_fm1_wait_tick(void)
{
    uint32_t t = g_ms;
    while (g_ms == t) {
        __asm__ volatile("" ::: "memory");
    }
}
