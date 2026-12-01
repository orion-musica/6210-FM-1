/* SPDX-License-Identifier: GPL-3.0-only WITH GPL-3.0-linking-exception
 * Drum Peter - PETER ARR-1, a tiny arranger.
 *
 * Hold OCT - and OCT + together for about a second to switch it on or off.
 * While it runs the screen is black and names the model. A 659-parameter int8
 * network (tools/ai/train_arranger.py) chooses the next section and its length:
 * GROOVE, BUILD-UP, DROP, PEAK, CLIMAX, BREAK, BREAKDOWN. Every step of the four
 * drum tracks is rewritten from a snapshot taken at the start, just after the
 * playhead passes it, so a change sounds from that step's next turn. Switching
 * off writes the snapshot back. Included once by drum.inc.
 */
#include "ai_weights.h"
#ifdef FM1_HOST_TEST
#include <stdio.h>
#endif

enum { AI_GROOVE, AI_BUILD, AI_DROP, AI_PEAK, AI_CLIMAX, AI_BREAK, AI_BREAKDOWN, AI_SECTIONS };
static const char *const ai_names[AI_SECTIONS] = {
    "GROOVE", "BUILD-UP", "DROP", "PEAK", "CLIMAX", "BREAK", "BREAKDOWN"};
enum { AI_BD = 1, AI_SD = 2, AI_LT = 4, AI_MT = 8, AI_HT = 16, AI_RIM = 32, AI_CLAP = 64,
       AI_COW = 128, AI_CYM = 256, AI_OH = 512, AI_CH = 1024 };
enum { AI_PLAN = 8, AI_HOLD_MS = 800 };
static const uint8_t ai_lengths[4] = {2, 4, 8, 16};
/* Lengths each section may take (bits for 2, 4, 8, 16 bars), as in the training songs. */
static const uint8_t ai_allowed[AI_SECTIONS] = {14, 7, 12, 12, 6, 3, 12};
static struct groove_step ai_base[DP_TRACKS][64];
static struct { uint16_t start; uint8_t section, bars; } ai_plan[AI_PLAN];
static unsigned ai_plan_n, ai_restore, ai_was_clean, ai_playing, ai_cell, ai_combo, ai_combo_done;
static unsigned ai_kick, ai_snare, ai_hat, ai_saved_cursor, ai_saved_follow;
static unsigned ai_since_drop, ai_since_bd, ai_drops, ai_position;
static int ai_saved_octave;
static uint8_t ai_last[DP_TRACKS];
static uint32_t ai_abs, ai_seed, ai_combo_ms;

