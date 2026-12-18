// Device-free checks for the DM_UPSCALER replacement rules (nvn_upscaler.h):
// mode parsing, profile key matching, push-constant rectangles and FSR 1's
// alignment/non-shrinking rules.
#include "graphics/nvn/nvn_upscaler.h"
#include <stdio.h>

static int checks = 0;
#define CHECK(x) do { checks++; if (!(x)) { printf("FAIL: %s (line %d)\n", #x, __LINE__); return 1; } } while (0)

static nvn_up_rect rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    return (nvn_up_rect){x, y, w, h};
}

int main(void) {
    int bad = 0;
    CHECK(nvn_up_parse(NULL, &bad) == NVN_UP_GAME && !bad);
    CHECK(nvn_up_parse("", &bad) == NVN_UP_GAME && !bad);
    CHECK(nvn_up_parse("game", &bad) == NVN_UP_GAME && !bad);
    CHECK(nvn_up_parse("linear", &bad) == NVN_UP_LINEAR && !bad);
    CHECK(nvn_up_parse("bilinear", &bad) == NVN_UP_LINEAR && !bad);
    CHECK(nvn_up_parse("fsr1", &bad) == NVN_UP_FSR1 && !bad);
    CHECK(nvn_up_parse("amd-fsr1", &bad) == NVN_UP_FSR1 && !bad);
    CHECK(nvn_up_parse("probe", &bad) == NVN_UP_PROBE && !bad);
    CHECK(nvn_up_parse("metalfx", &bad) == NVN_UP_GAME && bad);
    CHECK(nvn_up_parse("fsr1x", &bad) == NVN_UP_GAME && bad);

    CHECK(nvn_up_named("", "0123456789abcdef") == 0);
    CHECK(nvn_up_named("0123456789abcdef", "0123456789abcdef") == 1);
    CHECK(nvn_up_named("aa00000000000000,0123456789abcdef,bb", "0123456789abcdef") == 1);
    CHECK(nvn_up_named("0123456789abcdef,bb", "0123456789abcd") == 0);
    CHECK(nvn_up_named("0123456789abcdef0,bb", "0123456789abcdef") == 0);

    CHECK(nvn_up_keylist_count(NULL) == 0);
    CHECK(nvn_up_keylist_count("") == 0);
    CHECK(nvn_up_keylist_count("0123456789abcdef") == 1);
    CHECK(nvn_up_keylist_count("0123456789abcdef,aa00000000000000") == 2);
    CHECK(nvn_up_keylist_count("0123456789abcdef,") == 0);
    CHECK(nvn_up_keylist_count(",0123456789abcdef") == 0);
    CHECK(nvn_up_keylist_count("0123456789abcde") == 0);
    CHECK(nvn_up_keylist_count("0123456789abcdef0") == 0);
    CHECK(nvn_up_keylist_count("0123456789ABCDEF") == 0);
    CHECK(nvn_up_keylist_count("0123456789abcdef,xyz") == 0);

    nvn_up_rect r;
    const uint32_t good[4] = {0, 0, 7, 7};
    CHECK(nvn_up_rect_parse(good, 8, 8, &r) && r.x == 0 && r.y == 0 && r.w == 8 && r.h == 8);
    const uint32_t off[4] = {4, 3, 2, 1};
    CHECK(nvn_up_rect_parse(off, 8, 8, &r) && r.x == 4 && r.y == 3 && r.w == 3 && r.h == 2);
    const uint32_t overflow[4] = {1, 0, 7, 7};
    CHECK(!nvn_up_rect_parse(overflow, 8, 8, &r));   // x + (last+1) == 9 > 8
    const uint32_t empty[4] = {0, 0, 7, 7};
    CHECK(!nvn_up_rect_parse(empty, 0, 8, &r));
    const uint32_t huge[4] = {0, 0, UINT32_MAX, 0};
    CHECK(!nvn_up_rect_parse(huge, 8, 8, &r));

    nvn_up_rect in = rect(0, 0, 683, 384), out = rect(0, 0, 2048, 1152);
    CHECK(nvn_up_accept(in, out));
    CHECK(!nvn_up_accept(out, in));
    CHECK(!nvn_up_accept(in, in));
    CHECK(nvn_up_accept(rect(0, 0, 683, 384), rect(0, 0, 683, 768)));
    CHECK(nvn_up_fsr_rects(in, out));
    CHECK(!nvn_up_fsr_rects(rect(1, 0, 683, 384), out));
    CHECK(!nvn_up_fsr_rects(in, rect(0, 1, 2048, 1152)));
    CHECK(!nvn_up_fsr_rects(in, rect(0, 0, 600, 300)));

    CHECK(nvn_up_sharpness(NULL, &bad) == 0.25f && !bad);
    CHECK(nvn_up_sharpness("", &bad) == 0.25f && !bad);
    CHECK(nvn_up_sharpness("0", &bad) == 0.0f && !bad);
    CHECK(nvn_up_sharpness("1.5", &bad) == 1.5f && !bad);
    CHECK(nvn_up_sharpness("8", &bad) == 8.0f && !bad);
    CHECK(nvn_up_sharpness("9", &bad) == 0.25f && bad);
    CHECK(nvn_up_sharpness("-0.1", &bad) == 0.25f && bad);
    CHECK(nvn_up_sharpness("0.25x", &bad) == 0.25f && bad);
    CHECK(nvn_up_sharpness("nan", &bad) == 0.25f && bad);
    CHECK(nvn_up_sharpness("inf", &bad) == 0.25f && bad);

    printf("Nvn upscaler rules passed (%d checks)\n", checks);
    return 0;
}
