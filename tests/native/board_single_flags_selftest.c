#include <stdio.h>
#include <string.h>
#include "game/gamework.h"
#include "game/mgdata.h"

u32 lbl_802669D0[3];
#include "board_subject.inc"
#define CHECK(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(void)
{
    for (int bit = 0; bit < 96; ++bit) {
        memset(lbl_802669D0, 0, sizeof(lbl_802669D0));
        CHECK(!fn_8003D12C(601 + bit));
        CHECK(fn_8003D0E4(601 + bit) == bit);
        CHECK(fn_8003D12C(601 + bit));
        for (int word = 0; word < 3; ++word)
            CHECK(lbl_802669D0[word] == (word == bit / 32 ? 1u << (bit % 32) : 0));
    }
    u32 before[3];
    memcpy(before, lbl_802669D0, sizeof(before));
    CHECK(fn_8003D0E4(601 - 1) == -1);
    CHECK(fn_8003D0E4(601 + 96) == 96);
    CHECK(!fn_8003D12C(601 - 1));
    CHECK(!fn_8003D12C(601 + 96));
    CHECK(!memcmp(before, lbl_802669D0, sizeof(before)));
    CHECK(!GWMgCustomGet(601));
    puts("Single recovered flag API and custom-list stub: PASS");
    return 0;
}
