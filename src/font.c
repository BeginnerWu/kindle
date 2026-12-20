#include "font.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define STB_TRUETYPE_IMPLEMENTATION
#include "stb_truetype.h"

/* Glyph cache budget. Old code kept a 4096-slot table in every lr_font (40 B
 * per slot, eight sizes = 1.3 MB) plus an unbounded bitmap per glyph (another
 * 1.5 MB in a chapter). A bounded shared LRU keeps the hot page of glyphs and
 * evicts cold sizes; advances are cached separately so layout no longer needs
 * to rasterise a bitmap just to measure its width. */
#define LR_GC_BUCKETS 4096
#define LR_GC_SLOTS 2048
#define LR_GC_BUDGET (1024 * 1024)
#define LR_ADV_MAX 8192

typedef struct {
    uint32_t key; /* cp + 1; 0 = empty */
    int32_t adv;
} adv_slot;

typedef struct {
    uint32_t font_key;
    uint32_t cp;
    unsigned char *bm;
    int w;
    int h;
    int x0;
    int y0;
    int advance;
    size_t bytes;
    int hnext;
    int newer;
    int older;
} glyph_entry;

typedef struct font_file {
    struct font_file *next;
    char *path;
    void *map;
    size_t map_len;
    int offset;
    int refs;
    stbtt_fontinfo info;
} font_file;

struct lr_font {
    stbtt_fontinfo info;
    float scale;
    int px;
    int ascent;
    int descent;
    int line_gap;

    font_file *file;
    uint32_t key;
    adv_slot *adv;
    uint32_t adv_cap;
    uint32_t adv_used;
};

static glyph_entry g_gc[LR_GC_SLOTS];
static int g_gc_bucket[LR_GC_BUCKETS];
static int g_gc_free[LR_GC_SLOTS];
static int g_gc_nfree;
static int g_gc_head = -1;
static int g_gc_tail = -1;
static int g_gc_count;
static size_t g_gc_bytes;
static int g_gc_ready;

/* Maps are shared per path: a chapter may have eight font sizes open at once,
 * and mapping the same 5 MB ttc eight times charges those pages eight times. */
static font_file *g_files;

static void gc_init(void)
{
    int i;

    if (g_gc_ready) {
        return;
    }
    for (i = 0; i < LR_GC_BUCKETS; i++) {
        g_gc_bucket[i] = -1;
    }
    for (i = 0; i < LR_GC_SLOTS; i++) {
        g_gc[i].font_key = 0;
        g_gc_free[i] = LR_GC_SLOTS - 1 - i;
    }
    g_gc_nfree = LR_GC_SLOTS;
    g_gc_ready = 1;
}

static uint32_t gc_bucket_of(uint32_t font_key, uint32_t cp)
{
    uint32_t h = font_key * 2654435761u;

    h ^= cp * 2246822519u;
    return h & (LR_GC_BUCKETS - 1);
}

static int gc_find(uint32_t font_key, uint32_t cp)
{
    uint32_t b;
    int i;

    gc_init();
    b = gc_bucket_of(font_key, cp);

    for (i = g_gc_bucket[b]; i >= 0; i = g_gc[i].hnext) {
        if (g_gc[i].font_key == font_key && g_gc[i].cp == cp) {
            return i;
        }
    }
    return -1;
}

static void gc_unlink_lru(int i)
{
    glyph_entry *e = &g_gc[i];

    if (e->newer >= 0) {
        g_gc[e->newer].older = e->older;
    } else {
        g_gc_head = e->older;
    }
    if (e->older >= 0) {
        g_gc[e->older].newer = e->newer;
    } else {
        g_gc_tail = e->newer;
    }
    e->newer = -1;
    e->older = -1;
}

static void gc_touch(int i)
{
    glyph_entry *e = &g_gc[i];

    if (i == g_gc_head) {
        return;
    }
    gc_unlink_lru(i);
    e->older = g_gc_head;
    if (g_gc_head >= 0) {
        g_gc[g_gc_head].newer = i;
    } else {
        g_gc_tail = i;
    }
    g_gc_head = i;
}

