#include "vg_lite.h"
#include "vg_lite_util.h"
#include "util.h"
#include "vg_lite_format.h"
#include "vg_lite_math.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

float WINDSIZEX = 256.0f;
float WINDSIZEY = 256.0f;

char *error_type[] = {
    "VG_LITE_SUCCESS",
    "VG_LITE_INVALID_ARGUMENT",
    "VG_LITE_OUT_OF_MEMORY",
    "VG_LITE_NO_CONTEXT",
    "VG_LITE_TIMEOUT",
    "VG_LITE_OUT_OF_RESOURCES",
    "VG_LITE_GENERIC_IO",
    "VG_LITE_NOT_SUPPORT",
    "VG_LITE_ALREADY_EXISTS",
    "VG_LITE_NOT_ALIGNED",
    "VG_LITE_FLEXA_TIME_OUT",
    "VG_LITE_FLEXA_HANDSHAKE_FAIL",
};

static unsigned long int random_value = 32557;
#define RANDOM_MAX 32767

void random_srand(unsigned int seed)
{
    random_value = seed;
}

int random_rand(void)
{
    random_value = random_value * 1103515245 + 12345;
    return (unsigned int)(random_value / 65536) % 32768;
}

float Random_r(float Random_low, float Random_hi)
{
    float x;
    float y, z;

    x = (float)random_rand()/(RANDOM_MAX);
    y = (1 - x)*Random_low;
    z = x * Random_hi;
    return y + z ;
}

unsigned long int Random_i(unsigned long int Random_low, unsigned long int Random_hi)
{
    unsigned long int x, y;
    x = random_rand();
    if ( (y = (Random_hi - Random_low) ) > RANDOM_MAX)
        y = Random_low + y / (RANDOM_MAX) * x;
    else
        y = Random_low + (y * x + (RANDOM_MAX)/y) / (RANDOM_MAX);
    return y;
}

vg_lite_color_t GenColor_r(void)
{
    int r, g, b, a;
    vg_lite_color_t result;

    r = (int)Random_i(0, 255);
    g = (int)Random_i(0, 255);
    b = (int)Random_i(0, 255);
    a = (int)Random_i(0, 255);

    result = r | (g << 8) | (b << 16) | (a << 24);

    return result;
}

static int BMP_counter = 0;

void BMP_File_Name(char *name, char *new_name)
{
    char index_str[8];
    char surf[16];

    strcpy(new_name, name);
    sprintf(index_str, "%d", BMP_counter);
    strcat(new_name, index_str);
    BMP_counter++;

    sprintf(surf, ".png");
    strcat(new_name, surf);
}

void SaveBMP_SFT(char * name, vg_lite_buffer_t *buffer, BOOL save)
{
    char new_name[256];

    if (save)
    {
        BMP_File_Name(name, new_name);
        vg_lite_save_png(new_name, buffer);
    }
}

uint32_t pack_pixel(vg_lite_buffer_format_t format, uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    switch (format) {
    case VG_LITE_RGBA8888:
        return r | (g << 8) | (b << 16) | (a << 24);
    case VG_LITE_BGRA8888:
        return b | (g << 8) | (r << 16) | (a << 24);
    case VG_LITE_RGB565:
        return ((r & 0xf8) >> 3) | ((g & 0xfc) << 3) | ((b & 0xf8) << 8);
    case VG_LITE_BGR565:
        return ((b & 0xf8) >> 3) | ((g & 0xfc) << 3) | ((r & 0xf8) << 8);
    case VG_LITE_RGBA4444:
        return ((r & 0xf0) >> 4) | (g & 0xf0) | ((b & 0xf0) << 4) | ((a & 0xf0) << 8);
    case VG_LITE_BGRA4444:
        return ((b & 0xf0) >> 4) | (g & 0xf0) | ((r & 0xf0) << 4) | ((a & 0xf0) << 8);
    case VG_LITE_A8:
        return a;
    case VG_LITE_L8:
        return (uint32_t)(0.2126f * r + 0.7152f * g + 0.0722f * b);
    case VG_LITE_RGBX8888:
        return r | (g << 8) | (b << 16);
    case VG_LITE_BGRX8888:
        return b | (g << 8) | (r << 16);
    case VG_LITE_ARGB8888:
        /* VGLite ARGB8888 mem [A,R,G,B]: byte0=A (byte-order naming).
         * Sampled via swizzle view (vg_lite.c). */
        return a | (r << 8) | (g << 16) | (b << 24);
    case VG_LITE_ABGR8888:
        /* ABGR8888 → VK_FORMAT_A8B8G8R8_PACK32: mem [A,B,G,R] */
        return a | (b << 8) | (g << 16) | (r << 24);
    case VG_LITE_R8G8B8_SRGB:
        /* True 24bpp: packed [R,G,B] bytes, no alpha (opaque). Only the
         * low 24 bits are meaningful; 24bpp writers store 3 bytes. */
        return r | (g << 8) | (b << 16);
    case VG_LITE_RGBA5551:
    case VG_LITE_BGRA5551:
        /* Both map to VK_FORMAT_A1R5G5B5 physical layout:
         * B=4:0, G=9:5, R=14:10, A=15 (VGLite RGBA5551 doc layout is an alias). */
        return ((b & 0xF8) >> 3) | ((g & 0xF8) << 2) | ((r & 0xF8) << 7) | ((a & 0x80) << 8);
    case VG_LITE_ARGB1555:
        /* A=0, R=5:1, G=10:6, B=15:11 */
        return ((a & 0x80) >> 7) | ((r & 0xF8) >> 2) | ((g & 0xF8) << 1) | ((b & 0xF8) << 8);
    case VG_LITE_ABGR1555:
        /* A=0, B=5:1, G=10:6, R=15:11 */
        return ((a & 0x80) >> 7) | ((b & 0xF8) >> 2) | ((g & 0xF8) << 1) | ((r & 0xF8) << 8);
    default:
        return r | (g << 8) | (b << 16) | (a << 24);
    }
}

