/*
 * json.h — a small, strict JSON reader.
 *
 * The API responses are a few hundred KB at most, so a DOM is fine: parse to
 * a tree, read the fields the reader needs, throw the tree away. Strings are
 * decoded to UTF-8 (\uXXXX and surrogate pairs included), which is what the
 * typesetter expects.
 */

#ifndef LR_JSON_H
#define LR_JSON_H

#include "lr.h"

typedef enum {
    LR_JSON_NULL = 0,
    LR_JSON_BOOL,
    LR_JSON_NUMBER,
    LR_JSON_STRING,
    LR_JSON_ARRAY,
    LR_JSON_OBJECT
} lr_json_type;

typedef struct lr_json lr_json;

/* Returns NULL on malformed input. len may be (size_t)-1 for a C string. */
lr_json *lr_json_parse(const char *text, size_t len);
void lr_json_free(lr_json *v);

lr_json_type lr_json_typeof(const lr_json *v);

/* Arrays: element count; objects: member count. 0 for scalars. */
size_t lr_json_count(const lr_json *v);
lr_json *lr_json_at(const lr_json *v, size_t i);      /* array */
const char *lr_json_key_at(const lr_json *v, size_t i); /* object */
lr_json *lr_json_get(const lr_json *v, const char *key);

const char *lr_json_string(const lr_json *v, const char *def);
double lr_json_number(const lr_json *v, double def);
long lr_json_integer(const lr_json *v, long def);
int lr_json_bool(const lr_json *v, int def);

/* Object conveniences: NULL/absent members return def. */
const char *lr_json_obj_string(const lr_json *obj, const char *key,
                               const char *def);
long lr_json_obj_int(const lr_json *obj, const char *key, long def);
double lr_json_obj_number(const lr_json *obj, const char *key, double def);
int lr_json_obj_bool(const lr_json *obj, const char *key, int def);

/* Appends s as a JSON string literal, quotes included, to out. */
void lr_json_escape(lr_buf *out, const char *s);

#endif /* LR_JSON_H */