static void gc_remove(int i)
{
    glyph_entry *e = &g_gc[i];
    uint32_t b = gc_bucket_of(e->font_key, e->cp);
    int *p = &g_gc_bucket[b];

    while (*p >= 0 && *p != i) {
        p = &g_gc[*p].hnext;
    }
    if (*p >= 0) {
        *p = e->hnext;
    }
    gc_unlink_lru(i);
    if (e->bm) {
        free(e->bm);
    }
    g_gc_bytes -= e->bytes;
    g_gc_count--;
    e->font_key = 0;
    e->bm = NULL;
    g_gc_free[g_gc_nfree++] = i;
}

static void gc_evict_for(size_t need)
{
    while ((g_gc_count >= LR_GC_SLOTS || g_gc_bytes + need > LR_GC_BUDGET) &&
           g_gc_tail >= 0) {
        gc_remove(g_gc_tail);
    }
}

static int gc_add(uint32_t font_key, uint32_t cp, unsigned char *bm, int w,
                  int h, int x0, int y0, int advance)
{
    uint32_t b = gc_bucket_of(font_key, cp);
    size_t bytes = bm && w > 0 && h > 0 ? (size_t)w * (size_t)h : 0;
    int i;
    glyph_entry *e;

    gc_init();
    gc_evict_for(bytes);
    i = g_gc_free[--g_gc_nfree];
    e = &g_gc[i];
    e->font_key = font_key;
    e->cp = cp;
    e->bm = bm;
    e->w = w;
    e->h = h;
    e->x0 = x0;
    e->y0 = y0;
    e->advance = advance;
    e->bytes = bytes;
    e->hnext = g_gc_bucket[b];
    g_gc_bucket[b] = i;
    e->older = g_gc_head;
    e->newer = -1;
    if (g_gc_head >= 0) {
        g_gc[g_gc_head].newer = i;
    } else {
        g_gc_tail = i;
    }
    g_gc_head = i;
    g_gc_count++;
    g_gc_bytes += bytes;
    return i;
}

static adv_slot *adv_lookup(lr_font *f, uint32_t key)
{
    uint32_t mask;
    uint32_t idx;
    uint32_t probes;

    if (!f->adv || f->adv_cap == 0) {
        return NULL;
    }
    mask = f->adv_cap - 1;
    idx = (key * 2654435761u) & mask;
    for (probes = 0; probes < f->adv_cap; probes++) {
        adv_slot *s = &f->adv[(idx + probes) & mask];

        if (s->key == key) {
            return s;
        }
        if (s->key == 0) {
            return NULL;
        }
    }
    return NULL;
}

static void adv_grow(lr_font *f)
{
    uint32_t ncap = f->adv_cap ? f->adv_cap * 2 : 128;
    adv_slot *n;
    uint32_t i;
    uint32_t mask;

    if (ncap > LR_ADV_MAX) {
        return;
    }
    n = lr_xmalloc((size_t)ncap * sizeof(*n));
    memset(n, 0, (size_t)ncap * sizeof(*n));
    mask = ncap - 1;
    for (i = 0; i < f->adv_cap; i++) {
        uint32_t key = f->adv[i].key;

        if (key != 0) {
            uint32_t idx = (key * 2654435761u) & mask;

            while (n[idx].key != 0) {
                idx = (idx + 1) & mask;
            }
            n[idx] = f->adv[i];
        }
    }
    free(f->adv);
    f->adv = n;
    f->adv_cap = ncap;
}

static void adv_store(lr_font *f, uint32_t cp, int adv)
{
    uint32_t key = cp + 1;
    uint32_t mask;
    uint32_t idx;

    if (!f->adv) {
        adv_grow(f);
    }
    if ((f->adv_used + 1) * 10 >= f->adv_cap * 7 && f->adv_cap < LR_ADV_MAX) {
        adv_grow(f);
    }
    if (f->adv_used * 10 >= f->adv_cap * 7) {
        return; /* full at the cap: recompute rather than evict */
    }
    mask = f->adv_cap - 1;
    idx = (key * 2654435761u) & mask;
    while (f->adv[idx].key != 0 && f->adv[idx].key != key) {
        idx = (idx + 1) & mask;
    }
    if (f->adv[idx].key == 0) {
        f->adv[idx].key = key;
        f->adv_used++;
    }
    f->adv[idx].adv = adv;
}

