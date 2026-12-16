/*
 * html_test.c — chapter bodies to paragraphs: tags, entities and scripts,
 * images kept as markers, CJK spacing kept natural, plain-text books
 * untouched.
 */

#include <stdio.h>
#include <string.h>

#include "html.h"
#include "lr.h"

static int g_fail;

static void expect_text(const char *src, const char *want, const char *what)
{
    char *got = lr_html_to_text(src, (size_t)-1, NULL);

    if (!got) {
        printf("FAIL %s: got NULL, want [%s]\n", what, want);
        g_fail++;
        return;
    }
    if (strcmp(got, want) != 0) {
        printf("FAIL %s: got [%s], want [%s]\n", what, got, want);
        g_fail++;
    }
    free(got);
}

int main(void)
{
    expect_text("<html><head><title>x</title><style>p{color:red}</style></head>"
                "<body><h1>第一章</h1><p>你好，<b>世界</b>。</p>"
                "<p>第二段<br>换行</p><!-- comment -->"
                "<script>bad()</script></body></html>",
                "第一章\n你好，世界。\n第二段\n换行", "html blocks");

    expect_text("<p>&amp;&lt;&#20013;&#x6587;&nbsp;&hellip;</p>",
                "&<中文…", "entities");

    expect_text("<p>a</p><style>p{color:red}</style><p>b</p>", "a\nb",
                "style is skipped, not shown");

    expect_text("第一段\n\n第二段\n", "第一段\n第二段", "plain text paragraphs");
    expect_text("第一段\r\n第二段\r\n", "第一段\n第二段", "crlf plain text");
    expect_text("\xEF\xBB\xBF<p>带 BOM</p>", "带 BOM", "bom is ignored");

    expect_text("<p>a < b 和 5<6</p>", "a < b 和 5<6", "lone < is text");
    expect_text("<p>visible</p><img src=\"x.png\"><p>after</p>",
                "visible\n\x01x.png\x02\nafter",
                "images become block markers");
    expect_text("<p>a</p><img data-src=\"./pic/1.jpg?x=1&amp;y=2\"><p>b</p>",
                "a\n\x01./pic/1.jpg?x=1&y=2\x02\nb",
                "lazy src and &amp; in the path");
    expect_text("<p>a</p><img src=\"data:image/png;base64,AAAA\"><p>b</p>",
                "a\nb", "data: urls are not markers");
    expect_text("<p>before<span>inline</span>after</p>",
                "beforeinlineafter", "inline tags do not break lines");

    /* Attributes may contain '>' and quotes. */
    expect_text("<p><a href=\"a>b\">link</a></p>", "link", "quoted > in attr");
    expect_text("<?xml version=\"1.0\"?><p>正文</p>", "正文", "xml declaration");

    {
        char *t = lr_html_to_text("<p>   </p>", (size_t)-1, NULL);

        if (t != NULL) {
            printf("FAIL whitespace only should return NULL, got [%s]\n", t);
            g_fail++;
            free(t);
        }
    }

    if (g_fail) {
        printf("html_test: %d failure(s)\n", g_fail);
        return 1;
    }
    printf("html_test: ok\n");
    return 0;
}
