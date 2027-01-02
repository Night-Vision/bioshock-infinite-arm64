#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bs_lzo1x.h"

/* Helper to emit an LZO1X literal-only stream + EOF marker and verify round-trip. */
static void test_initial_literals(void) {
    /* Case 1: *ip > 17 with t < 4 (t = 3 -> *ip = 20), goes through match_next -> EOF. */
    {
        const uint8_t in[] = { 20, 'A', 'B', 'C', 0x11, 0x00, 0x00 };
        uint8_t out[16] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 3u);
        assert(memcmp(out, "ABC", 3) == 0);
    }
    /* Case 2: *ip > 17 with t >= 4 (t = 5 -> *ip = 22), goes through first_literal_run -> EOF. */
    {
        const uint8_t in[] = { 22, 'H', 'e', 'l', 'l', 'o', 0x11, 0x00, 0x00 };
        uint8_t out[16] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 5u);
        assert(memcmp(out, "Hello", 5) == 0);
    }
    /* Case 3: Standard literal run (t = 1 -> 4 literals) + EOF. */
    {
        const uint8_t in[] = { 1, 'W', 'X', 'Y', 'Z', 0x11, 0x00, 0x00 };
        uint8_t out[16] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 4u);
        assert(memcmp(out, "WXYZ", 4) == 0);
    }
    /* Case 4: Extended literal run (t == 0, one 0x00 extension -> 255 + 15 + 1 + 3 = 274 bytes). */
    {
        uint8_t in[3 + 274 + 3];
        in[0] = 0;
        in[1] = 0;
        in[2] = 1;
        for (size_t i = 0; i < 274; i++) in[3 + i] = (uint8_t)(i & 0xffu);
        in[3 + 274 + 0] = 0x11;
        in[3 + 274 + 1] = 0x00;
        in[3 + 274 + 2] = 0x00;
        uint8_t out[300] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 274u);
        assert(memcmp(out, in + 3, 274) == 0);
    }
}

static void test_m1_m2_m3_m4_and_rle(void) {
    /* M2 match + trailing literals (1..3) + M1 match after match_done:
     * Emit 4 literals "ABCD" (*ip = 21 -> t=4 -> first_literal_run),
     * M2 match: len=4 ((t>>5)=3 -> 0x60), dist=4 (1 + ((t>>2)&7)=3 -> t=0x6c, next=0x00),
     * trailing literals = 2 (t & 3 == 2 -> t = 0x6e): trailing "XY",
     * M1 match after match_done: len=2, dist=2 (t=0x04, next=0x00, trailing=0),
     * EOF.
     * Expected: "ABCD" + "ABCD" + "XY" + "XY" = "ABCDABCDXYXY" (12 bytes). */
    {
        const uint8_t in[] = {
            21, 'A', 'B', 'C', 'D',
            0x6e, 0x00, 'X', 'Y',
            0x04, 0x00,
            0x11, 0x00, 0x00
        };
        uint8_t out[32] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 12u);
        assert(memcmp(out, "ABCDABCDXYXY", 12) == 0);
    }

    /* M3 RLE overlapping copy with dist=1 (memset path) and dist=3 (byte-loop overlap):
     * Emit 3 literals "abc" (*ip=20 -> match_next),
     * M3 match: t=32+10=42 -> len=12, dist=1 (ip0=0x00, ip1=0x00 -> dist=1, trailing=0) -> repeats 'c' 12 times,
     * M3 match: t=32+9=41 -> len=11, dist=3 (ip0=0x08, ip1=0x00 -> dist=3, trailing=0) after emitting "123":
     * Let's emit "123" via trailing=3 on the first M3! ip0=0x03 -> dist=1, trailing=3, literals "123",
     * then M3: t=32+7=39 -> len=9, dist=3 (ip0=0x08, ip1=0x00, trailing=0) -> "123123123",
     * EOF. */
    {
        const uint8_t in[] = {
            20, 'a', 'b', 'c',
            42, 0x03, 0x00, '1', '2', '3',
            39, 0x08, 0x00,
            0x11, 0x00, 0x00
        };
        uint8_t out[64] = {0};
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == 3u + 12u + 3u + 9u);
        assert(memcmp(out, "abccccccccccccc123123123123", 27) == 0);
    }

    /* M1 after first_literal_run (dist = 2049..3072, len = 3) + M4 match (dist = 16385, len = 5):
     * Emit 16386 literals via extended literal run:
     * 16386 = t + 3 -> t = 16383 = 64 * 255 + 15 + 48 -> 64 zero bytes then 48.
     * Then first_literal_run sees M1: t = 0x00, next = 0x00 -> dist = 2049, len = 3, trailing = 0.
     * Then M4: t = 16 + 3 = 19 (hi_bit=0, len=3+2=5), ip0 = 0x04 (dist_pre=1, trailing=0), ip1 = 0x00 -> dist = 0x4001 = 16385.
     * Then EOF. */
    {
        const size_t lit_n = 16386u;
        size_t in_cap = 1 + 64 + 1 + lit_n + 2 + 3 + 3;
        uint8_t* in = (uint8_t*)malloc(in_cap);
        uint8_t* out = (uint8_t*)malloc(lit_n + 32u);
        assert(in && out);
        size_t p = 0;
        in[p++] = 0;
        for (int i = 0; i < 64; i++) in[p++] = 0;
        in[p++] = 48;
        for (size_t i = 0; i < lit_n; i++) in[p++] = (uint8_t)((i * 37u + 11u) & 0xffu);
        /* M1 after first_literal_run: dist = 2049, len = 3, trailing = 0 */
        in[p++] = 0x00;
        in[p++] = 0x00;
        /* M4 match: len = 5, dist = 16385, trailing = 0 */
        in[p++] = 19;
        in[p++] = 0x04;
        in[p++] = 0x00;
        /* EOF */
        in[p++] = 0x11;
        in[p++] = 0x00;
        in[p++] = 0x00;
        assert(p == in_cap);

        size_t out_len = lit_n + 32u;
        int rc = bs_lzo1x_decompress_safe(in, p, out, &out_len);
        assert(rc == BS_LZO_E_OK);
        assert(out_len == lit_n + 3u + 5u);
        /* Verify M1 copied out[lit_n - 2049 .. +3] */
        assert(memcmp(out + lit_n, out + lit_n - 2049u, 3u) == 0);
        /* Verify M4 copied out[lit_n + 3 - 16385 .. +5] */
        assert(memcmp(out + lit_n + 3u, out + lit_n + 3u - 16385u, 5u) == 0);
        free(in);
        free(out);
    }
}