/* A .ttc (collection) can hold a dozen faces and index 0 is rarely the one
 * with Chinese glyphs, so scan the collection and prefer a face that has both
 * 中 and 文; fall back to face 0. */
static int pick_face(const unsigned char *data, int nfonts)
{
    int i;
    int first_any = stbtt_GetFontOffsetForIndex(data, 0);

    for (i = 0; i < nfonts; i++) {
        stbtt_fontinfo probe;
        int off = stbtt_GetFontOffsetForIndex(data, i);

        if (off < 0) {
            continue;
        }
        if (!stbtt_InitFont(&probe, data, off)) {
            continue;
        }
        if (stbtt_FindGlyphIndex(&probe, 0x4E2D) != 0 &&
            stbtt_FindGlyphIndex(&probe, 0x6587) != 0) {
            return off;
        }
    }
    return first_any < 0 ? 0 : first_any;
}

static font_file *font_file_get(const char *path)
{
    font_file *ff;
    int fd;
    struct stat st;
    void *map;
    int offset = 0;
    int nfonts;

    for (ff = g_files; ff; ff = ff->next) {
        if (strcmp(ff->path, path) == 0) {
            return ff;
        }
    }

    fd = open(path, O_RDONLY);
    if (fd < 0) {
        lr_log("font: cannot open %s", path);
        return NULL;
    }
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        lr_log("font: cannot stat %s", path);
        close(fd);
        return NULL;
    }
    map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (map == MAP_FAILED) {
        lr_log("font: mmap failed for %s", path);
        return NULL;
    }

    nfonts = stbtt_GetNumberOfFonts((const unsigned char *)map);
    if (nfonts > 1) {
        offset = pick_face((const unsigned char *)map, nfonts);
    }
    {
        stbtt_fontinfo probe;

        if (!stbtt_InitFont(&probe, (const unsigned char *)map, offset)) {
            lr_log("font: not a usable TrueType font: %s", path);
            munmap(map, (size_t)st.st_size);
            return NULL;
        }
        ff = lr_xmalloc(sizeof(*ff));
        memset(ff, 0, sizeof(*ff));
        ff->info = probe;
    }
    ff->path = lr_xstrdup(path);
    ff->map = map;
    ff->map_len = (size_t)st.st_size;
    ff->offset = offset;
    ff->next = g_files;
    g_files = ff;
    return ff;
}

static void font_file_put(font_file *ff)
{
    /* Keep the mapping and parsed tables alive for the whole run: screens
     * open and close the same font repeatedly, and remapping/re-scanning a
     * TTC collection each time is much costlier than keeping the read-only
     * mapping around. */
    if (ff && ff->refs > 0) {
        ff->refs--;
    }
}

typedef struct {
    char *path;
    int px;
    uint32_t id;
} font_key_entry;

static font_key_entry *g_keys;
static int g_nkeys;
static int g_keys_cap;
static uint32_t g_next_key = 1;

static uint32_t font_key_get(const char *path, int px)
{
    int i;

    for (i = 0; i < g_nkeys; i++) {
        if (g_keys[i].px == px && strcmp(g_keys[i].path, path) == 0) {
            return g_keys[i].id;
        }
    }
    if (g_nkeys == g_keys_cap) {
        int ncap = g_keys_cap ? g_keys_cap * 2 : 16;

        g_keys = lr_xrealloc(g_keys, (size_t)ncap * sizeof(*g_keys));
        g_keys_cap = ncap;
    }
    g_keys[g_nkeys].path = lr_xstrdup(path);
    g_keys[g_nkeys].px = px;
    g_keys[g_nkeys].id = g_next_key++;
    return g_keys[g_nkeys++].id;
}

