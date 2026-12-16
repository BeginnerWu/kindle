#include "text.h"

typedef struct {
    lr_line *v;
    int n;
    int cap;
} line_vec;

static void vec_push(line_vec *v, size_t start, size_t end)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 256;
        v->v = lr_xrealloc(v->v, (size_t)v->cap * sizeof(*v->v));
    }
    v->v[v->n].start = start;
    v->v[v->n].end = end;
    v->n++;
}

/* Is a break allowed before `cp` when the previous codepoint is `prev`? */
static int break_allowed(uint32_t prev, uint32_t cp)
{
    if (prev == 0) {
        return 0;
    }
    if (cp == ' ' || cp == '\t') {
        return 0; /* break after the space instead */
    }
    if (prev == ' ' || prev == '\t') {
        return 1;
    }
    if (prev == '-' || prev == '/') {
        return 1;
    }
    if (lr_no_line_start(cp) || lr_no_line_end(prev)) {
        return 0;
    }
    if (lr_is_cjk(prev) || lr_is_cjk(cp)) {
        return 1;
    }
    return 0;
}

static void paginate(lr_layout *l, const char *text, int line_h, int max_height)
{
    /* Two page starts per line is the absolute worst case (an image both ends
     * the page before it and starts the one after), so this never overflows
     * however the text and the markers alternate. */
    int cap = l->nlines * 2 + 2;
    int y = 0;
    int i;

    l->pages = lr_xmalloc((size_t)cap * sizeof(*l->pages));
    l->npages = 0;

    if (l->nlines == 0) {
        l->pages[0] = 0;
        l->npages = 1;
        return;
    }

    l->pages[l->npages++] = 0;
    for (i = 0; i < l->nlines; i++) {
        if (lr_line_is_image(text, l->lines[i].start, l->lines[i].end)) {
            /* An illustration owns its page: break before it when text has
             * already claimed part of the page, and after it always. Text
             * resumes on a fresh page instead of being squeezed beside it. */
            if (y > 0) {
                l->pages[l->npages++] = i;
            }
            if (i + 1 < l->nlines) {
                l->pages[l->npages++] = i + 1;
            }
            y = 0;
            continue;
        }
        if (y + line_h > max_height && y > 0) {
            l->pages[l->npages++] = i;
            y = 0;
        }
        y += line_h;
    }
}

int lr_line_is_image(const char *text, size_t start, size_t end)
{
    return text && end > start + 1 && text[start] == LR_IMG_MARK &&
           text[end - 1] == LR_IMG_END;
}

int lr_layout_run(lr_layout *l, const char *text, size_t len, lr_advance_fn adv,
                  void *ctx, int width, int line_h, int max_height,
                  int indent_px)
{
    line_vec vec;
    size_t i = 0;
    size_t line_start = 0;
    size_t break_at = 0;
    int have_break = 0;
    int first_line = 1;
    int x = 0;
    uint32_t prev = 0;

    memset(l, 0, sizeof(*l));
    memset(&vec, 0, sizeof(vec));

    if (width <= 0 || line_h <= 0 || max_height <= 0) {
        return -1;
    }
    if (indent_px < 0) {
        indent_px = 0;
    }
    if (indent_px > width / 2) {
        indent_px = width / 2;
    }

    while (i < len) {
        size_t at = i;
        uint32_t cp;
        int a;
        int limit;

        /* A block-image marker is one unbreakable line, even when its src is
         * wider than the column: splitting it would turn a path into text. */
        if (i == line_start && text[i] == LR_IMG_MARK) {
            size_t j = i + 1;

            while (j < len && text[j] != LR_IMG_END && text[j] != '\n') {
                j++;
            }
            if (j < len && text[j] == LR_IMG_END) {
                vec_push(&vec, i, j + 1);
                i = j + 1;
                /* The marker's own paragraph break is not an empty line. */
                if (i < len && text[i] == '\n') {
                    i++;
                }
                line_start = i;
                x = 0;
                first_line = 1;
                have_break = 0;
                prev = 0;
                continue;
            }
        }

        if (!lr_utf8_next(text, len, &i, &cp)) {
            break;
        }
        if (cp == '\r') {
            continue;
        }
        if (cp == '\n') {
            vec_push(&vec, line_start, at);
            line_start = i;
            x = 0;
            first_line = 1;
            have_break = 0;
            prev = 0;
            continue;
        }
        if (cp == '\t') {
            cp = ' ';
        }

        if (break_allowed(prev, cp)) {
            break_at = at;
            have_break = 1;
        }

        a = adv(ctx, cp);
        if (a < 0) {
            a = 0;
        }
        limit = width - (first_line ? indent_px : 0);
        if (limit < 1) {
            limit = 1;
        }

        if (x > 0 && x + a > limit) {
            size_t end;
            size_t resume;

            if (have_break && break_at > line_start) {
                end = break_at;
                resume = break_at;
            } else {
                end = at;
                resume = at;
            }

            vec_push(&vec, line_start, end);
            line_start = resume;
            i = resume;

            /* A new line never starts with spaces. */
            while (i < len) {
                size_t j = i;
                uint32_t c2;
                if (!lr_utf8_next(text, len, &j, &c2)) {
                    break;
                }
                if (c2 == ' ' || c2 == '\t') {
                    i = j;
                    continue;
                }
                break;
            }
            line_start = i;

            x = 0;
            first_line = 0;
            have_break = 0;
            prev = 0;
            continue;
        }

        x += a;
        prev = cp;
    }

    if (line_start < len) {
        vec_push(&vec, line_start, len);
    } else if (vec.n == 0) {
        vec_push(&vec, len, len);
    }

    l->lines = vec.v;
    l->nlines = vec.n;
    paginate(l, text, line_h, max_height);
    return 0;
}

void lr_layout_free(lr_layout *l)
{
    free(l->lines);
    free(l->pages);
    l->lines = NULL;
    l->pages = NULL;
    l->nlines = 0;
    l->npages = 0;
}
