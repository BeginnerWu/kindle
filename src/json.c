#include "json.h"

struct lr_json {
    lr_json_type type;
    int b;
    double num;
    char *str;
    size_t slen;
    lr_json **items; /* array elements or object values */
    char **keys;     /* object keys */
    size_t n;
    size_t cap;
};

typedef struct {
    const char *s;
    size_t n;
    size_t i;
    int depth;
} jp;

static void skip_ws(jp *p)
{
    while (p->i < p->n) {
        char c = p->s[p->i];

        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            break;
        }
        p->i++;
    }
}

static int hex4(jp *p, uint32_t *out)
{
    uint32_t v = 0;
    int k;

    if (p->i + 4 > p->n) {
        return -1;
    }
    for (k = 0; k < 4; k++) {
        char c = p->s[p->i + (size_t)k];
        uint32_t d;

        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return -1;
        }
        v = (v << 4) | d;
    }
    p->i += 4;
    *out = v;
    return 0;
}

static int parse_string(jp *p, char **out, size_t *out_len)
{
    lr_buf b;

    *out = NULL;
    *out_len = 0;
    if (p->i >= p->n || p->s[p->i] != '"') {
        return -1;
    }
    p->i++;
    lr_buf_init(&b);

    while (p->i < p->n) {
        unsigned char c = (unsigned char)p->s[p->i++];

        if (c == '"') {
            *out_len = b.len;
            *out = lr_buf_take(&b);
            return 0;
        }
        if (c < 0x20) {
            break;
        }
        if (c != '\\') {
            lr_buf_addc(&b, (char)c);
            continue;
        }

        if (p->i >= p->n) {
            break;
        }
        c = (unsigned char)p->s[p->i++];
        switch (c) {
        case '"':
        case '\\':
        case '/':
            lr_buf_addc(&b, (char)c);
            break;
        case 'b':
            lr_buf_addc(&b, '\b');
            break;
        case 'f':
            lr_buf_addc(&b, '\f');
            break;
        case 'n':
            lr_buf_addc(&b, '\n');
            break;
        case 'r':
            lr_buf_addc(&b, '\r');
            break;
        case 't':
            lr_buf_addc(&b, '\t');
            break;
        case 'u': {
            uint32_t cp = 0;
            char utf8[4];
            size_t k;

            if (hex4(p, &cp) != 0) {
                goto fail;
            }
            if (cp >= 0xD800 && cp <= 0xDBFF && p->i + 6 <= p->n &&
                p->s[p->i] == '\\' && p->s[p->i + 1] == 'u') {
                uint32_t lo = 0;
                size_t save = p->i;

                p->i += 2;
                if (hex4(p, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else {
                    p->i = save;
                }
            }
            if (cp == 0) {
                cp = 0x20; /* a NUL would truncate the C string */
            }
            k = lr_utf8_encode(cp, utf8);
            lr_buf_add(&b, utf8, k);
            break;
        }
        default:
            goto fail;
        }
    }

fail:
    lr_buf_free(&b);
    return -1;
}

static lr_json *parse_value(jp *p);

static lr_json *json_new(lr_json_type t)
{
    lr_json *v = lr_xmalloc(sizeof(*v));

    memset(v, 0, sizeof(*v));
    v->type = t;
    return v;
}

static void push_item(lr_json *v, lr_json *item, char *key)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 8;
        v->items = lr_xrealloc(v->items, v->cap * sizeof(*v->items));
        if (v->type == LR_JSON_OBJECT) {
            v->keys = lr_xrealloc(v->keys, v->cap * sizeof(*v->keys));
        }
    }
    v->items[v->n] = item;
    if (v->type == LR_JSON_OBJECT) {
        v->keys[v->n] = key;
    } else {
        free(key);
    }
    v->n++;
}