lr_font *lr_font_open(const char *path, int px)
{
    lr_font *f;
    font_file *ff;

    ff = font_file_get(path);
    if (!ff) {
        return NULL;
    }
    f = lr_xmalloc(sizeof(*f));
    memset(f, 0, sizeof(*f));
    f->file = ff;
    ff->refs++;
    f->px = px;
    f->key = font_key_get(path, px);
    f->info = ff->info;

    /* px is the size of one em, like CSS font-size, not the distance from the
     * ascender to the descender. With ScaleForPixelHeight a 32 px request came
     * out as a 27 px character on WQY (hhea spans 2401 units for a 2048 em),
     * which is why the first device rounds read smaller than the number said.
     * Em-sized characters are also what CJK layout assumes: one hanzi is one
     * em wide, so 960 px of text at 40 px is 24 characters. */
    f->scale = stbtt_ScaleForMappingEmToPixels(&f->info, (float)px);
    {
        int asc = 0;
        int desc = 0;
        int gap = 0;
        stbtt_GetFontVMetrics(&f->info, &asc, &desc, &gap);
        f->ascent = (int)lroundf((float)asc * f->scale);
        f->descent = (int)lroundf((float)desc * f->scale);
        f->line_gap = (int)lroundf((float)gap * f->scale);
    }

    lr_log("font: %s px=%d ascent=%d descent=%d gap=%d", path, px, f->ascent,
           f->descent, f->line_gap);
    return f;
}

void lr_font_close(lr_font *f)
{
    if (!f) {
        return;
    }
    free(f->adv);
    font_file_put(f->file);
    free(f);
}

int lr_font_px(const lr_font *f)
{
    return f->px;
}

int lr_font_ascent(const lr_font *f)
{
    return f->ascent;
}

int lr_font_descent(const lr_font *f)
{
    return -f->descent;
}

int lr_font_line_gap(const lr_font *f)
{
    return f->line_gap;
}

int lr_font_advance(lr_font *f, uint32_t cp)
{
    adv_slot *s = adv_lookup(f, cp + 1);
    int adv = 0;
    int lsb = 0;

    if (s) {
        return s->adv;
    }
    stbtt_GetCodepointHMetrics(&f->info, (int)cp, &adv, &lsb);
    adv = (int)lroundf((float)adv * f->scale);
    if (adv <= 0) {
        adv = 1;
    }
    adv_store(f, cp, adv);
    return adv;
}

int lr_font_bitmap(lr_font *f, uint32_t cp, lr_bitmap *out)
{
    int idx;
    glyph_entry *e;
    int advance;
    int w = 0;
    int h = 0;
    int x0 = 0;
    int y0 = 0;
    unsigned char *bm;

    idx = gc_find(f->key, cp);
    if (idx >= 0) {
        e = &g_gc[idx];
        gc_touch(idx);
        out->bm = e->bm;
        out->w = e->w;
        out->h = e->h;
        out->x0 = e->x0;
        out->y0 = e->y0;
        out->advance = e->advance;
        return 0;
    }
    advance = lr_font_advance(f, cp);
    bm = stbtt_GetCodepointBitmap(&f->info, f->scale, f->scale, (int)cp, &w, &h,
                                  &x0, &y0);
    idx = gc_add(f->key, cp, bm, w, h, x0, y0, advance);
    e = &g_gc[idx];
    out->bm = e->bm;
    out->w = e->w;
    out->h = e->h;
    out->x0 = e->x0;
    out->y0 = e->y0;
    out->advance = e->advance;
    return 0;
}

int lr_font_has(lr_font *f, uint32_t cp)
{
    int idx = stbtt_FindGlyphIndex(&f->info, (int)cp);

    return idx != 0;
}

int lr_font_can_render(lr_font *f, uint32_t cp)
{
    int w = 0;
    int h = 0;
    int x0 = 0;
    int y0 = 0;
    unsigned char *bm;

    if (!lr_font_has(f, cp)) {
        return 0;
    }
    bm = stbtt_GetCodepointBitmap(&f->info, f->scale, f->scale, (int)cp, &w, &h,
                                  &x0, &y0);
    if (!bm) {
        return 0; /* broken/absent outline table: index but no bitmap */
    }
    stbtt_FreeBitmap(bm, NULL);
    return w > 0 && h > 0;
}

/* ---- font discovery --------------------------------------------------- */

/* Big enough for the firmware's whole font directory: the first device run
 * showed the list being cut at 48 candidates, which hid every face whose name
 * sorts after "Kindle". */
