// =====================================================================
//  Tux Racer  --  in-race readouts (see hud.h)
// =====================================================================

#include "hud.h"

#include <stdio.h>
#include <string.h>

#include "game.h"        // game_format_time*, GAME_FULL_SPEED equivalent
#include "records.h"
#include "se_direct565.h"
#include "se_text.h"

// Speed the bar is full at. Same reference game.c uses for the hum volume,
// so the bar and the sound say the same thing about the same run.
#define HUD_FULL_SPEED 18.0f

#define COL_TIME   0xFFFFFF6Bu   // yellow, the engine's menu highlight
#define COL_TEXT   0xFFFFFFFFu
#define COL_DIM    0xFFB8B8C0u
#define COL_WARN   0xFFF71FF1u   // red, "you are fast"

#define MARGIN     10.0f
#define TIME_H     30.0f
#define INFO_H     20.0f
#define SMALL_H    16.0f
#define MSG_H      26.0f
#define BAR_W      120.0f
#define BAR_H      10.0f

static void text_left(pax_buf_t* fb, float x, float y, float h, pax_col_t col,
                      char const* s) {
    rendertext_draw(fb, col, NULL, h, x, y, s);
}

static void text_right(pax_buf_t* fb, float right_edge, float y, float h,
                       pax_col_t col, char const* s) {
    pax_vec2f const sz = rendertext_size(NULL, h, s);
    rendertext_draw(fb, col, NULL, h, right_edge - sz.x, y, s);
}

static void text_center(pax_buf_t* fb, float cx, float y, float h, pax_col_t col,
                        char const* s) {
    pax_vec2f const sz = rendertext_size(NULL, h, s);
    rendertext_draw(fb, col, NULL, h, cx - sz.x * 0.5f, y, s);
}

static void dim(pax_buf_t* fb, float x, float y, float w, float h) {
    int const x0 = (int)x, y0 = (int)y;
    int const pw = (int)w, ph = (int)h;
    if (pw <= 0 || ph <= 0) return;
    direct_565_dim_rect((uint16_t*)pax_buf_get_pixels(fb), fb->reverse_endianness,
                        x0, y0, pw, ph);
}

// ------------------------------------------------------------------
// Clock + herring count + best time, top left
// ------------------------------------------------------------------
static void draw_clock_block(pax_buf_t* fb, game_t const* g) {
    char time[16], herr[24], best[40];
    game_format_time(time, sizeof(time), g->time);
    snprintf(herr, sizeof(herr), "Herring x %03d", g->herrings);

    uint32_t const best_cs = records_best_time_cs(g->course_index);
    bool const has_best = best_cs != 0u;
    if (has_best) {
        char t[16];
        game_format_time_cs(t, sizeof(t), best_cs);
        snprintf(best, sizeof(best), "best %s / %d herring", t,
                 records_best_herring(g->course_index));
    } else {
        snprintf(best, sizeof(best), "no best time yet");
    }

    pax_vec2f const sz_time = rendertext_size(NULL, TIME_H, time);
    pax_vec2f const sz_herr = rendertext_size(NULL, INFO_H, herr);
    pax_vec2f const sz_best = rendertext_size(NULL, SMALL_H, best);

    float w = sz_time.x;
    if (sz_herr.x > w) w = sz_herr.x;
    if (sz_best.x > w) w = sz_best.x;
    w += 2.0f * MARGIN;
    float const h = TIME_H + INFO_H + SMALL_H + 3.0f * MARGIN;

    dim(fb, 0.0f, 0.0f, w, h);

    float y = MARGIN;
    text_left(fb, MARGIN, y, TIME_H, COL_TIME, time);
    y += TIME_H;
    text_left(fb, MARGIN, y, INFO_H, COL_TEXT, herr);
    y += INFO_H;
    text_left(fb, MARGIN, y, SMALL_H, has_best ? COL_DIM : COL_WARN, best);
}

// ------------------------------------------------------------------
// Speed bar + distance left, top right
// ------------------------------------------------------------------
static void draw_speed_block(pax_buf_t* fb, game_t const* g) {
    float const fbw = pax_buf_get_widthf(fb);

    char speed[24], dist[24];
    float const v = phys_speed(&g->phys);
    snprintf(speed, sizeof(speed), "%.1f m/s", v);
    snprintf(dist, sizeof(dist), "%.0f m to finish", game_distance_left());

    pax_vec2f const sz_speed = rendertext_size(NULL, INFO_H, speed);
    pax_vec2f const sz_dist  = rendertext_size(NULL, SMALL_H, dist);

    float w = BAR_W;
    if (sz_speed.x > w) w = sz_speed.x;
    if (sz_dist.x > w)  w = sz_dist.x;
    w += 2.0f * MARGIN;
    float const h = INFO_H + BAR_H + SMALL_H + 3.0f * MARGIN;
    float const x0 = fbw - w;

    dim(fb, x0, 0.0f, w, h);

    float const right = x0 + w - MARGIN;
    float y = MARGIN;

    float norm = v / HUD_FULL_SPEED;
    if (norm < 0.0f) norm = 0.0f;
    if (norm > 1.0f) norm = 1.0f;
    text_right(fb, right, y, INFO_H, norm > 0.8f ? COL_WARN : COL_TIME, speed);
    y += INFO_H;

    // Track, then the filled part. The fill is inset by a pixel so the
    // unfilled track stays visible at the right edge as the remaining headroom.
    pax_simple_rect(fb, 0xFF303038u, x0 + MARGIN, y, BAR_W, BAR_H);
    float const fill = (BAR_W - 2.0f) * norm;
    if (fill > 0.0f) {
        pax_simple_rect(fb, norm > 0.8f ? COL_WARN : COL_TIME,
                        x0 + MARGIN + 1.0f, y + 1.0f, fill, BAR_H - 2.0f);
    }
    y += BAR_H;

    text_right(fb, right, y, SMALL_H, COL_DIM, dist);
}

// ------------------------------------------------------------------
// Transient message, bottom centre
// ------------------------------------------------------------------
static void draw_message(pax_buf_t* fb, game_t const* g) {
    if (!g->message[0] || g->message_left <= 0.0f) return;

    float const fbw = pax_buf_get_widthf(fb);
    float const fbh = pax_buf_get_heightf(fb);

    pax_vec2f const sz = rendertext_size(NULL, MSG_H, g->message);
    float const w = sz.x + 2.0f * MARGIN;
    float const h = MSG_H + 2.0f * MARGIN;
    float const x = (fbw - w) * 0.5f;
    float const y = fbh - h - MARGIN;

    dim(fb, x, y, w, h);
    // Fades out with the remaining time instead of vanishing between frames.
    pax_col_t col = COL_TIME;
    if (g->message_left < GAME_TOAST_SECONDS * 0.5f) col = COL_DIM;
    text_center(fb, fbw * 0.5f, y + MARGIN, MSG_H, col, g->message);
}

void hud_draw(pax_buf_t* fb, game_t const* g) {
    if (!fb || !g) return;
    draw_clock_block(fb, g);
    draw_speed_block(fb, g);
    draw_message(fb, g);
}