static lr_json *parse_object(jp *p)
{
    lr_json *v = json_new(LR_JSON_OBJECT);

    p->i++; /* { */
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == '}') {
        p->i++;
        return v;
    }

    for (;;) {
        char *key = NULL;
        size_t klen = 0;
        lr_json *item;

        skip_ws(p);
        if (parse_string(p, &key, &klen) != 0) {
            lr_json_free(v);
            return NULL;
        }
        skip_ws(p);
        if (p->i >= p->n || p->s[p->i] != ':') {
            free(key);
            lr_json_free(v);
            return NULL;
        }
        p->i++;
        item = parse_value(p);
        if (!item) {
            free(key);
            lr_json_free(v);
            return NULL;
        }
        push_item(v, item, key);
        skip_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') {
            p->i++;
            continue;
        }
        if (p->i < p->n && p->s[p->i] == '}') {
            p->i++;
            return v;
        }
        lr_json_free(v);
        return NULL;
    }
}

static lr_json *parse_array(jp *p)
{
    lr_json *v = json_new(LR_JSON_ARRAY);

    p->i++; /* [ */
    skip_ws(p);
    if (p->i < p->n && p->s[p->i] == ']') {
        p->i++;
        return v;
    }

    for (;;) {
        lr_json *item = parse_value(p);

        if (!item) {
            lr_json_free(v);
            return NULL;
        }
        push_item(v, item, NULL);
        skip_ws(p);
        if (p->i < p->n && p->s[p->i] == ',') {
            p->i++;
            continue;
        }
        if (p->i < p->n && p->s[p->i] == ']') {
            p->i++;
            return v;
        }
        lr_json_free(v);
        return NULL;
    }
}

static lr_json *parse_value(jp *p)
{
    lr_json *v;

    skip_ws(p);
    if (p->i >= p->n) {
        return NULL;
    }

    if (p->s[p->i] == '{' || p->s[p->i] == '[') {
        if (p->depth >= 64) {
            return NULL;
        }
        p->depth++;
        v = p->s[p->i] == '{' ? parse_object(p) : parse_array(p);
        p->depth--;
        return v;
    }
    if (p->s[p->i] == '"') {
        char *s = NULL;
        size_t len = 0;

        if (parse_string(p, &s, &len) != 0) {
            return NULL;
        }
        v = json_new(LR_JSON_STRING);
        v->str = s;
        v->slen = len;
        return v;
    }
    if (p->s[p->i] == 't' && p->i + 4 <= p->n &&
        memcmp(p->s + p->i, "true", 4) == 0) {
        p->i += 4;
        v = json_new(LR_JSON_BOOL);
        v->b = 1;
        return v;
    }
    if (p->s[p->i] == 'f' && p->i + 5 <= p->n &&
        memcmp(p->s + p->i, "false", 5) == 0) {
        p->i += 5;
        v = json_new(LR_JSON_BOOL);
        return v;
    }
    if (p->s[p->i] == 'n' && p->i + 4 <= p->n &&
        memcmp(p->s + p->i, "null", 4) == 0) {
        p->i += 4;
        return json_new(LR_JSON_NULL);
    }
    if (p->s[p->i] == '-' || (p->s[p->i] >= '0' && p->s[p->i] <= '9')) {
        char *end = NULL;
        double d = strtod(p->s + p->i, &end);

        if (end == p->s + p->i) {
            return NULL;
        }
        p->i = (size_t)(end - p->s);
        v = json_new(LR_JSON_NUMBER);
        v->num = d;
        return v;
    }
    return NULL;
}

lr_json *lr_json_parse(const char *text, size_t len)
{
    jp p;
    lr_json *v;

    if (!text) {
        return NULL;
    }
    if (len == (size_t)-1) {
        len = strlen(text);
    }
    p.s = text;
    p.n = len;
    p.i = 0;
    p.depth = 0;

    v = parse_value(&p);
    if (!v) {
        return NULL;
    }
    skip_ws(&p);
    if (p.i != p.n) {
        lr_json_free(v);
        return NULL;
    }
    return v;
}