static void test_error_codes(void) {
    /* Input overrun: too short */
    {
        const uint8_t in[] = { 0x11, 0x00 };
        uint8_t out[16];
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_INPUT_OVERRUN);
    }
    /* Output overrun: dst capacity smaller than output */
    {
        const uint8_t in[] = { 22, 'H', 'e', 'l', 'l', 'o', 0x11, 0x00, 0x00 };
        uint8_t out[4];
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_OUTPUT_OVERRUN);
    }
    /* Lookbehind overrun: M2 dist=100 when only 4 bytes written */
    {
        const uint8_t in[] = { 21, 'A', 'B', 'C', 'D', 0x60, 0x10, 0x11, 0x00, 0x00 };
        uint8_t out[32];
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_LOOKBEHIND_OVERRUN);
    }
    /* Input not consumed: extra trailing byte after EOF */
    {
        const uint8_t in[] = { 20, 'A', 'B', 'C', 0x11, 0x00, 0x00, 0x99 };
        uint8_t out[16];
        size_t out_len = sizeof(out);
        int rc = bs_lzo1x_decompress_safe(in, sizeof(in), out, &out_len);
        assert(rc == BS_LZO_E_INPUT_NOT_CONSUMED);
        assert(out_len == 3u);
    }
    /* Fuzz corrupted/truncated inputs under ASan/UBSan */
    {
        uint32_t rng = 0x12345678u;
        uint8_t in[128];
        uint8_t out[256];
        for (int iter = 0; iter < 5000; iter++) {
            size_t len = (size_t)(rng % sizeof(in));
            for (size_t i = 0; i < len; i++) {
                rng = rng * 1664525u + 1013904223u;
                in[i] = (uint8_t)(rng >> 24);
            }
            size_t out_len = sizeof(out);
            int rc = bs_lzo1x_decompress_safe(in, len, out, &out_len);
            assert(out_len <= sizeof(out));
            (void)rc;
        }
    }
}

int main(void) {
    test_initial_literals();
    test_m1_m2_m3_m4_and_rle();
    test_error_codes();
    printf("PASS test_lzo1x_native\n");
    return 0;
}