#define LR_MAX_CAND 192
/* Directory levels below each root: /usr/java/lib/fonts/<locale>/<face>.otf. */
#define LR_SCAN_DEPTH 2

typedef struct {
    char path[512];
    int size;
} font_cand;

static int is_font_name(const char *name)
{
    const char *dot = strrchr(name, '.');
    char ext[8];
    size_t n;
    int i;

    if (!dot) {
        return 0;
    }
    n = strlen(dot + 1);
    if (n >= sizeof(ext)) {
        return 0;
    }
    memcpy(ext, dot + 1, n + 1);
    for (i = 0; ext[i]; i++) {
        ext[i] = (char)tolower((unsigned char)ext[i]);
    }
    /* stb_truetype decodes both TrueType (glyf) and CFF/Type2 (.otf), so both
     * are worth scanning; whether a face can actually be rasterised is checked
     * by lr_font_can_render(), not by the extension. */
    return strcmp(ext, "ttf") == 0 || strcmp(ext, "ttc") == 0 ||
           strcmp(ext, "otf") == 0 || strcmp(ext, "otc") == 0;
}

static int scan_dir(const char *dir, font_cand *list, int count, int depth)
{
    DIR *d;
    struct dirent *de;
    int added = 0;

    d = opendir(dir);
    if (!d) {
        return 0;
    }
    while ((de = readdir(d)) != NULL && count + added < LR_MAX_CAND) {
        font_cand *c;
        struct stat st;
        char path[512];

        if (de->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);

        if (!is_font_name(de->d_name)) {
            /* d_type is DT_UNKNOWN on the FAT data partition, so stat. */
            if (depth > 0 && stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
                added += scan_dir(path, list, count + added, depth - 1);
            }
            continue;
        }
        if (stat(path, &st) != 0 || st.st_size < 1024) {
            continue;
        }
        c = &list[count + added];
        snprintf(c->path, sizeof(c->path), "%s", path);
        c->size = (int)st.st_size;
        added++;
    }
    closedir(d);
    return added;
}

static const char *const kFontDirs[] = {
    "/mnt/us/lightreader/fonts",
    "/mnt/us/fonts",
    "/mnt/us/extensions/lightreader/assets/fonts",
    "/usr/java/lib/fonts",
    "/usr/share/fonts",
    "/usr/local/share/fonts",
};

static int collect_fonts(font_cand *list)
{
    size_t i;
    int count = 0;

    for (i = 0; i < sizeof(kFontDirs) / sizeof(kFontDirs[0]); i++) {
        count += scan_dir(kFontDirs[i], list, count, LR_SCAN_DEPTH);
    }
    return count;
}

int lr_font_find(const char *explicit_path, int need_cjk, char *out,
                 size_t cap)
{
    font_cand list[LR_MAX_CAND];
    int first_ascii = -1;
    int first_cjk = -1;
    int count = collect_fonts(list);
    int i;

    if (explicit_path && explicit_path[0]) {
        lr_font *f = lr_font_open(explicit_path, 16);

        if (f) {
            int ok = !need_cjk || (lr_font_can_render(f, 0x4E2D) &&
                                   lr_font_can_render(f, 0x6587));

            lr_font_close(f);
            if (ok) {
                snprintf(out, cap, "%s", explicit_path);
                return 1;
            }
            lr_log("font: %s cannot render Chinese, looking for another",
                   explicit_path);
        } else {
            lr_log("font: %s unusable, searching", explicit_path);
        }
    }

    for (i = 0; i < count; i++) {
        lr_font *f = lr_font_open(list[i].path, 16);

        if (!f) {
            continue;
        }
        if (first_ascii < 0 && lr_font_can_render(f, 'A')) {
            first_ascii = i;
        }
        if (first_cjk < 0 && lr_font_can_render(f, 0x4E2D) &&
            lr_font_can_render(f, 0x6587)) {
            first_cjk = i;
        }
        lr_font_close(f);

        if ((need_cjk && first_cjk >= 0) || (!need_cjk && first_ascii >= 0)) {
            break;
        }
    }

    if (need_cjk) {
        if (first_cjk < 0) {
            return 0; /* never fall back to a font that shows boxes */
        }
        i = first_cjk;
    } else {
        i = first_ascii;
        if (i < 0) {
            return 0;
        }
    }
    snprintf(out, cap, "%s", list[i].path);
    return 1;
}