void lr_json_free(lr_json *v)
{
    size_t i;

    if (!v) {
        return;
    }
    for (i = 0; i < v->n; i++) {
        lr_json_free(v->items[i]);
        if (v->keys) {
            free(v->keys[i]);
        }
    }
    free(v->items);
    free(v->keys);
    free(v->str);
    free(v);
}

lr_json_type lr_json_typeof(const lr_json *v)
{
    return v ? v->type : LR_JSON_NULL;
}

size_t lr_json_count(const lr_json *v)
{
    if (!v || (v->type != LR_JSON_ARRAY && v->type != LR_JSON_OBJECT)) {
        return 0;
    }
    return v->n;
}

lr_json *lr_json_at(const lr_json *v, size_t i)
{
    if (!v || v->type != LR_JSON_ARRAY || i >= v->n) {
        return NULL;
    }
    return v->items[i];
}

const char *lr_json_key_at(const lr_json *v, size_t i)
{
    if (!v || v->type != LR_JSON_OBJECT || i >= v->n) {
        return NULL;
    }
    return v->keys[i];
}

lr_json *lr_json_get(const lr_json *v, const char *key)
{
    size_t i;

    if (!v || v->type != LR_JSON_OBJECT || !key) {
        return NULL;
    }
    for (i = 0; i < v->n; i++) {
        if (v->keys[i] && strcmp(v->keys[i], key) == 0) {
            return v->items[i];
        }
    }
    return NULL;
}

const char *lr_json_string(const lr_json *v, const char *def)
{
    if (!v || v->type != LR_JSON_STRING || !v->str) {
        return def;
    }
    return v->str;
}

double lr_json_number(const lr_json *v, double def)
{
    if (!v || v->type != LR_JSON_NUMBER) {
        return def;
    }
    return v->num;
}

long lr_json_integer(const lr_json *v, long def)
{
    if (!v || v->type != LR_JSON_NUMBER) {
        return def;
    }
    return (long)(v->num < 0 ? v->num - 0.5 : v->num + 0.5);
}

int lr_json_bool(const lr_json *v, int def)
{
    if (!v) {
        return def;
    }
    if (v->type == LR_JSON_BOOL) {
        return v->b;
    }
    /* The server sends flags as 0/1 numbers in several places
     * (in_bookshelf, is_collection), so treat them like booleans. */
    if (v->type == LR_JSON_NUMBER) {
        return v->num != 0;
    }
    return def;
}

const char *lr_json_obj_string(const lr_json *obj, const char *key,
                               const char *def)
{
    return lr_json_string(lr_json_get(obj, key), def);
}

long lr_json_obj_int(const lr_json *obj, const char *key, long def)
{
    return lr_json_integer(lr_json_get(obj, key), def);
}

double lr_json_obj_number(const lr_json *obj, const char *key, double def)
{
    return lr_json_number(lr_json_get(obj, key), def);
}

int lr_json_obj_bool(const lr_json *obj, const char *key, int def)
{
    return lr_json_bool(lr_json_get(obj, key), def);
}

void lr_json_escape(lr_buf *out, const char *s)
{
    lr_buf_addc(out, '"');
    if (s) {
        for (; *s; s++) {
            unsigned char c = (unsigned char)*s;

            if (c == '"' || c == '\\') {
                lr_buf_addc(out, '\\');
                lr_buf_addc(out, (char)c);
            } else if (c == '\n') {
                lr_buf_adds(out, "\\n");
            } else if (c == '\r') {
                lr_buf_adds(out, "\\r");
            } else if (c == '\t') {
                lr_buf_adds(out, "\\t");
            } else if (c < 0x20) {
                lr_buf_addf(out, "\\u%04x", (unsigned)c);
            } else {
                lr_buf_addc(out, (char)c);
            }
        }
    }
    lr_buf_addc(out, '"');
}
