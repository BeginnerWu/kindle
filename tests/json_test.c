/*
 * json_test.c — the reader's JSON reader, on the shapes the server actually
 * sends: book arrays, toc `complete` events, progress objects and HTML-free
 * strings with CJK and escaped quotes.
 */

#include <stdio.h>
#include <string.h>

#include "json.h"
#include "lr.h"

static int g_fail;

static void expect(int cond, const char *what)
{
    if (!cond) {
        printf("FAIL %s\n", what);
        g_fail++;
    }
}

static void test_object(void)
{
    const char *src =
        "{\"id\":7,\"title\":\"\\u8f7b\\u9605\\u8bfb\",\"author\":\"Wu\","
        "\"progress_percent\":42.5,\"in_bookshelf\":1,\"cover\":null,"
        "\"toc\":[{\"title\":\"\\u7b2c\\u4e00\\u7ae0\",\"line\":0},"
        "{\"title\":\"Chapter 2\",\"line\":120,\"href\":\"a&b\"}],"
        "\"ok\":true}";
    lr_json *v = lr_json_parse(src, (size_t)-1);
    lr_json *toc;
    lr_json *e1;

    expect(v != NULL, "parse object");
    if (!v) {
        return;
    }
    expect(lr_json_typeof(v) == LR_JSON_OBJECT, "type is object");
    expect(lr_json_obj_int(v, "id", -1) == 7, "int field");
    expect(strcmp(lr_json_obj_string(v, "title", ""), "轻阅读") == 0,
           "\\u escapes decode to UTF-8");
    expect(strcmp(lr_json_obj_string(v, "author", ""), "Wu") == 0, "ascii");
    expect(lr_json_obj_number(v, "progress_percent", -1) == 42.5, "double");
    expect(lr_json_obj_bool(v, "in_bookshelf", 0) == 1, "number as flag");
    expect(lr_json_obj_bool(v, "ok", 0) == 1, "true");
    expect(strcmp(lr_json_obj_string(v, "cover", "d"), "d") == 0,
           "null falls back to the default");
    expect(strcmp(lr_json_obj_string(v, "absent", "d"), "d") == 0,
           "absent key returns the default");

    toc = lr_json_get(v, "toc");
    expect(toc != NULL && lr_json_count(toc) == 2, "toc array size");
    e1 = lr_json_at(toc, 0);
    expect(e1 != NULL && strcmp(lr_json_obj_string(e1, "title", ""),
                                "第一章") == 0,
           "toc entry title");
    expect(lr_json_obj_int(lr_json_at(toc, 1), "line", -1) == 120, "toc line");
    expect(strcmp(lr_json_obj_string(lr_json_at(toc, 1), "href", ""), "a&b") ==
               0,
           "href with ampersand");
    expect(lr_json_at(toc, 2) == NULL, "array bounds");

    lr_json_free(v);
}

static void test_surrogate(void)
{
    /* U+1F600, written as a UTF-16 surrogate pair, is the shortest way to
     * check the decoder is not just copying bytes. */
    lr_json *v = lr_json_parse("{\"s\":\"\\ud83d\\ude00\"}", (size_t)-1);

    expect(v != NULL, "parse surrogate");
    if (v) {
        const char *s = lr_json_obj_string(v, "s", "");

        expect(s && strcmp(s, "\xF0\x9F\x98\x80") == 0,
               "surrogate pair encodes to 4-byte UTF-8");
        lr_json_free(v);
    }
}

static void test_escape_roundtrip(void)
{
    const char *src = "line \"one\"\\two\nnext\ttab";
    lr_buf b;
    lr_json *v;
    const char *back;

    lr_buf_init(&b);
    lr_buf_adds(&b, "{\"s\":");
    lr_json_escape(&b, src);
    lr_buf_addc(&b, '}');
    v = lr_json_parse(b.p, b.len);
    expect(v != NULL, "parse escaped string");
    back = v ? lr_json_obj_string(v, "s", "") : NULL;
    expect(back && strcmp(back, src) == 0, "escape round trip");
    lr_json_free(v);
    lr_buf_free(&b);
}

static void test_malformed(void)
{
    expect(lr_json_parse("", 0) == NULL, "empty input");
    expect(lr_json_parse("{\"a\":1", (size_t)-1) == NULL, "truncated object");
    expect(lr_json_parse("[1,2,]", (size_t)-1) == NULL, "trailing comma");
    expect(lr_json_parse("{}x", (size_t)-1) == NULL, "trailing garbage");
    expect(lr_json_parse("{\"a\":\"\\q\"}", (size_t)-1) == NULL,
           "bad escape");
    expect(lr_json_parse("{\"a\":}", (size_t)-1) == NULL, "missing value");
    expect(lr_json_parse("nul", (size_t)-1) == NULL, "truncated literal");
    {
        char deep[400];
        size_t i;
        size_t n = 70 * 2;

        for (i = 0; i < 70; i++) {
            deep[i] = '[';
            deep[n - 1 - i] = ']';
        }
        deep[n] = '\0';
        expect(lr_json_parse(deep, (size_t)-1) == NULL,
               "nesting limit rejects depth 70");
    }
}

static void test_counts(void)
{
    lr_json *v = lr_json_parse("[10,20,30]", (size_t)-1);

    expect(v != NULL && lr_json_count(v) == 3, "array count");
    expect(lr_json_integer(lr_json_at(v, 2), -1) == 30, "array element");
    expect(lr_json_count(lr_json_at(v, 0)) == 0, "scalar count is 0");
    lr_json_free(v);

    v = lr_json_parse("{\"a\":1,\"b\":2}", (size_t)-1);
    expect(v != NULL && lr_json_count(v) == 2, "object count");
    expect(v && strcmp(lr_json_key_at(v, 1), "b") == 0, "object key");
    lr_json_free(v);
}

int main(void)
{
    test_object();
    test_surrogate();
    test_escape_roundtrip();
    test_malformed();
    test_counts();

    if (g_fail) {
        printf("json_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("json_test: ok\n");
    return 0;
}