int InitBMP(int width, int height) { (void)width; (void)height; return 0; }
void DestroyBMP(void) {}
int SaveBMP(char *image_name, unsigned char* p, int width, int height, vg_lite_buffer_format_t format, int stride)
{
    (void)image_name; (void)p; (void)width; (void)height; (void)format; (void)stride;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Table-driven pixel unpacking for read_pixel_ptr.                    */
/*                                                                     */
/* Most formats follow one pattern: load a bpp-wide pixel, extract 4   */
/* channels by (shift, bits), expand each to 8 bits, pack as R|G<<8|   */
/* B<<16|A<<24. Formats whose *semantics* differ get a mode:           */
/*   MODE_RGBA         standard 4-channel path                          */
/*   MODE_A_REPLICATE  single alpha channel replicated to all 4 bytes  */
/*   MODE_LUMA         luminance replicated to RGB, A forced opaque    */
/*   MODE_RAW_INDEX    return the raw byte (CLUT lookup is deferred)   */
/* chan_t.bits == 0 in MODE_RGBA means "no alpha channel" -> 0xFF.     */
/* ------------------------------------------------------------------ */
typedef struct { uint8_t shift, bits; } chan_t;

enum {
    MODE_RGBA = 0,
    MODE_A_REPLICATE,
    MODE_LUMA,
    MODE_RAW_INDEX,
};

typedef struct {
    vg_lite_buffer_format_t format;
    uint8_t                 bytes;   /* pixel width: 1, 2 or 4 */
    uint8_t                 mode;
    chan_t                  r, g, b, a;
} fmt_desc_t;

static const fmt_desc_t FMT_TABLE[] = {
    /* format              bytes mode            r           g           b           a        */
    { VG_LITE_RGB565,      2, MODE_RGBA,       { 0, 5},    { 5, 6},    {11, 5},    { 0, 0} },
    { VG_LITE_BGR565,      2, MODE_RGBA,       {11, 5},    { 5, 6},    { 0, 5},    { 0, 0} },
    { VG_LITE_RGBA4444,    2, MODE_RGBA,       { 0, 4},    { 4, 4},    { 8, 4},    {12, 4} },
    { VG_LITE_BGRA4444,    2, MODE_RGBA,       { 8, 4},    { 4, 4},    { 0, 4},    {12, 4} },
    /* RGBA5551/BGRA5551 share the A1R5G5B5 physical layout */
    { VG_LITE_RGBA5551,    2, MODE_RGBA,       {10, 5},    { 5, 5},    { 0, 5},    {15, 1} },
    { VG_LITE_BGRA5551,    2, MODE_RGBA,       {10, 5},    { 5, 5},    { 0, 5},    {15, 1} },
    { VG_LITE_ARGB1555,    2, MODE_RGBA,       { 1, 5},    { 6, 5},    {11, 5},    { 0, 1} },
    { VG_LITE_ABGR1555,    2, MODE_RGBA,       {11, 5},    { 6, 5},    { 1, 5},    { 0, 1} },
    { VG_LITE_BGRA8888,    4, MODE_RGBA,       {16, 8},    { 8, 8},    { 0, 8},    {24, 8} },
    { VG_LITE_ARGB8888,    4, MODE_RGBA,       { 8, 8},    {16, 8},    {24, 8},    { 0, 8} },
    { VG_LITE_ABGR8888,    4, MODE_RGBA,       {24, 8},    {16, 8},    { 8, 8},    { 0, 8} },
    { VG_LITE_BGRX8888,    4, MODE_RGBA,       {16, 8},    { 8, 8},    { 0, 8},    { 0, 0} },
    { VG_LITE_RGBX8888,    4, MODE_RGBA,       { 0, 8},    { 8, 8},    {16, 8},    { 0, 0} },
    { VG_LITE_RGBA8888,    4, MODE_RGBA,       { 0, 8},    { 8, 8},    {16, 8},    {24, 8} },
    /* VG_LITE_R8G8B8_SRGB: true 24bpp — memory keeps packed [R,G,B]
     * bytes; sampling applies sRGB->linear decode. No alpha channel:
     * a.bits == 0 -> read back as opaque 0xFF (matches Vulkan sampling
     * of a 3-component format, A=1.0). */
    { VG_LITE_R8G8B8_SRGB,   3, MODE_RGBA,       { 0, 8},    { 8, 8},    {16, 8},    { 0, 0} },
    { VG_LITE_A8,          1, MODE_A_REPLICATE, {0, 0},    { 0, 0},    { 0, 0},    { 0, 0} },
{ VG_LITE_A4,          1, MODE_A_REPLICATE, {0, 0},    { 0, 0},    { 0, 0},    { 0, 0} }, /* packed nibbles, special-cased in read_pixel_ptr */
    { VG_LITE_INDEX_8,     1, MODE_RAW_INDEX,  { 0, 0},    { 0, 0},    { 0, 0},    { 0, 0} },
    { VG_LITE_L8,          1, MODE_LUMA,       { 0, 0},    { 0, 0},    { 0, 0},    { 0, 0} },
};

/* Expand an n-bit channel value to 8 bits. Bit replication keeps the
 * exact same values as the previous per-format hand-written formulas:
 * 4-bit: v<<4|v, 5-bit: v<<3|v>>2, 6-bit: v<<2|v>>4. */
static uint8_t expand_channel(uint32_t v, uint8_t bits)
{
    if (bits == 8) return (uint8_t)v;
    if (bits == 1) return v ? 0xFF : 0x00;
    return (uint8_t)((v << (8 - bits)) | (v >> (2 * bits - 8)));
}

static const fmt_desc_t *find_fmt(vg_lite_buffer_format_t format)
{
    for (size_t i = 0; i < sizeof(FMT_TABLE) / sizeof(FMT_TABLE[0]); i++)
        if (FMT_TABLE[i].format == format)
            return &FMT_TABLE[i];
    return NULL;
}

static uint32_t read_pixel_ptr(vg_lite_buffer_t *buffer, const void *base, int x, int y)
{
    unsigned char *ptr = (unsigned char *)base;
    if (!ptr || x < 0 || y < 0 || x >= (int)buffer->width || y >= (int)buffer->height)
        return 0;

    const fmt_desc_t *fmt = find_fmt(buffer->format);
    if (!fmt)
        return *(uint32_t*)(ptr + y * buffer->stride + x * 4); /* legacy fallback */

    size_t off = (size_t)y * buffer->stride + (size_t)x * fmt->bytes;

    switch (fmt->mode) {
    case MODE_RAW_INDEX:
        return ptr[off]; /* index only, CLUT lookup happens later */
    case MODE_A_REPLICATE: {
        /* A4: packed 2 pixels/byte, high nibble = even x; expand by bit
         * replication (n<<4)|n to match the GPU R8 expansion. */
        if (buffer->format == VG_LITE_A4) {
            uint32_t byte = ptr[(size_t)y * buffer->stride + (x >> 1)];
            uint32_t n = (x & 1) ? (byte & 0x0F) : (byte >> 4);
            uint32_t a = (n << 4) | n;
            return a | (a << 8) | (a << 16) | (a << 24);
        }
        uint32_t a = ptr[off];
        return a | (a << 8) | (a << 16) | (a << 24);
    }
    case MODE_LUMA: {
        uint32_t l = ptr[off];
        return l | (l << 8) | (l << 16) | (0xFFu << 24);
    }
    default: /* MODE_RGBA */
        break;
    }

    uint32_t p;
    if (fmt->bytes == 1)      p = ptr[off];
    else if (fmt->bytes == 2) p = *(uint16_t*)(ptr + off);
    else if (fmt->bytes == 3) p = (uint32_t)ptr[off] | ((uint32_t)ptr[off+1] << 8) |
                                       ((uint32_t)ptr[off+2] << 16); /* 24bpp [R,G,B] */
    else                      p = *(uint32_t*)(ptr + off);

    const chan_t *ch[4] = { &fmt->r, &fmt->g, &fmt->b, &fmt->a };
    uint32_t out[4];
    for (int i = 0; i < 4; i++) {
        /* bits == 0: channel absent (X formats) -> opaque alpha */
        out[i] = (ch[i]->bits == 0) ? 0xFF
              : expand_channel((p >> ch[i]->shift) & ((1u << ch[i]->bits) - 1), ch[i]->bits);
    }
    return out[0] | (out[1] << 8) | (out[2] << 16) | (out[3] << 24);
}

uint32_t vg_lite_read_pixel(vg_lite_buffer_t *buffer, int x, int y)
{
    const void *ptr = vg_lite_buffer_read_ptr(buffer);
    if (!ptr) return 0;
    uint32_t result = read_pixel_ptr(buffer, ptr, x, y);
    vg_lite_buffer_read_ptr_release(buffer);
    return result;
}

int vg_lite_check_pixel(vg_lite_buffer_t *buffer, int x, int y, uint32_t expected, int tolerance)
{
    uint32_t actual = vg_lite_read_pixel(buffer, x, y);
    int r_act = actual & 0xFF, g_act = (actual >> 8) & 0xFF, b_act = (actual >> 16) & 0xFF, a_act = (actual >> 24) & 0xFF;
    int r_exp = expected & 0xFF, g_exp = (expected >> 8) & 0xFF, b_exp = (expected >> 16) & 0xFF, a_exp = (expected >> 24) & 0xFF;

    if (buffer->format == VG_LITE_RGB565) {
        a_exp = 0xFF;
        a_act = 0xFF;
    }

    if (abs(r_act - r_exp) > tolerance || abs(g_act - g_exp) > tolerance ||
        abs(b_act - b_exp) > tolerance || abs(a_act - a_exp) > tolerance) {
        printf("  PIXEL MISMATCH at (%d,%d): got R=%d G=%d B=%d A=%d, expected R=%d G=%d B=%d A=%d (tol=%d)\n",
               x, y, r_act, g_act, b_act, a_act, r_exp, g_exp, b_exp, a_exp, tolerance);
        return 0;
    }
    return 1;
}

void unpack_rgba(uint32_t pixel, int *r, int *g, int *b, int *a)
{
    *r = pixel & 0xFF;
    *g = (pixel >> 8) & 0xFF;
    *b = (pixel >> 16) & 0xFF;
    *a = (pixel >> 24) & 0xFF;
}


static int transform_point(vg_lite_float_t inv[3][3], float dx, float dy, float *sx, float *sy)
{
    float w = inv[2][0]*dx + inv[2][1]*dy + inv[2][2];
    if (fabsf(w) < 1e-6f) return 0;
    *sx = (inv[0][0]*dx + inv[0][1]*dy + inv[0][2]) / w;
    *sy = (inv[1][0]*dx + inv[1][1]*dy + inv[1][2]) / w;
    return 1;
}

/* sRGB EOTF: sRGB-encoded byte -> linear-domain byte (rounded).
 * Matches Vulkan _SRGB texel decode: c <= 0.04045 ? c/12.92 : ((c+0.055)/1.055)^2.4
 * Alpha is never converted. */
static uint8_t srgb_decode_8[256];
static int srgb_decode_ready = 0;
static void srgb_decode_init(void)
{
    if (srgb_decode_ready) return;
    srgb_decode_ready = 1;
    for (int i = 0; i < 256; i++) {
        float c = (float)i / 255.0f;
        float l = (c <= 0.04045f) ? c / 12.92f
                                  : powf((c + 0.055f) / 1.055f, 2.4f);
        int v = (int)(l * 255.0f + 0.5f);
        srgb_decode_8[i] = (uint8_t)(v > 255 ? 255 : v);
    }
}

/* Vulkan _SRGB sampling: per spec the sRGB->linear decode happens in the
 * texel output pipeline BEFORE filtering, so each fetched texel's RGB is
 * decoded prior to the (bi)linear weights being applied. Alpha untouched. */
static void srgb_decode_texel(vg_lite_buffer_t *src, int *r, int *g, int *b)
{
    if (src->format != VG_LITE_R8G8B8_SRGB) return;
    srgb_decode_init();
    *r = srgb_decode_8[*r];
    *g = srgb_decode_8[*g];
    *b = srgb_decode_8[*b];
}

/* Vulkan spec §15.1 LINEAR sampling:
 *   texel center at (i+0.5)/size, i = floor(u - 0.5), alpha = frac(u - 0.5)
 *   result = tex[i]*(1-a) + tex[i+1]*a, clamp-to-edge: i,i+1 ∈ [0,size-1] */
static void vulkan_linear_sample(vg_lite_buffer_t *src, float sx, float sy,
                                  int *sr, int *sg, int *sb, int *sa)
{
    int w = (int)src->width, h = (int)src->height;

    float ux = sx - 0.5f, uy = sy - 0.5f;
    int ix = (int)floorf(ux), iy = (int)floorf(uy);
    float fx = ux - floorf(ux), fy = uy - floorf(uy);

    int x0 = ix < 0 ? 0 : (ix >= w ? w - 1 : ix);
    int x1 = ix + 1; if (x1 < 0) x1 = 0; else if (x1 >= w) x1 = w - 1;
    int y0 = iy < 0 ? 0 : (iy >= h ? h - 1 : iy);
    int y1 = iy + 1; if (y1 < 0) y1 = 0; else if (y1 >= h) y1 = h - 1;

    int r00, g00, b00, a00, r10, g10, b10, a10;
    int r01, g01, b01, a01, r11, g11, b11, a11;
    unpack_rgba(vg_lite_read_pixel(src, x0, y0), &r00, &g00, &b00, &a00);
    unpack_rgba(vg_lite_read_pixel(src, x1, y0), &r10, &g10, &b10, &a10);
    unpack_rgba(vg_lite_read_pixel(src, x0, y1), &r01, &g01, &b01, &a01);
    unpack_rgba(vg_lite_read_pixel(src, x1, y1), &r11, &g11, &b11, &a11);

    srgb_decode_texel(src, &r00, &g00, &b00);
    srgb_decode_texel(src, &r10, &g10, &b10);
    srgb_decode_texel(src, &r01, &g01, &b01);
    srgb_decode_texel(src, &r11, &g11, &b11);

    float w00 = (1-fx)*(1-fy), w10 = fx*(1-fy), w01 = (1-fx)*fy, w11 = fx*fy;
    *sr = (int)(r00*w00 + r10*w10 + r01*w01 + r11*w11 + 0.5f);
    *sg = (int)(g00*w00 + g10*w10 + g01*w01 + g11*w11 + 0.5f);
    *sb = (int)(b00*w00 + b10*w10 + b01*w01 + b11*w11 + 0.5f);
    *sa = (int)(a00*w00 + a10*w10 + a01*w01 + a11*w11 + 0.5f);
}

/* Nearest neighbor sampling: snap to nearest texel center */
static void vulkan_nearest_sample(vg_lite_buffer_t *src, float sx, float sy,
                                   int *sr, int *sg, int *sb, int *sa)
{
    int w = (int)src->width, h = (int)src->height;
    int ix = (int)floorf(sx);
    int iy = (int)floorf(sy);
    if (ix < 0) ix = 0; else if (ix >= w) ix = w - 1;
    if (iy < 0) iy = 0; else if (iy >= h) iy = h - 1;
    unpack_rgba(vg_lite_read_pixel(src, ix, iy), sr, sg, sb, sa);
    srgb_decode_texel(src, sr, sg, sb);
}

static uint32_t compute_expected_blit_pixel(vg_lite_buffer_t *src,
                                             vg_lite_float_t inv[3][3],
                                             vg_lite_float_t fwd[3][3],
                                             int dst_w, int dst_h,
                                             int x, int y,
                                             uint32_t dst_px,
                                             int blend_mode, int is_bilinear,
                                             int image_mode, int flags, uint32_t color,
                                             uint32_t *clut)
{
    float sx, sy;
    int has_src = transform_point(inv, (float)x + 0.5f, (float)y + 0.5f, &sx, &sy);
    if (!has_src) return dst_px;

    float sw = (float)src->width, sh = (float)src->height;
    float src_uv_x = sx / sw, src_uv_y = sy / sh;
    if (src_uv_x < -0.001f || src_uv_x > 1.001f || src_uv_y < -0.001f || src_uv_y > 1.001f)
        return dst_px;  /* out-of-bounds: discard, preserve dst (matches blit_native.frag) */
    if (src_uv_x < 0.0f) src_uv_x = 0.0f;
    else if (src_uv_x > 1.0f) src_uv_x = 1.0f;
    if (src_uv_y < 0.0f) src_uv_y = 0.0f;
    else if (src_uv_y > 1.0f) src_uv_y = 1.0f;
    sx = src_uv_x * sw;
    sy = src_uv_y * sh;

    int sr, sg, sb, sa;
    if (is_bilinear)
        vulkan_linear_sample(src, sx, sy, &sr, &sg, &sb, &sa);
    else
        vulkan_nearest_sample(src, sx, sy, &sr, &sg, &sb, &sa);

    int flag_index8 = (flags & 16);

    if (flag_index8 && clut) {
        int idx = sr;
        uint32_t abgr = clut[idx];
        sb = (abgr >> 16) & 0xFF;
        sg = (abgr >>  8) & 0xFF;
        sr = (abgr >>  0) & 0xFF;
        sa = (abgr >> 24) & 0xFF;
    }

    int flag_a8 = (flags & 8);
    int im_none = (image_mode == 0x1F03);
    int im_multiply = (image_mode == 0x1F01);
    int im_recolor = (image_mode == 0x1F04);

    if (im_none) {
        sr = (color >> 0) & 0xFF;
        sg = (color >> 8) & 0xFF;
        sb = (color >> 16) & 0xFF;
        sa = (color >> 24) & 0xFF;
    }

    if (flag_a8 && !im_none) {
        sr = 0; sg = 0; sb = 0;
    }

    if (im_multiply) {
        int cr = (color >> 0) & 0xFF;
        int cg = (color >> 8) & 0xFF;
        int cb = (color >> 16) & 0xFF;
        int ca = (color >> 24) & 0xFF;
        if (flag_a8) {
            /* A8 source acts as alpha mask: rgb = color.rgb * src.a,
             * alpha = color.a * src.a (matches blit_native.frag A8 branch). */
            sr = (sa * cr + 127) / 255;
            sg = (sa * cg + 127) / 255;
            sb = (sa * cb + 127) / 255;
            sa = (sa * ca + 127) / 255;
        } else {
            sr = (sr * cr + 127) / 255;
            sb = (sb * cb + 127) / 255;
            sa = (sa * ca + 127) / 255;
            sg = (sg * cg + 127) / 255;
        }
    }

    if (im_recolor) {
        int cr = (color >> 0) & 0xFF;
        int cg = (color >> 8) & 0xFF;
        int cb = (color >> 16) & 0xFF;
        sr = (cr * sa + 127) / 255;
        sg = (cg * sa + 127) / 255;
        sb = (cb * sa + 127) / 255;
    }

    int dr, dg, db, da;
    unpack_rgba(dst_px, &dr, &dg, &db, &da);

    int or_, og, ob, oa;
    switch (blend_mode) {
    case 0: /* NONE: S */
        or_ = sr; og = sg; ob = sb; oa = sa;
        break;
    case 1: /* SRC_OVER: S + D*(1-Sa) */
        or_ = sr + (dr * (255 - sa) + 127) / 255;
        og  = sg + (dg * (255 - sa) + 127) / 255;
        ob  = sb + (db * (255 - sa) + 127) / 255;
        oa  = sa + (da * (255 - sa) + 127) / 255;
        break;
    case 2: /* DST_OVER: S*(1-Da) + D */
        or_ = (sr * (255 - da) + 127) / 255 + dr;
        og  = (sg * (255 - da) + 127) / 255 + dg;
        ob  = (sb * (255 - da) + 127) / 255 + db;
        oa  = (sa * (255 - da) + 127) / 255 + da;
        break;
    case 3: /* SRC_IN: S*Da */
        or_ = (sr * da + 127) / 255;
        og  = (sg * da + 127) / 255;
        ob  = (sb * da + 127) / 255;
        oa  = (sa * da + 127) / 255;
        break;
    case 4: /* DST_IN: D*Sa */
        or_ = (dr * sa + 127) / 255;
        og  = (dg * sa + 127) / 255;
        ob  = (db * sa + 127) / 255;
        oa  = (da * sa + 127) / 255;
        break;
    case 5: /* MULTIPLY: S*(1-Da) + D*(1-Sa) + S*D */
        or_ = (sr * (255 - da) + dr * (255 - sa) + sr * dr + 127) / 255;
        og  = (sg * (255 - da) + dg * (255 - sa) + sg * dg + 127) / 255;
        ob  = (sb * (255 - da) + db * (255 - sa) + sb * db + 127) / 255;
        oa  = (sa * (255 - da) + da * (255 - sa) + sa * da + 127) / 255;
        break;
    case 6: /* SCREEN: S + D - S*D */
        or_ = (sr * 255 + dr * 255 - sr * dr + 127) / 255;
        og  = (sg * 255 + dg * 255 - sg * dg + 127) / 255;
        ob  = (sb * 255 + db * 255 - sb * db + 127) / 255;
        oa  = (sa * 255 + da * 255 - sa * da + 127) / 255;
        break;
    case 9: /* ADDITIVE: S + D */
        or_ = sr + dr;
        og  = sg + dg;
        ob  = sb + db;
        oa  = sa + da;
        break;
    case 10: /* SUBTRACT: D*(1-Sa) */
        or_ = (dr * (255 - sa) + 127) / 255;
        og  = (dg * (255 - sa) + 127) / 255;
        ob  = (db * (255 - sa) + 127) / 255;
        oa  = (da * (255 - sa) + 127) / 255;
        break;
    case 11: /* NORMAL_LVGL (non-premultiplied): RGB = S*Sa + D*(1-Sa),
              * A = Da + (Sa-Da)*Sa = Sa*Sa + Da*(1-Sa) (same lerp) */
        /* +127: GPU fixed-function blend rounds to nearest, plain
         * truncation is off by one against the hardware. */
        or_ = (sr * sa + dr * (255 - sa) + 127) / 255;
        og  = (sg * sa + dg * (255 - sa) + 127) / 255;
        ob  = (sb * sa + db * (255 - sa) + 127) / 255;
        oa  = (sa * sa + da * (255 - sa) + 127) / 255;
        break;
    case 12: /* ADDITIVE_LVGL: (S+D)*Sa + D*(1-Sa) = S*Sa + D */
        or_ = (sr * sa + 127) / 255 + dr;
        og  = (sg * sa + 127) / 255 + dg;
        ob  = (sb * sa + 127) / 255 + db;
        oa  = sa + (da * (255 - sa) + 127) / 255;
        break;
    default:
        or_ = sr; og = sg; ob = sb; oa = sa;
        break;
    }
    if (or_ > 255) or_ = 255; if (or_ < 0) or_ = 0;
    if (og > 255) og = 255;  if (og < 0) og = 0;
    if (ob > 255) ob = 255;  if (ob < 0) ob = 0;
    if (oa > 255) oa = 255;  if (oa < 0) oa = 0;
    return or_ | (og << 8) | (ob << 16) | (oa << 24);
}

struct vg_lite_expected_buffer {
    uint32_t *pixels;
    int width;
    int height;
    vg_lite_buffer_format_t format;
};

vg_lite_expected_buffer_t *vg_lite_expected_create(int width, int height,
                                                    vg_lite_buffer_format_t format)
{
    vg_lite_expected_buffer_t *eb = calloc(1, sizeof(*eb));
    if (!eb) return NULL;
    eb->width = width;
    eb->height = height;
    eb->format = format;
    eb->pixels = calloc((size_t)width * height, sizeof(uint32_t));
    if (!eb->pixels) { free(eb); return NULL; }
    return eb;
}

void vg_lite_expected_destroy(vg_lite_expected_buffer_t *eb)
{
    if (!eb) return;
    free(eb->pixels);
    free(eb);
}

void vg_lite_expected_clear(vg_lite_expected_buffer_t *eb,
                             vg_lite_rectangle_t *rect,
                             vg_lite_color_t color)
{
    if (!eb) return;

    /* VGLite color is 0xAABBGGRR: A at bits 24-31, B at bits 16-23, G at bits 8-15, R at bits 0-7 */
    uint8_t a = (color >> 24) & 0xFF;
    uint8_t b = (color >> 16) & 0xFF;
    uint8_t g = (color >> 8)  & 0xFF;
    uint8_t r = (color)       & 0xFF;
    uint32_t rgba8888 = r | (g << 8) | (b << 16) | (a << 24);

    uint32_t c;
    switch (eb->format) {
    case VG_LITE_RGB565:
    case VG_LITE_BGR565:
    case VG_LITE_RGBX8888:
    case VG_LITE_BGRX8888:
        c = rgba8888 | 0xFF000000;
        break;
    case VG_LITE_A8:
        c = a * 0x01010101u;
        break;
    case VG_LITE_L8: {
        uint8_t lum = (uint8_t)(0.2126f * r + 0.7152f * g + 0.0722f * b + 0.5f);
        c = lum | (lum << 8) | (lum << 16) | (0xFFu << 24);
        break;
    }
    default:
        c = rgba8888;
        break;
    }

    int x0 = 0, y0 = 0, x1 = eb->width, y1 = eb->height;
    if (rect) {
        x0 = rect->x; y0 = rect->y;
        x1 = rect->x + rect->width;
        y1 = rect->y + rect->height;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > eb->width)  x1 = eb->width;
    if (y1 > eb->height) y1 = eb->height;

    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            eb->pixels[y * eb->width + x] = c;
}

void vg_lite_expected_blit(vg_lite_expected_buffer_t *eb,
                            vg_lite_buffer_t *src,
                            vg_lite_matrix_t *matrix,
                            int blend_mode, int filter,
                            int image_mode, int flags, uint32_t color,
                            uint32_t *clut)
{
    if (!eb || !src) return;
    vg_lite_float_t inv[3][3];
    if (!mat3_inverse(matrix->m, inv)) return;

    int is_bilinear = (filter != 0 && filter != VG_LITE_FILTER_POINT);

    for (int y = 0; y < eb->height; y++) {
        for (int x = 0; x < eb->width; x++) {
            uint32_t dst_px = eb->pixels[y * eb->width + x];
            eb->pixels[y * eb->width + x] = compute_expected_blit_pixel(
                src, inv, matrix->m, eb->width, eb->height, x, y, dst_px, blend_mode, is_bilinear,
                image_mode, flags, color, clut);
        }
    }
    vg_lite_buffer_read_ptr_release(src);
}

int vg_lite_expected_verify(vg_lite_expected_buffer_t *eb,
                             vg_lite_buffer_t *actual,
                             int tolerance)
{
    if (!eb || !actual) return -1;
    int total = eb->width * eb->height;
    int fail = 0;
    int max_print = 10;
    int is_l8 = (actual->format == VG_LITE_L8 || actual->format == VG_LITE_A8);
    int is_565 = (actual->format == VG_LITE_RGB565 || actual->format == VG_LITE_BGR565);
    int is_4444 = (actual->format == VG_LITE_RGBA4444 || actual->format == VG_LITE_BGRA4444);
    int is_5551 = (actual->format == VG_LITE_RGBA5551 || actual->format == VG_LITE_BGRA5551 ||
                   actual->format == VG_LITE_ARGB1555 || actual->format == VG_LITE_ABGR1555);
    int is_x8888 = (actual->format == VG_LITE_RGBX8888 || actual->format == VG_LITE_BGRX8888);

    for (int y = 0; y < eb->height; y++) {
        for (int x = 0; x < eb->width; x++) {
            uint32_t expected = eb->pixels[y * eb->width + x];
            uint32_t got = vg_lite_read_pixel(actual, x, y);

            int ar, ag, ab, aa, er, eg, eb_, ea;
            unpack_rgba(got, &ar, &ag, &ab, &aa);
            unpack_rgba(expected, &er, &eg, &eb_, &ea);

            if (is_l8) {
                int el = (int)(0.2126f * er + 0.7152f * eg + 0.0722f * eb_ + 0.5f);
                if (actual->format == VG_LITE_A8) el = ea;
                er = el; eg = el; eb_ = el; ea = 0xFF;
                ar = ar; ag = ar; ab = ar; aa = 0xFF;
            } else if (is_565) {
                int r5 = er >> 3, g6 = eg >> 2, b5 = eb_ >> 3;
                er = (r5 << 3) | (r5 >> 2); eg = (g6 << 2) | (g6 >> 4); eb_ = (b5 << 3) | (b5 >> 2);
                ea = 0xFF; aa = 0xFF;
            } else if (is_4444) {
                /* GPU expands 4-bit channels as v*17, CPU expected uses (v>>4)<<4.
                 * Quantize both actual and expected to 4-bit range for fair comparison. */
                er = (er >> 4) << 4; eg = (eg >> 4) << 4;
                eb_ = (eb_ >> 4) << 4; ea = (ea >> 4) << 4;
                ar = (ar >> 4) << 4; ag = (ag >> 4) << 4;
                ab = (ab >> 4) << 4; aa = (aa >> 4) << 4;
            } else if (is_5551) {
                /* 5-bit RGB + 1-bit alpha storage: quantize both sides to
                 * storage precision. A1 rounding: a >= 128 (a/255 >= 0.5). */
                int r5 = er >> 3, g5 = eg >> 3, b5 = eb_ >> 3;
                er = (r5 << 3) | (r5 >> 2); eg = (g5 << 3) | (g5 >> 2); eb_ = (b5 << 3) | (b5 >> 2);
                ea = (ea >= 128) ? 0xFF : 0x00;
                aa = (aa >= 128) ? 0xFF : 0x00;
            } else if (is_x8888) {
                /* X channel has no defined alpha semantics: read_pixel forces
                 * A=0xFF on the actual side, so force expected alpha to 0xFF. */
                ea = 0xFF; aa = 0xFF;
            }

            if (abs(ar - er) > tolerance || abs(ag - eg) > tolerance ||
                abs(ab - eb_) > tolerance || abs(aa - ea) > tolerance) {
                if (fail < max_print)
                    printf("  MISMATCH (%d,%d): got R=%d G=%d B=%d A=%d, exp R=%d G=%d B=%d A=%d\n",
                           x, y, ar, ag, ab, aa, er, eg, eb_, ea);
                fail++;
            }
        }
    }

    vg_lite_buffer_read_ptr_release(actual);

    if (fail > max_print) printf("  ... %d more mismatches\n", fail - max_print);
    int pass_rate = (total > 0) ? ((total - fail) * 100) / total : 100;
    printf("  VERIFY: %d/%d pixels match (%d%% pass rate)\n", total - fail, total, pass_rate);
    return fail;
}

void vg_lite_expected_copy(vg_lite_expected_buffer_t *eb, vg_lite_buffer_t *buf)
{
    if (!eb || !buf) return;
    for (int y = 0; y < eb->height; y++)
        for (int x = 0; x < eb->width; x++)
            eb->pixels[y * eb->width + x] = vg_lite_read_pixel(buf, x, y);
    vg_lite_buffer_read_ptr_release(buf);
}

int vg_lite_verify_raw(vg_lite_buffer_t *actual, const char *golden_path, int tolerance)
{
    FILE *fp = fopen(golden_path, "rb");
    if (!fp) { printf("golden load fail: %s\n", golden_path); return -1; }

    int32_t header[4];
    if (fread(header, 4, 4, fp) != 4) { fclose(fp); return -1; }

    vg_lite_buffer_t golden = {0};
    golden.width = header[0];
    golden.height = header[1];
    golden.stride = header[2];
    int fmt = header[3];
    switch (fmt) {
        case 0: case 1024: golden.format = VG_LITE_RGBA8888; break;
        case 1: case 1025: golden.format = VG_LITE_BGRA8888; break;
        case 4: case 1028: golden.format = VG_LITE_RGB565; break;
        case 5: case 1029: golden.format = VG_LITE_BGR565; break;
        default: golden.format = VG_LITE_RGBA8888; break;
    }

    int bpp = vg_lite_format_bpp(golden.format) / 8;
    if (golden.stride == 0) golden.stride = golden.width * bpp;
    int data_size = golden.stride * golden.height;
    uint8_t *pixels = malloc(data_size);
    if (!pixels || fread(pixels, 1, data_size, fp) != data_size) {
        free(pixels); fclose(fp); printf("golden read fail: %s\n", golden_path); return -1;
    }
    fclose(fp);
    golden.memory = pixels;

    vg_lite_expected_buffer_t *eb = vg_lite_expected_create(golden.width, golden.height, golden.format);
    vg_lite_expected_copy(eb, &golden);
    int fail = vg_lite_expected_verify(eb, actual, tolerance);
    vg_lite_expected_destroy(eb);
    free(pixels);
    return fail;
}

static void *gen_checker(vg_lite_buffer_format_t format, uint32_t width, uint32_t height)
{
    int checker = 20;
    int color0[4], color1[4];
    int bpp = vg_lite_format_bpp(format);
    uint32_t *pdata32;
    uint16_t *pdata16;
    uint8_t  *pdata8;
    uint8_t  *pdata3;
    void     *pdata;
    uint32_t pixel[2];
    int x, y, idx;

    color0[0] = (int)Random_r(0, 255);
    color0[1] = (int)Random_r(0, 255);
    color0[2] = (int)Random_r(0, 255);
    color0[3] = (int)Random_r(0, 255);
    color1[0] = (int)Random_r(0, 255);
    color1[1] = (int)Random_r(0, 255);
    color1[2] = (int)Random_r(0, 255);
    color1[3] = (int)Random_r(0, 255);

    pdata = malloc((size_t)(bpp / 8) * width * height);
    pdata32 = (uint32_t *)pdata;
    pdata16 = (uint16_t *)pdata;
    pdata8  = (uint8_t  *)pdata;
    pdata3  = (uint8_t  *)pdata;

    pixel[0] = pack_pixel(format, color0[0], color0[1], color0[2], color0[3]);
    pixel[1] = pack_pixel(format, color1[0], color1[1], color1[2], color1[3]);

    for (y = 0; y < (int)height; y++) {
        for (x = 0; x < (int)width; x++) {
            idx = ((x / checker) + (y / checker)) % 2;
            switch (bpp) {
            case 32: *pdata32++ = pixel[idx];            break;
            case 24: *pdata3++ = (uint8_t)pixel[idx];         /* R */
                     *pdata3++ = (uint8_t)(pixel[idx] >> 8);  /* G */
                     *pdata3++ = (uint8_t)(pixel[idx] >> 16); break; /* B */
            case 16: *pdata16++ = (uint16_t)pixel[idx];  break;
            case 8:  *pdata8++  = (uint8_t)pixel[idx];   break;
            default: break;
            }
        }
    }
    return pdata;
}

static void *gen_gradient(vg_lite_buffer_format_t format, uint32_t width, uint32_t height)
{
    int orient;
    int color0[4], color1[4], color[4];
    int x, y;
    float ratio;
    uint32_t pixel;
    uint32_t *pdata32;
    uint16_t *pdata16;
    uint8_t  *pdata8;
    uint8_t  *pdata3;
    void *pdata;
    int bpp = vg_lite_format_bpp(format);

    pdata = malloc((size_t)(bpp / 8) * width * height);
    pdata32 = (uint32_t *)pdata;
    pdata16 = (uint16_t *)pdata;
    pdata8  = (uint8_t  *)pdata;
    pdata3  = (uint8_t  *)pdata;

    orient = (int)Random_r(0, 1);

    color0[0] = (int)Random_r(0, 255);
    color0[1] = (int)Random_r(0, 255);
    color0[2] = (int)Random_r(0, 255);
    color0[3] = (int)Random_r(0, 255);
    color1[0] = (int)Random_r(0, 255);
    color1[1] = (int)Random_r(0, 255);
    color1[2] = (int)Random_r(0, 255);
    color1[3] = (int)Random_r(0, 255);

    for (y = 0; y < (int)height; y++) {
        for (x = 0; x < (int)width; x++) {
            if (orient == 0)
                ratio = (float)x / (width - 1);
            else
                ratio = (float)y / (height - 1);

            color[0] = (int)(ratio * color1[0] + (1.0f - ratio) * color0[0]);
            color[1] = (int)(ratio * color1[1] + (1.0f - ratio) * color0[1]);
            color[2] = (int)(ratio * color1[2] + (1.0f - ratio) * color0[2]);
            color[3] = (int)(ratio * color1[3] + (1.0f - ratio) * color0[3]);

            pixel = pack_pixel(format, color[0], color[1], color[2], color[3]);
            switch (bpp) {
            case 32: *pdata32++ = pixel;                   break;
            case 24: *pdata3++ = (uint8_t)pixel;           /* R */
                     *pdata3++ = (uint8_t)(pixel >> 8);    /* G */
                     *pdata3++ = (uint8_t)(pixel >> 16);   break; /* B */
            case 16: *pdata16++ = (uint16_t)pixel;         break;
            case 8:  *pdata8++  = (uint8_t)pixel;          break;
            default: break;
            }
        }
    }
    return pdata;
}

static void *gen_solid(vg_lite_buffer_format_t format, uint32_t width, uint32_t height)
{
    uint32_t r, g, b, a, pixel;
    void *data;
    uint8_t  *pdata8;
    uint8_t  *pdata3;
    uint32_t *pdata32;
    uint16_t *pdata16;
    uint32_t bpp = vg_lite_format_bpp(format);
    int i, j;

    r = (uint32_t)Random_r(0, 255);
    g = (uint32_t)Random_r(0, 255);
    b = (uint32_t)Random_r(0, 255);
    a = (uint32_t)Random_r(0, 255);

    data = malloc((size_t)width * height * bpp / 8);
    pdata8  = (uint8_t  *)data;
    pdata3  = (uint8_t  *)data;
    pdata32 = (uint32_t *)data;
    pdata16 = (uint16_t *)data;

    pixel = pack_pixel(format, r, g, b, a);
    for (i = 0; i < (int)height; i++) {
        for (j = 0; j < (int)width; j++) {
            switch (bpp) {
            case 32: *pdata32++ = pixel;                   break;
            case 24: *pdata3++ = (uint8_t)pixel;           /* R */
                     *pdata3++ = (uint8_t)(pixel >> 8);    /* G */
                     *pdata3++ = (uint8_t)(pixel >> 16);   break; /* B */
            case 16: *pdata16++ = (uint16_t)pixel;         break;
            case 8:  *pdata8++  = (uint8_t)pixel;          break;
            default: break;
            }
        }
    }
    return data;
}

/* ---- CPU-side gradient draw simulation ---- */

/* Parse S8 path data into vertices (moveto/lineto segments).
 * Returns vertex count, fills pts[] with x,y pairs.
 * Format: 2=moveto, 4=lineto, 0=end. Each opcode followed by x,y (int8). */
static int parse_s8_path(vg_lite_path_t *path, float *pts, int max_pts)
{
    int count = 0;
    int i = 0;
    char *data = (char *)path->path;
    int len = (int)path->path_length;

    while (i < len && count < max_pts) {
        char op = data[i++];
        if (op == 0) break; /* end */
        if (op == 2 || op == 4) {
            /* moveto or lineto: followed by x, y */
            if (i + 1 >= len) break;
            pts[count * 2]     = (float)((int8_t)data[i]);
            pts[count * 2 + 1] = (float)((int8_t)data[i + 1]);
            i += 2;
            count++;
        } else {
            /* Unknown opcode: skip to next */
            break;
        }
    }
    return count;
}

/* Point-in-polygon using even-odd ray casting.
 * Returns 1 if inside, 0 if outside. */
static int point_in_polygon_evenodd(float px, float py, float *pts, int n)
{
    int inside = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        float xi = pts[i * 2], yi = pts[i * 2 + 1];
        float xj = pts[j * 2], yj = pts[j * 2 + 1];
        if (((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / (yj - yi) + xi))
            inside = !inside;
    }
    return inside;
}

/* Transform a point through a 3x3 matrix: out = m * {x, y, 1} */
static void mat3_transform_point(const float m[3][3], float x, float y,
                                  float *ox, float *oy)
{
    float w = m[2][0] * x + m[2][1] * y + m[2][2];
    if (fabsf(w) < 1e-6f) w = 1e-6f;
    *ox = (m[0][0] * x + m[0][1] * y + m[0][2]) / w;
    *oy = (m[1][0] * x + m[1][1] * y + m[1][2]) / w;
}

/* Apply blend mode to source (from gradient) and destination pixel. */
static uint32_t blend_grad_pixel(int sr, int sg, int sb, int sa,
                                  uint32_t dst_px, int blend_mode)
{
    int dr, dg, db, da;
    unpack_rgba(dst_px, &dr, &dg, &db, &da);

    int or_, og, ob, oa;
    switch (blend_mode) {
    case 0: /* NONE */
        or_ = sr; og = sg; ob = sb; oa = sa;
        break;
    case 1: /* SRC_OVER */
        or_ = sr + (dr * (255 - sa) + 127) / 255;
        og  = sg + (dg * (255 - sa) + 127) / 255;
        ob  = sb + (db * (255 - sa) + 127) / 255;
        oa  = sa + (da * (255 - sa) + 127) / 255;
        break;
    default:
        or_ = sr; og = sg; ob = sb; oa = sa;
        break;
    }
    if (or_ > 255) or_ = 255; if (or_ < 0) or_ = 0;
    if (og > 255) og = 255;  if (og < 0) og = 0;
    if (ob > 255) ob = 255;  if (ob < 0) ob = 0;
    if (oa > 255) oa = 255;  if (oa < 0) oa = 0;
    return or_ | (og << 8) | (ob << 16) | (oa << 24);
}

void vg_lite_expected_draw_grad(vg_lite_expected_buffer_t *eb,
                                 vg_lite_path_t *path,
                                 int fill_rule,
                                 vg_lite_matrix_t *path_matrix,
                                 vg_lite_buffer_t *grad_image,
                                 vg_lite_matrix_t *grad_matrix,
                                 int blend)
{
    if (!eb || !path || !grad_image) return;

    /* Parse path vertices in path-local coordinates */
    float local_pts[64 * 2]; /* max 64 vertices */
    int vtx_count = parse_s8_path(path, local_pts, 64);
    if (vtx_count < 3) return; /* need at least a triangle */

    /* Build inverse path matrix: screen_pixel → path_local_coord */
    float mat_inv[3][3];
    vg_lite_matrix_t identity = {0};
    vg_lite_identity(&identity);
    if (!path_matrix) path_matrix = &identity;
    if (!mat3_inverse(path_matrix->m, mat_inv)) {
        mat_inv[0][0] = 1.0f; mat_inv[1][1] = 1.0f; mat_inv[2][2] = 1.0f;
    }

    /* Build inverse gradient matrix, normalized by texture size */
    if (!grad_matrix) grad_matrix = &identity;
    float grad_inv[3][3] = {0};
    float gm[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            gm[i][j] = grad_matrix->m[i][j];
    if (!mat3_inverse(gm, grad_inv)) {
        grad_inv[0][0] = 1.0f; grad_inv[1][1] = 1.0f; grad_inv[2][2] = 1.0f;
    }

    /* grad_norm = grad_inv / {tex_w, tex_h} */
    float grad_norm[3][3] = {0};
    grad_norm[0][0] = grad_inv[0][0] / grad_image->width;
    grad_norm[0][1] = grad_inv[0][1] / grad_image->width;
    grad_norm[0][2] = grad_inv[0][2] / grad_image->width;
    grad_norm[1][0] = grad_inv[1][0] / grad_image->height;
    grad_norm[1][1] = grad_inv[1][1] / grad_image->height;
    grad_norm[1][2] = grad_inv[1][2] / grad_image->height;
    grad_norm[2][2] = 1.0f;

    /* combined_pattern = grad_norm * mat_inv */
    float combined_pattern[3][3];
    memcpy(combined_pattern, grad_norm, sizeof(grad_norm));

    /* For each pixel in the expected buffer */
    for (int y = 0; y < eb->height; y++) {
        for (int x = 0; x < eb->width; x++) {
            /* Screen pixel center (x+0.5, y+0.5) */
            float sx = (float)x + 0.5f;
            float sy = (float)y + 0.5f;

            /* Transform screen pixel → path-local coords */
            float px, py;
            mat3_transform_point(mat_inv, sx, sy, &px, &py);

            /* Point-in-polygon test (even-odd rule) */
            int inside;
            if (fill_rule == VG_LITE_FILL_NON_ZERO) {
                /* For simple paths, non-zero ≈ even-odd */
                inside = point_in_polygon_evenodd(px, py, local_pts, vtx_count);
            } else {
                /* VG_LITE_FILL_EVEN_ODD */
                inside = point_in_polygon_evenodd(px, py, local_pts, vtx_count);
            }

            if (!inside) continue;

            /* Compute gradient texture UV: combined_pattern * screen_pixel */
            float u, v;
            mat3_transform_point(combined_pattern, sx, sy, &u, &v);

            /* Pattern mode PAD: clamp UV to [0, 1] */
            if (u < 0.0f) u = 0.0f;
            if (u > 1.0f) u = 1.0f;
            if (v < 0.0f) v = 0.0f;
            if (v > 1.0f) v = 1.0f;

            /* Sample gradient texture with LINEAR filtering.
             * Vulkan LINEAR: texel center at (i+0.5)/size */
            float tex_x = u * grad_image->width;
            float tex_y = v * grad_image->height;
            int sr, sg, sb, sa;
            vulkan_linear_sample(grad_image, tex_x, tex_y, &sr, &sg, &sb, &sa);

            /* For RGB565 target: alpha is always 255 */
            if (eb->format == VG_LITE_RGB565 || eb->format == VG_LITE_BGR565) {
                sa = 0xFF;
            }

            /* Apply blend mode */
            uint32_t dst_px = eb->pixels[y * eb->width + x];
            eb->pixels[y * eb->width + x] = blend_grad_pixel(
                sr, sg, sb, sa, dst_px, blend);
        }
    }
    vg_lite_buffer_read_ptr_release(grad_image);
}

void vg_lite_expected_draw_radial_grad(vg_lite_expected_buffer_t *eb,
                                        vg_lite_path_t *path,
                                        int fill_rule,
                                        vg_lite_matrix_t *path_matrix,
                                        vg_lite_buffer_t *grad_image,
                                        vg_lite_matrix_t *grad_matrix,
                                        vg_lite_radial_gradient_parameter_t radial_grad,
                                        int blend,
                                        int spread_mode)
{
    if (!eb || !path || !grad_image) return;

    /* Parse path vertices in path-local coordinates */
    float local_pts[64 * 2];
    int vtx_count = parse_s8_path(path, local_pts, 64);
    if (vtx_count < 3) return;

    /* Build inverse path matrix: screen_pixel -> path_local_coord */
    float mat_inv[3][3];
    vg_lite_matrix_t identity = {0};
    vg_lite_identity(&identity);
    if (!path_matrix) path_matrix = &identity;
    if (!mat3_inverse(path_matrix->m, mat_inv)) {
        mat_inv[0][0] = 1.0f; mat_inv[1][1] = 1.0f; mat_inv[2][2] = 1.0f;
    }

    /* Compute the nine radial coefficients (same as GPU path in
     * vg_lite_draw.c vg_lite_draw_radial_grad, derived from gpu-vglite
     * vg_lite_path.c L4759-4991). grad_matrix maps gradient-local to screen;
     * its inverse maps screen pixels back to gradient-local space. */
    if (!grad_matrix) grad_matrix = &identity;

    float gm[3][3];
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            gm[i][j] = grad_matrix->m[i][j];
    float inv_m[3][3] = {0};
    if (!mat3_inverse(gm, inv_m)) {
        inv_m[0][0] = 1.0f; inv_m[1][1] = 1.0f; inv_m[2][2] = 1.0f;
    }
    float m00 = inv_m[0][0], m01 = inv_m[0][1], m02 = inv_m[0][2];
    float m10 = inv_m[1][0], m11 = inv_m[1][1], m12 = inv_m[1][2];

    float r  = radial_grad.r;
    float fx = radial_grad.fx;
    float fy = radial_grad.fy;
    if (r <= 0.0f) r = 1.0f;

    float ofx = fx - radial_grad.cx;
    float ofy = fy - radial_grad.cy;
    float focal_r2 = ofx*ofx + ofy*ofy;
    float r2 = r * r;
    if (focal_r2 > r2) {
        float scale = 0.9f * r / sqrtf(focal_r2);
        ofx *= scale;
        ofy *= scale;
    }

    float r2_fx2 = r2 - ofx*ofx;
    float r2_fy2 = r2 - ofy*ofy;
    float r2_fx2_2 = 2.0f * r2_fx2;
    float r2_fy2_2 = 2.0f * r2_fy2;
    float fxfy_2   = 2.0f * ofx * ofy;
    float r2_fx2_fy2 = r2_fx2 - ofy*ofy;
    if (fabsf(r2_fx2_fy2) < 1e-12f) r2_fx2_fy2 = (r2_fx2_fy2 >= 0) ? 1e-12f : -1e-12f;
    float r2_fx2_fy2sq = r2_fx2_fy2 * r2_fx2_fy2;

    float cx = 0.5f*(m00 + m01) + m02 - fx;
    float cy = 0.5f*(m10 + m11) + m12 - fy;

    float rgStepXLin    = (m00*ofx + m10*ofy) / r2_fx2_fy2;
    float rgStepYLin    = (m01*ofx + m11*ofy) / r2_fx2_fy2;
    float rgConstantLin = (cx*ofx + cy*ofy) / r2_fx2_fy2;
    float rgStepXXRad   = (m00*m00*r2_fy2 + m10*m10*r2_fx2 + m00*m10*fxfy_2) / r2_fx2_fy2sq;
    float rgStepYYRad   = (m01*m01*r2_fy2 + m11*m11*r2_fx2 + m01*m11*fxfy_2) / r2_fx2_fy2sq;
    float rgStepXYRad   = (m00*m01*r2_fy2_2 + m10*m11*r2_fx2_2 + (m00*m11 + m01*m10)*fxfy_2) / r2_fx2_fy2sq;
    float rgStepXRad    = (m00*cx*r2_fy2_2 + m10*cy*r2_fx2_2 + (m00*cy + m10*cx)*fxfy_2) / r2_fx2_fy2sq;
    float rgStepYRad    = (m01*cx*r2_fy2_2 + m11*cy*r2_fx2_2 + (m01*cy + m11*cx)*fxfy_2) / r2_fx2_fy2sq;
    float rgConstantRad = (cx*cx*r2_fy2 + cy*cy*r2_fx2 + cx*cy*fxfy_2) / r2_fx2_fy2sq;

    /* LUT sampling: grad_image is a 1D texture (height == 1). Map u ∈ [0,1]
     * to texel x ∈ [0, width-1] for linear sampling. */
    float lut_w = (float)grad_image->width;
    float lut_h = (float)grad_image->height;

    for (int y = 0; y < eb->height; y++) {
        for (int x = 0; x < eb->width; x++) {
            float sx = (float)x + 0.5f;
            float sy = (float)y + 0.5f;

            /* Inside-path test via inverse path matrix */
            float px, py;
            mat3_transform_point(mat_inv, sx, sy, &px, &py);
            int inside = point_in_polygon_evenodd(px, py, local_pts, vtx_count);
            if (!inside) continue;

            /* Evaluate g = gLin + sqrt(gRad) at this screen pixel.
             * px_screen is the screen-space pixel coordinate used by the
             * GPU shader (radial.vert outputs screen_pos_pixel), which is
             * exactly (x+0.5, y+0.5) here. */
            float psx = sx;
            float psy = sy;
            float gLin = psx*rgStepXLin + psy*rgStepYLin + rgConstantLin;
            float gRad = psx*psx*rgStepXXRad + psy*psy*rgStepYYRad
                       + psx*psy*rgStepXYRad + psx*rgStepXRad
                       + psy*rgStepYRad + rgConstantRad;
            float g = (gRad < 0.0f) ? gLin : gLin + sqrtf(gRad);

            /* Apply spread in the normalized [0,1] domain (1.0 == r).
             * FILL is treated as PAD to match ThorVG (vg_lite_tvg.cpp
             * fill_spread_conv maps FILL -> FillSpread::Pad). */
            float u;
            if (spread_mode == 1 || spread_mode == 0) {
                /* PAD or FILL */
                if (g < 0.0f) g = 0.0f;
                if (g > 1.0f) g = 1.0f;
                u = g;
            } else if (spread_mode == 2) {
                /* REPEAT */
                u = g - floorf(g);
            } else if (spread_mode == 3) {
                /* REFLECT */
                float m = g - 2.0f * floorf(g * 0.5f);
                u = (m > 1.0f) ? (2.0f - m) : m;
            } else {
                u = g;
                if (u < 0.0f) u = 0.0f;
                if (u > 1.0f) u = 1.0f;
            }

            /* Sample 1D LUT (height == 1, v = 0.5) */
            float tex_x = u * (lut_w - 1.0f);
            float tex_y = 0.5f * lut_h;
            int sr, sg, sb, sa;
            vulkan_linear_sample(grad_image, tex_x, tex_y, &sr, &sg, &sb, &sa);

            if (eb->format == VG_LITE_RGB565 || eb->format == VG_LITE_BGR565) {
                sa = 0xFF;
            }

            uint32_t dst_px = eb->pixels[y * eb->width + x];
            eb->pixels[y * eb->width + x] = blend_grad_pixel(
                sr, sg, sb, sa, dst_px, blend);
        }
    }
    vg_lite_buffer_read_ptr_release(grad_image);
}

void *gen_image(int type, vg_lite_buffer_format_t format, uint32_t width, uint32_t height)
{
    switch (type) {
    case 0: return gen_checker(format, width, height);
    case 1: return gen_gradient(format, width, height);
    case 2: return gen_solid(format, width, height);
    default: return NULL;
    }
}

int gen_buffer(int type, vg_lite_buffer_t *buf, vg_lite_buffer_format_t format, uint32_t width, uint32_t height)
{
    vg_lite_error_t error;
    uint32_t bpp = vg_lite_format_bpp(format);
    void *data;

    memset(buf, 0, sizeof(*buf));
    buf->width  = width;
    buf->height = height;
    buf->format = format;

    error = vg_lite_allocate(buf);
    if (error != VG_LITE_SUCCESS) return -1;

    data = gen_image(type, format, width, height);
    if (!data) { vg_lite_free(buf); return -1; }

    /* Copy generated pixel data into the GPU buffer.
     * Use vg_lite_buffer_write which handles both LINEAR and OPTIMAL.
     * The stride may include padding, so build a stride-aware buffer. */
    {
        uint32_t bpp = vg_lite_format_bpp(format);
        uint32_t row_bytes = width * bpp / 8;
        if (row_bytes == buf->stride) {
            /* Tight pack, no stride padding */
            vg_lite_buffer_write(buf, data);
        } else {
            /* Stride has padding, need to expand */
            uint8_t *expanded = (uint8_t *)malloc(buf->stride * height);
            if (!expanded) { free(data); vg_lite_free(buf); return -1; }
            for (uint32_t y = 0; y < height; y++) {
                memcpy(expanded + y * buf->stride, (uint8_t *)data + y * row_bytes, row_bytes);
            }
            vg_lite_buffer_write(buf, expanded);
            free(expanded);
        }
    }

    free(data);
    return 0;
}