static uint32_t ai_hash(uint32_t x)
{
    x ^= ai_seed; x ^= x >> 16; x *= 0x7feb352dU; x ^= x >> 15; x *= 0x846ca68bU;
    return x ^ (x >> 16);
}
/* One forward pass, then a draw from the softmax of logits [first, first+count). */
static unsigned ai_pick(const int32_t *z, unsigned first, unsigned count, uint32_t r)
{
    int32_t top = z[first];
    for (unsigned i = 1; i < count; ++i) if (z[first + i] > top) top = z[first + i];
    uint32_t w[AI_SECTIONS], total = 0;
    for (unsigned i = 0; i < count; ++i) {
        /* 2^-bits, with bits in 1/64 steps: (top - z) / unit nats * 1.4427. */
        uint32_t bits = (uint32_t)(((int64_t)(top - z[first + i]) * 92) / AI_LOGIT_UNIT);
        w[i] = bits >= 16U * 64U ? 0U : ((0x10000U >> (bits >> 6)) * (128U - (bits & 63U))) >> 7;
        total += w[i];
    }
    uint32_t at = total ? r % total : 0;
    for (unsigned i = 0; i < count; ++i) {
        if (at < w[i]) return i;
        at -= w[i];
    }
    return 0;
}
static void ai_extend(void)
{
    unsigned last = ai_plan[ai_plan_n - 1].section, bars = ai_plan[ai_plan_n - 1].bars, length = 0;
    while (length < 3 && ai_lengths[length] != bars) ++length;
    int32_t x[AI_IN] = {0}, h[AI_HID], z[AI_OUT];
    x[last] = 127; x[7 + length] = 127;
    x[11] = (int32_t)((ai_since_drop < 64 ? ai_since_drop : 64) * 127 / 64);
    x[12] = (int32_t)((ai_since_bd < 128 ? ai_since_bd : 128) * 127 / 128);
    x[13] = (int32_t)((ai_drops < 4 ? ai_drops : 4) * 127 / 4);
    x[14] = (int32_t)((ai_position < 256 ? ai_position : 256) * 127 / 256);
    for (unsigned j = 0; j < AI_HID; ++j) {
        int32_t a = ai_b1[j];
        for (unsigned i = 0; i < AI_IN; ++i) a += x[i] * ai_w1[i * AI_HID + j];
        a = a < 0 ? 0 : a >> AI_SHIFT;
        h[j] = a > 32767 ? 32767 : a;
    }
    for (unsigned k = 0; k < AI_OUT; ++k) {
        int32_t a = ai_b2[k];
        for (unsigned j = 0; j < AI_HID; ++j) a += h[j] * ai_w2[j * AI_OUT + k];
        z[k] = a;
    }
    /* The counters describe the song before the section that just ended. */
    ai_since_drop += bars; ai_since_bd += bars; ai_position += bars;
    if (last == AI_DROP) { ai_since_drop = 0; ++ai_drops; }
    if (last == AI_BREAKDOWN) ai_since_bd = 0;
    uint32_t r = ai_hash(0x51ed27U + ai_plan[ai_plan_n - 1].start);
    unsigned next = ai_pick(z, 0, AI_SECTIONS, r);
    for (unsigned k = 0; k < 4; ++k)
        if (!((ai_allowed[next] >> k) & 1U)) z[7 + k] = INT32_MIN / 2;
    unsigned size = ai_lengths[ai_pick(z, 7, 4, r >> 7)];
    if (ai_plan_n == AI_PLAN) {
        memmove(ai_plan, ai_plan + 1, sizeof ai_plan[0] * (AI_PLAN - 1));
        --ai_plan_n;
    }
    ai_plan[ai_plan_n].start = (uint16_t)(ai_plan[ai_plan_n - 1].start + bars);
    ai_plan[ai_plan_n].section = (uint8_t)next;
    ai_plan[ai_plan_n].bars = (uint8_t)size;
    ++ai_plan_n;
#ifdef FM1_HOST_TEST
    printf("arr-1: bar %u %s, %u bars\n", ai_plan[ai_plan_n - 1].start, ai_names[next], size);
#endif
}
static void ai_reset_plan(void)
{
    ai_since_drop = ai_since_bd = ai_drops = ai_position = 0;
    ai_plan[0].start = 0; ai_plan[0].section = AI_GROOVE; ai_plan[0].bars = 8;
    ai_plan_n = 1;
}
/* Section of a bar: index into the plan, or the last one. */
static unsigned ai_find(unsigned bar)
{
    for (unsigned i = 0; i < ai_plan_n; ++i)
        if (bar < (unsigned)ai_plan[i].start + ai_plan[i].bars) return i;
    return ai_plan_n - 1;
}
/* What step q of track t plays at the absolute sixteenth "at". */
static uint16_t ai_target(unsigned t, unsigned q, uint32_t at, unsigned *velocity)
{
    const struct groove_step *s = &ai_base[t][q];
    unsigned m = s->drums, v = s->velocity ? s->velocity : 96U, empty = !m;
    unsigned bar = at / 16U, pos = at & 15U, i = ai_find(bar);
    unsigned b = bar - ai_plan[i].start, bars = ai_plan[i].bars, last = b + 1U >= bars;
    unsigned progress = (b * 16U + pos) * 16U / (bars * 16U); /* 0..15 through the section */
    uint32_t r = ai_hash(at * 4U + t);
    switch (ai_plan[i].section) {
    case AI_GROOVE:
        if ((b & 3U) == 3U && pos >= 12U && t == ai_snare && !(r & 3U)) { m |= AI_SD; if (empty) v = 88; }
        if (t == ai_hat && !(m & AI_CH) && !(r & 7U)) { m |= AI_CH; if (empty) v = 64; }
        break;
    case AI_BUILD:
        m &= ~AI_CYM;
        if (t == ai_snare) {
            unsigned every = progress < 8U ? 4U : progress < 12U ? 2U : 1U;
            if (!(pos % every)) { m |= AI_SD; v = 60U + progress * 4U; }
        }
        if (last && pos >= 8U) m &= ~(AI_BD | AI_OH);
        break;
    case AI_DROP:
        if (!b && !pos && t == ai_kick) { m |= AI_BD | AI_CYM; v = 127; }
        break;
    case AI_CLIMAX:
        if (!pos && t == ai_kick) { m |= AI_CYM; v = 127; }
        if (t == ai_snare) {
            if (last && !(pos & 1U)) { m |= AI_SD | AI_CLAP; v = 100U + pos * 2U; }
            else if ((b & 1U) && pos >= 12U) { m |= pos == 12U ? AI_HT : pos == 13U ? AI_MT : AI_LT; v = 110; }
        }
        __attribute__((fallthrough)); /* a climax is a peak with more */
    case AI_PEAK:
        if (t == ai_hat && (pos & 3U) == 2U) { m |= AI_OH; if (empty) v = 90; }
        if (t == ai_snare && (pos == 4U || pos == 12U)) m |= AI_CLAP;
        if (m & (AI_BD | AI_SD | AI_CLAP)) v = v + 16U > 127U ? 127U : v + 16U;
        break;
    case AI_BREAK:
        m &= ~(AI_BD | AI_SD | AI_CLAP | AI_LT | AI_MT | AI_HT | AI_CYM);
        if (last && pos >= 12U && t == ai_snare) { m |= AI_SD; v = 80U + (pos - 12U) * 12U; }
        break;
    default: /* breakdown: hats and small percussion only, thinner at first */
        m &= AI_CH | AI_OH | AI_RIM | AI_COW;
        if (b < bars / 2U && (pos & 1U)) m &= ~AI_CH;
        break;
    }
    *velocity = v > 127U ? 127U : v;
    return (uint16_t)m;
}
static void ai_write(unsigned t, unsigned q, unsigned m, unsigned v)
{
    struct groove_view now = {0};
    groove_get_view(t, q, &now);
    unsigned pads = groove_pad_count(t), have = now.step.drums, first = pads;
    for (unsigned p = 0; p < pads; ++p) {
        unsigned bit = 1U << p;
        if ((m & bit) && first == pads) first = p;
        if ((m ^ have) & bit) groove_sequence_edit(t, q, groove_pad_note(t, p), (m & bit) ? v : 0U);
    }
    if (first < pads && now.step.velocity != v) groove_sequence_edit(t, q, groove_pad_note(t, first), v);
}
static unsigned ai_track(unsigned t)
{
    return groove_pad_count(t) && groove_track_role(t) == GROOVE_TRACK_NORMAL;
}
/* The track that holds most of the given drums leads that part of the arrangement. */
static unsigned ai_lead(unsigned mask)
{
    unsigned best = 0, count = 0;
    for (unsigned t = 0; t < DP_TRACKS; ++t) {
        unsigned n = 0;
        for (unsigned q = 0; q < 64; ++q) n += (unsigned)__builtin_popcount(ai_base[t][q].drums & mask);
        if (ai_track(t) && n > count) { best = t; count = n; }
    }
    return best;
}
static void ai_switch(uint32_t now)
{
    blocked_keys |= previous_keys;
    cache->shown_page = ~0U;
    if (ai_on) { ai_on = 0; ai_restore = 1; ai_cell = 0; return; }
    ai_on = 1;
    if (ai_restore) { ai_restore = 0; return; } /* the snapshot is still the original */
    for (unsigned t = 0; t < DP_TRACKS; ++t)
        for (unsigned q = 0; q < 64; ++q) {
            struct groove_view v = {0};
            groove_get_view(t, q, &v);
            ai_base[t][q] = v.step;
        }
    ai_kick = ai_lead(AI_BD); ai_snare = ai_lead(AI_SD | AI_CLAP); ai_hat = ai_lead(AI_CH | AI_OH);
    ai_was_clean = !groove_project_dirty();
    ai_seed = now * 2654435761U + 6210U;
    ai_playing = 0;
    struct groove_view v = {0};
    groove_get_view(0, 0, &v);
    if (!v.playing) (void)post(0xfa, 0, 0, 1);
}
/* OCT - and OCT + held together. Returns 1 when the panel belongs to the arranger. */
static int ai_controls(const struct fm1_controls *c, uint32_t *pressed, uint32_t now)
{
    const uint32_t both = BUTTON(OCT_DOWN) | BUTTON(OCT_UP);
    if ((*pressed & both) && (c->buttons & both) != both) {
        ai_saved_cursor = cursor; ai_saved_follow = step_follow; ai_saved_octave = octave;
    }
    if ((c->buttons & both) == both) {
        if (!ai_combo) {
            /* The first of the two buttons already paged; take that back. */
            ai_combo = 1; ai_combo_done = 0; ai_combo_ms = now;
            if ((*pressed & both) != both) { cursor = ai_saved_cursor; step_follow = ai_saved_follow; octave = ai_saved_octave; }
        }
        if (!ai_combo_done && now - ai_combo_ms >= AI_HOLD_MS) { ai_combo_done = 1; ai_switch(now); }
        *pressed &= ~both;
        return 1;
    }
    ai_combo = 0;
    if (!ai_on) return 0;
    blocked_keys |= c->keys;
    *pressed &= BUTTON(PLAY); /* PLAY still starts and stops */
    return 1;
}
static void ai_poll(void)
{
    if (ai_restore) {
        /* Put the snapshot back, a few cells per poll. */
        for (unsigned n = 0; n < 24U && ai_cell < DP_TRACKS * 64U; ++ai_cell) {
            unsigned t = ai_cell / 64U, q = ai_cell % 64U;
            if (!ai_track(t)) continue;
            struct groove_view v = {0};
            groove_get_view(t, q, &v);
            if (v.step.drums != ai_base[t][q].drums ||
                (ai_base[t][q].drums && v.step.velocity != ai_base[t][q].velocity)) {
                ai_write(t, q, ai_base[t][q].drums, ai_base[t][q].velocity);
                ++n;
            }
        }
        if (ai_cell >= DP_TRACKS * 64U) {
            ai_restore = 0;
            groove_edit_forget_history(); /* undo must not step into the arranger's edits */
            if (ai_was_clean) groove_project_clean();
        }
        return;
    }
    if (!ai_on) return;
    struct groove_view v[DP_TRACKS];
    for (unsigned t = 0; t < DP_TRACKS; ++t) { memset(&v[t], 0, sizeof v[t]); groove_get_view(t, 0, &v[t]); }
    if (!v[0].playing) { ai_playing = 0; return; }
    if (!ai_playing) {
        ai_playing = 1;
        ai_abs = v[0].play_step & 15U;
        ai_reset_plan();
        for (unsigned t = 0; t < DP_TRACKS; ++t) ai_last[t] = v[t].play_step;
        return;
    }
    unsigned length0 = v[0].sequence_length ? v[0].sequence_length : 16U;
    ai_abs += (v[0].play_step + length0 - ai_last[0]) % length0;
    /* Plan far enough ahead for a 64-step track's next turn; forget old sections. */
    while ((unsigned)ai_plan[ai_plan_n - 1].start + ai_plan[ai_plan_n - 1].bars <= (ai_abs + 80U) / 16U) ai_extend();
    while (ai_plan_n > 1 && (unsigned)ai_plan[0].start + ai_plan[0].bars <= ai_abs / 16U) {
        memmove(ai_plan, ai_plan + 1, sizeof ai_plan[0] * (AI_PLAN - 1));
        --ai_plan_n;
    }
    for (unsigned t = 0; t < DP_TRACKS; ++t) {
        unsigned p = v[t].play_step, q = ai_last[t], length = v[t].sequence_length ? v[t].sequence_length : 16U;
        ai_last[t] = (uint8_t)p;
        if (!ai_track(t) || p >= length || q >= length) continue;
        /* Every step the playhead just left is rewritten for its next turn. */
        for (unsigned n = 0; q != p && n < length; q = (q + 1U) % length, ++n) {
            unsigned velocity, mask = ai_target(t, q, ai_abs + (q + length - p) % length, &velocity);
            ai_write(t, q, mask, velocity);
        }
    }
}
static void ai_center(unsigned y, const char *s, unsigned scale, uint16_t color)
{
    unsigned w = (unsigned)strlen(s) * 6U * scale;
    text(w < 240U ? (240U - w) / 2U : 0U, y, s, scale, color, 0x0000);
}
static void ai_draw(void)
{
    const uint16_t white = 0xffff, grey = 0x8410;
    if (cache->hlv[0] != 1U) {
        cache->hlv[0] = 1U;
        paint_fill(0, 0, 240, 240, 0x0000);
        ai_center(40, "ARR-1", 4, white);
        ai_center(80, "PETER ARRANGER", 2, white);
        ai_center(104, "TINY INT8 NEURAL NET / 2026", 1, white);
        char line[40] = "", digits[12];
        decimal(digits, AI_PARAMS, 1); strcat(line, digits); strcat(line, " PARAMETERS / ");
        decimal(digits, AI_BYTES, 1); strcat(line, digits); strcat(line, " BYTES");
        ai_center(116, line, 1, white);
        ai_center(136, "IS IN CONTROL", 1, white);
        ai_center(226, "HOLD OCT- + OCT+ TO HAND BACK", 1, grey);
    }
    if (!ai_playing || !ai_plan_n) {
        if (cache->hlv[1] == 3U) return;
        cache->hlv[1] = 3U;
        paint_fill(0, 164, 240, 52, 0x0000);
        ai_center(180, "PRESS PLAY", 2, white);
        return;
    }
    unsigned i = ai_find(ai_abs / 16U), b = ai_abs / 16U - ai_plan[i].start;
    unsigned next = i + 1U < ai_plan_n ? ai_plan[i + 1U].section : AI_SECTIONS;
    uint32_t sig = 4U | (ai_plan[i].section << 2) | (b << 6) | ((uint32_t)ai_plan[i].bars << 12) | (next << 20);
    if (cache->hlv[1] == sig) return;
    cache->hlv[1] = sig;
    paint_fill(0, 164, 240, 52, 0x0000);
    ai_center(168, ai_names[ai_plan[i].section], 3, white);
    char line[40] = "BAR ", digits[12];
    decimal(digits, (int)b + 1, 1); strcat(line, digits); strcat(line, "/");
    decimal(digits, ai_plan[i].bars, 1); strcat(line, digits);
    if (next < AI_SECTIONS) { strcat(line, "  NEXT "); strcat(line, ai_names[next]); }
    ai_center(200, line, 1, white);
}
