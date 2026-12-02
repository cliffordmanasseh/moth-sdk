/* SPDX-License-Identifier: MIT */
/* Host tests for libplay/src/encoder_core.c.  No hardware. */
#include <stdio.h>
#include <string.h>

#include "encoder_core.h"

static int failures;

#define CHECK(c, ...) do { \
    if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
                printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static void test_average(void)
{
    uint16_t s[16];
    for (int i = 0; i < 16; i++) s[i] = 1000;
    CHECK(encoder_average16(s, 16) == 1000, "average constant");
    for (int i = 0; i < 16; i++) s[i] = (uint16_t)i;
    CHECK(encoder_average16(s, 16) == 8, "average 0..15 = %d",
          encoder_average16(s, 16));
    CHECK(encoder_average16(s, 15) == 0, "average accepts only 16");
}

static void test_filter_forward(void)
{
    encoder_filter_t f;
    encoder_filter_reset(&f, 6);
    CHECK(encoder_filter_step(&f, 0) == 0, "zero");
    CHECK(encoder_filter_step(&f, 40) == 0, "40");
    CHECK(encoder_filter_step(&f, 80) == 1, "80 should step");
    CHECK(f.steps == 1, "steps %d", f.steps);
    CHECK(encoder_filter_step(&f, 120) == 1, "120 should step");
    CHECK(f.steps == 2, "steps %d", f.steps);
    CHECK(encoder_filter_step(&f, 160) == 1, "160 should step");
    CHECK(f.steps == 3, "steps %d", f.steps);
}

static void test_filter_reverse(void)
{
    encoder_filter_t f;
    encoder_filter_reset(&f, 6);
    encoder_filter_step(&f, 0);
    encoder_filter_step(&f, 40);
    encoder_filter_step(&f, 80);
    encoder_filter_step(&f, 120);
    CHECK(encoder_filter_step(&f, 80) == 0, "reverse 80");
    CHECK(encoder_filter_step(&f, 40) == -1, "reverse 40 should step");
    CHECK(f.steps == 1, "steps %d", f.steps);
}

static void test_filter_idle(void)
{
    encoder_filter_t f;
    encoder_filter_reset(&f, 6);
    encoder_filter_step(&f, 0);
    encoder_filter_step(&f, 40);
    CHECK(encoder_filter_step(&f, 0) == 0, "idle");
    CHECK(f.hist[0] == 0 && f.hist[1] == 40, "history %d %d %d",
          f.hist[0], f.hist[1], f.hist[2]);
}

static void test_quadrature(void)
{
    encoder_quad_t q;
    encoder_quad_reset(&q);
    CHECK(encoder_quad_step(&q, 0, 0) == 0, "00");
    CHECK(encoder_quad_step(&q, 0, 1) == 0, "01");
    CHECK(encoder_quad_step(&q, 1, 1) == 0, "11");
    CHECK(encoder_quad_step(&q, 1, 0) == 0, "10");
    CHECK(encoder_quad_step(&q, 0, 0) == 1, "00 closes +1");
    CHECK(q.detents == 1, "detents %d", q.detents);

    encoder_quad_reset(&q);
    CHECK(encoder_quad_step(&q, 0, 0) == 0, "rev 00");
    CHECK(encoder_quad_step(&q, 1, 0) == 0, "rev 10");
    CHECK(encoder_quad_step(&q, 1, 1) == 0, "rev 11");
    CHECK(encoder_quad_step(&q, 0, 1) == 0, "rev 01");
    CHECK(encoder_quad_step(&q, 0, 0) == -1, "rev 00 closes -1");
    CHECK(q.detents == -1, "detents %d", q.detents);
}

static void test_quadrature_noise(void)
{
    encoder_quad_t q;
    encoder_quad_reset(&q);
    for (int i = 0; i < 20; i++) {
        CHECK(encoder_quad_step(&q, 0, 0) == 0, "bounce %d", i);
    }
    CHECK(q.detents == 0, "noise made a detent");
}