static void font_display_name(const char *path, char *out, size_t cap)
{
    static const struct {
        const char *needle;
        const char *label;
    } known[] = {
        {"wqy-microhei", "文泉驿微米黑"},
        {"wqy-zenhei", "文泉驿正黑"},
        {"lxgw", "霞鹜文楷"},
        {"notoserif", "思源宋体"},
        {"notosans", "思源黑体"},
        {"sourcehan", "思源黑体"},
    };
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t n = (dot && dot != base) ? (size_t)(dot - base) : strlen(base);
    char lower[128];
    size_t i;
    size_t k;

    if (n >= sizeof(lower)) {
        n = sizeof(lower) - 1;
    }
    for (i = 0; i < n; i++) {
        lower[i] = (char)tolower((unsigned char)base[i]);
    }
    lower[n] = '\0';

    for (k = 0; k < sizeof(known) / sizeof(known[0]); k++) {
        if (strstr(lower, known[k].needle) != NULL) {
            snprintf(out, cap, "%s", known[k].label);
            return;
        }
    }

    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)base[n] & 0xC0) == 0x80) {
            n--;
        }
    }
    memcpy(out, base, n);
    out[n] = '\0';
}

int lr_font_cjk_list(lr_font_entry *out, int max)
{
    font_cand list[LR_MAX_CAND];
    int count = collect_fonts(list);
    int n = 0;
    int i;

    if (!out || max <= 0) {
        return 0;
    }
    for (i = 0; i < count && n < max; i++) {
        lr_font *f;
        int dup = 0;
        int k;

        for (k = 0; k < n; k++) {
            if (strcmp(out[k].path, list[i].path) == 0) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            continue;
        }
        f = lr_font_open(list[i].path, 16);
        if (!f) {
            continue;
        }
        if (lr_font_can_render(f, 0x4E2D) && lr_font_can_render(f, 0x6587)) {
            snprintf(out[n].path, sizeof(out[n].path), "%s", list[i].path);
            font_display_name(list[i].path, out[n].name,
                              sizeof(out[n].name));
            n++;
        }
        lr_font_close(f);
    }
    return n;
}

void lr_font_list(void)
{
    font_cand list[LR_MAX_CAND];
    int count = collect_fonts(list);
    char pick[512] = "";
    int i;

    /* The pick goes first: on the Kindle this output is shown through `eips`,
     * which clips every line to about 42 characters. */
    if (lr_font_find(NULL, 1, pick, sizeof(pick))) {
        const char *slash = strrchr(pick, '/');

        printf("pick: %s\n", slash ? slash + 1 : pick);
    } else {
        printf("pick: none (no .ttf/.ttc can draw 中文)\n");
    }

    for (i = 0; i < count; i++) {
        const char *slash = strrchr(list[i].path, '/');
        lr_font *f = lr_font_open(list[i].path, 16);
        int latin = 0;
        int cjk = 0;
        int broken = 0;

        if (f) {
            latin = lr_font_can_render(f, 'A');
            cjk = lr_font_can_render(f, 0x4E2D);
            /* Has the codepoint but produces no bitmap. */
            broken = lr_font_has(f, 0x4E2D) && !cjk;
            lr_font_close(f);
        }
        printf("font: %s %dk latin=%d cjk=%d%s\n",
               slash ? slash + 1 : list[i].path, list[i].size / 1024, latin, cjk,
               broken ? " (unrenderable)" : "");
    }
    if (count == 0) {
        printf("font: nothing found in the font dirs\n");
    }

    for (i = 0; i < (int)(sizeof(kFontDirs) / sizeof(kFontDirs[0])); i++) {
        DIR *d = opendir(kFontDirs[i]);

        if (d) {
            closedir(d);
        }
        printf("dir: %s %s\n", kFontDirs[i], d ? "yes" : "missing");
    }
}

