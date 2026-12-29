/* Kodiak client: makes long chat windows fast.
 *
 * WINGs lays out a whole text view again whenever something is added to it,
 * and asks Pango how wide every single word is each time. With a few hundred
 * lines in a chat window that came to a fifth of a second for every new line.
 * The words hardly ever change, so their widths are remembered here.
 *
 * WINGs keeps one Pango layout per font, and measures by putting a text into
 * it and asking for its size. The functions below take the place of Pango's
 * own of the same names. For the layouts of the chat fonts, a text that is
 * put in is held back; if all that is asked is its width, and that is known,
 * Pango never sees it. Anything else passes it on first. Every other layout
 * goes straight through. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <string.h>
#include "textwidth.h"

#define SLOTS 16384                 /* a power of two */
#define LONGEST 240                 /* words, and the parts of lines they end up in */
#define FONTS 4

static struct Known {
    void *layout;
    char text[LONGEST + 1];         /* held back */
    int len;                        /* 0: nothing is */
} known[FONTS];
static struct { char text[LONGEST]; uint8_t len, font; short w, h; } slot[SLOTS];      /* font 0: empty */
static int learning;

static void *next(const char *name) { return dlsym(RTLD_NEXT, name); }

static void really_set(void *layout, const char *text, int len)
{
    static void (*f)(void *, const char *, int);
    if (!f)
        *(void **)&f = next("pango_layout_set_text");
    f(layout, text, len);
}

static struct Known *find(void *layout)
{
    for (int i = 0; i < FONTS && known[i].layout; i++)
        if (known[i].layout == layout)
            return &known[i];
    return NULL;
}

static void pass_on(struct Known *k)
{
    if (k && k->len) {
        int n = k->len;
        k->len = 0;
        really_set(k->layout, k->text, n);
    }
}

void pango_layout_set_text(void *layout, const char *text, int len)
{
    struct Known *k = find(layout);
    if (!k && learning)
        for (int i = 0; i < FONTS && !k; i++)
            if (!known[i].layout)
                (k = &known[i])->layout = layout;
    learning = 0;
    if (k)
        k->len = 0;                 /* whatever was held back is replaced */
    if (k && text && len > 0 && len <= LONGEST && !memchr(text, 0, (size_t)len)) {
        memcpy(k->text, text, (size_t)len);
        k->text[len] = 0;
        k->len = len;
    } else
        really_set(layout, text, len);
}

void pango_layout_get_pixel_size(void *layout, int *w, int *h)
{
    static void (*f)(void *, int *, int *);
    struct Known *k = find(layout);
    int width = 0, height = 0;
    if (!f)
        *(void **)&f = next("pango_layout_get_pixel_size");
    if (!k || !k->len) {
        f(layout, w, h);
        return;
    }
    uint8_t font = (uint8_t)(k - known + 1);
    int len = k->len;
    uint32_t x = 2166136261u ^ font;
    for (int i = 0; i < len; i++)
        x = (x ^ (unsigned char)k->text[i]) * 16777619u;
    x = (x ^ x >> 15) & (SLOTS - 1);
    if (slot[x].font != font || slot[x].len != len || memcmp(slot[x].text, k->text, (size_t)len)) {
        pass_on(k);
        f(layout, &width, &height);
        if (width >= 0 && width < 32000 && height >= 0 && height < 32000) {
            memcpy(slot[x].text, k->text, (size_t)len);
            slot[x].len = (uint8_t)len;
            slot[x].font = font;
            slot[x].w = (short)width;
            slot[x].h = (short)height;
        }
    } else {
        width = slot[x].w;
        height = slot[x].h;
    }
    if (w)
        *w = width;
    if (h)
        *h = height;
}

const char *pango_layout_get_text(void *layout)
{
    static const char *(*f)(void *);
    if (!f)
        *(void **)&f = next("pango_layout_get_text");
    pass_on(find(layout));
    return f(layout);
}

void pango_xft_render_layout(void *draw, void *color, void *layout, int x, int y)
{
    static void (*f)(void *, void *, void *, int, int);
    if (!f)
        *(void **)&f = next("pango_xft_render_layout");
    pass_on(find(layout));
    f(draw, color, layout, x, y);
}

void width_remember(WMFont *font)
{
    learning = 1;
    WMWidthOfString(font, "Kodiak", 6);
    learning = 0;
}
