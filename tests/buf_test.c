/*
 * buf_test.c — the lr_buf terminator invariant.
 *
 * Request bodies and chapter URLs are built with lr_buf and then handed to
 * strlen()/write(). A fresh malloc is zeroed on the CI runner, so a missing
 * terminator went unnoticed there while the Kindle's dirty heap turned it into
 * a Content-Length full of garbage and the server answered 400. The heap is
 * poisoned here before the buffers are built.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lr.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

static void poison_heap(void)
{
    unsigned char *p[64];
    size_t i;

    for (i = 0; i < 64; i++) {
        p[i] = lr_xmalloc(256);
        memset(p[i], 0xAA, 256);
    }
    for (i = 0; i < 64; i++) {
        free(p[i]);
    }
}

int main(void)
{
    lr_buf b;
    size_t i;

    poison_heap();

    lr_buf_init(&b);
    lr_buf_adds(&b, "{\"username\":\"wu\",\"password\":\"x\"}");
    expect(b.len == strlen(b.p), "adds leaves a terminator");
    expect(b.p[b.len] == '\0', "terminator sits at len");

    lr_buf_addc(&b, '!');
    expect(b.len == strlen(b.p), "addc keeps the invariant");

    lr_buf_add(&b, NULL, 0);
    expect(b.len == strlen(b.p), "empty add leaves the string alone");

    lr_buf_reset(&b);
    expect(b.len == 0 && b.p[0] == '\0', "reset leaves an empty string");
    expect(strlen(b.p) == 0, "reset is a valid empty string");

    /* Grow well past the initial 256-byte window. */
    for (i = 0; i < 1000; i++) {
        lr_buf_addc(&b, (char)('a' + (int)(i % 26)));
    }
    expect(b.len == 1000, "len counts only the payload");
    expect(b.len == strlen(b.p), "invariant survives realloc");
    expect(b.p[999] == (char)('a' + 999 % 26), "content survives realloc");

    {
        char *s = lr_buf_take(&b);

        expect(s && strlen(s) == 1000, "take returns the same string");
        expect(b.p == NULL && b.len == 0, "take empties the buffer");
        free(s);
    }

    lr_buf_free(&b);

    if (g_fail) {
        printf("buf_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("buf_test: ok\n");
    return 0;
}
