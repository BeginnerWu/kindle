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

#define LR_GLYPH_CACHE 4096

typedef struct {
    uint32_t cp;
    unsigned char *bm;
    int w;
    int h;
    int x0;
    int y0;
    int advance;
    uint32_t used;
} glyph_slot;

struct lr_font {
    stbtt_fontinfo info;
    float scale;
    int px;
    int ascent;
    int descent;
    int line_gap;

    void *map;
    size_t map_len;

    glyph_slot cache[LR_GLYPH_CACHE];
    uint32_t tick;
};

static uint32_t hash_cp(uint32_t cp)
{
    return (cp * 2654435761u) % LR_GLYPH_CACHE;
}

static void free_slot(glyph_slot *s)
{
    free(s->bm);
    memset(s, 0, sizeof(*s));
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

lr_font *lr_font_open(const char *path, int px)
{
    lr_font *f;
    int fd;
    struct stat st;
    void *map;
    int offset = 0;
    int nfonts;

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

    f = lr_xmalloc(sizeof(*f));
    memset(f, 0, sizeof(*f));
    f->map = map;
    f->map_len = (size_t)st.st_size;
    f->px = px;

    nfonts = stbtt_GetNumberOfFonts((const unsigned char *)map);
    if (nfonts > 1) {
        offset = pick_face((const unsigned char *)map, nfonts);
    }
    if (!stbtt_InitFont(&f->info, (const unsigned char *)map, offset)) {
        lr_log("font: not a usable TrueType font: %s", path);
        munmap(f->map, f->map_len);
        free(f);
        return NULL;
    }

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
    int i;

    if (!f) {
        return;
    }
    for (i = 0; i < LR_GLYPH_CACHE; i++) {
        free_slot(&f->cache[i]);
    }
    if (f->map) {
        munmap(f->map, f->map_len);
    }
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

static glyph_slot *slot_for(lr_font *f, uint32_t cp)
{
    uint32_t idx = hash_cp(cp);
    glyph_slot *victim = NULL;
    int probes;

    for (probes = 0; probes < 16; probes++) {
        glyph_slot *s = &f->cache[(idx + (uint32_t)probes) % LR_GLYPH_CACHE];

        if (s->cp == cp && s->advance > 0) {
            s->used = ++f->tick;
            return s;
        }
        if (!victim || s->used < victim->used) {
            victim = s;
        }
        if (s->cp == 0) {
            return s;
        }
    }

    /* Table pressure: recycle the least recently used candidate. */
    free_slot(victim);
    return victim;
}

static glyph_slot *slot_get(lr_font *f, uint32_t cp)
{
    glyph_slot *s = slot_for(f, cp);
    int adv = 0;
    int lsb = 0;
    unsigned char *bm;
    int w = 0;
    int h = 0;
    int x0 = 0;
    int y0 = 0;

    if (s->cp == cp && s->advance > 0) {
        return s;
    }

    stbtt_GetCodepointHMetrics(&f->info, (int)cp, &adv, &lsb);
    bm = stbtt_GetCodepointBitmap(&f->info, f->scale, f->scale, (int)cp, &w, &h,
                                  &x0, &y0);

    s->cp = cp;
    s->w = w;
    s->h = h;
    s->x0 = x0;
    s->y0 = y0;
    s->advance = (int)lroundf((float)adv * f->scale);
    if (s->advance <= 0) {
        s->advance = 1;
    }
    s->bm = bm; /* stb allocates with malloc; we free with free() */
    s->used = ++f->tick;
    return s;
}

int lr_font_advance(lr_font *f, uint32_t cp)
{
    return slot_get(f, cp)->advance;
}

int lr_font_bitmap(lr_font *f, uint32_t cp, lr_bitmap *out)
{
    glyph_slot *s = slot_get(f, cp);

    out->bm = s->bm;
    out->w = s->w;
    out->h = s->h;
    out->x0 = s->x0;
    out->y0 = s->y0;
    out->advance = s->advance;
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

