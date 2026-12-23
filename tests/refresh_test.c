/*
 * refresh_test.c -- local-only partial refresh cadence.
 *
 * UI screens keep a counter of consecutive partial updates and promote the
 * N-th one to a full GC16 clear so text/overlays do not accumulate ghosting.
 */

#include <stdio.h>

#include "lr.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

int main(void)
{
    int count = 0;
    int i;

    for (i = 1; i <= 7; i++) {
        expect(!lr_refresh_local_full(&count, 8),
               "local updates before the cadence stay partial");
        expect(count == i, "counter advances");
    }
    expect(lr_refresh_local_full(&count, 8),
           "the 8th local update is a full clear");
    expect(count == 0, "counter resets after a full clear");
    expect(!lr_refresh_local_full(&count, 8),
           "the next local update is partial again");

    expect(lr_refresh_local_full(&count, 1), "every=1 clears every time");
    expect(count == 0, "every=1 resets the counter");

    count = 3;
    expect(!lr_refresh_local_full(&count, 0), "every=0 never clears");
    expect(!lr_refresh_local_full(&count, -4),
           "negative cadence never clears");
    expect(count == 3, "disabled cadence leaves the counter alone");

    expect(!lr_refresh_local_full(NULL, 8), "NULL counter is safe");

    if (g_fail) {
        printf("%d failure(s)\n", g_fail);
        return 1;
    }
    printf("refresh: ok\n");
    return 0;
}