static void test_quadrature_many(void)
{
    encoder_quad_t q;
    encoder_quad_reset(&q);
    for (int d = 0; d < 3; d++) {
        encoder_quad_step(&q, 0, 1);
        encoder_quad_step(&q, 1, 1);
        encoder_quad_step(&q, 1, 0);
        encoder_quad_step(&q, 0, 0);
    }
    CHECK(q.detents == 3, "three detents = %d", q.detents);
}

/* Golden values for encoder_map_ab(a, b) across quadrants and edge cases. */
static void test_map_default(void)
{
    static const struct { uint16_t a, b, want; } cases[] = {
        { 0x800, 0x800, 0x0400 },
        { 0x800, 0x7ff, 0x0400 },
        { 0x7ff, 0x800, 0x0400 },
        { 0xfff, 0xfff, 0x0432 },
        { 0x000, 0x000, 0x0c32 },
        { 0x000, 0xfff, 0x03ce },
        { 0xfff, 0x000, 0x0bce },
        { 0x333, 0x800, 0x01b7 },
        { 0x800, 0x333, 0x0bff },
        { 0xccc, 0x800, 0x0648 },
        { 0x800, 0xccc, 0x0400 },
        { 0x999, 0x800, 0x04c2 },
        { 0x800, 0x999, 0x0400 },
        { 0x400, 0x400, 0x0de6 },
        { 0xc00, 0xc00, 0x05e7 },
        { 0x123, 0x456, 0x0e41 },
        { 0xabc, 0xdef, 0x054d },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint16_t got = encoder_map_ab(cases[i].a, cases[i].b);
        CHECK(got == cases[i].want, "map %03x/%03x = %03x want %03x",
              cases[i].a, cases[i].b, got, cases[i].want);
    }
}

/* encoder_map_ab() on recorded main-encoder ADC pairs (raw 16-bit >> 4). */
static void test_map_adc_samples(void)
{
    static const struct { uint16_t a, b, want; } cases[] = {
        { 432, 1643, 3902 },
        { 433, 1929, 4038 },
        { 281, 2036, 4089 },
        { 2914, 2208, 1436 },
        { 433, 1806, 3980 },
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        uint16_t got = encoder_map_ab(cases[i].a, cases[i].b);
        CHECK(got == cases[i].want, "map %u/%u = %u want %u",
              cases[i].a, cases[i].b, got, cases[i].want);
    }
}

/* Main-encoder history: a full quadrature cycle is four
 * edges; one direction gives +1, the other -1. */
static void test_quad_history(void)
{
    static const int fwd[4][2] = { {0,0}, {1,0}, {1,1}, {0,1} };
    static const int rev[4][2] = { {0,0}, {0,1}, {1,1}, {1,0} };
    uint8_t ha = 0, hb = 0;
    int steps = 0;
    for (int c = 0; c < 5; c++)
        for (int i = 0; i < 4; i++)
            steps += encoder_quad_history_step(&ha, &hb, fwd[i][0], fwd[i][1]);
    CHECK(steps == 4, "history forward 5 cycles = %d", steps);

    ha = hb = 0;
    steps = 0;
    for (int c = 0; c < 5; c++)
        for (int i = 0; i < 4; i++)
            steps += encoder_quad_history_step(&ha, &hb, rev[i][0], rev[i][1]);
    CHECK(steps == -4, "history reverse 5 cycles = %d", steps);

    ha = hb = 0;
    for (int i = 0; i < 8; i++)
        encoder_quad_history_step(&ha, &hb, 0, 0);
    CHECK(ha == 0 && hb == 0, "history idle stays 0");
}

int main(void)
{
    test_average();
    test_map_default();
    test_map_adc_samples();
    test_filter_forward();
    test_filter_reverse();
    test_filter_idle();
    test_quadrature();
    test_quadrature_noise();
    test_quadrature_many();
    test_quad_history();
    if (failures) {
        printf("encoder-test: %d failures\n", failures);
        return 1;
    }
    printf("encoder-test: all checks passed\n");
    return 0;
}
