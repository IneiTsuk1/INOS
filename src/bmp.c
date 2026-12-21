#include "bmp.h"
#include "heap.h"
#include "vfs.h"

/* A .bmp file starts with a 14-byte file header, then an "info header"
   that says how big the picture is and how its pixels are stored. All
   numbers are little-endian, so we can read them straight from memory.
   The structures are packed: no padding between fields, as in the file. */
struct file_header {
    char magic[2];                  /* "BM" */
    uint32_t file_size;
    uint32_t reserved;
    uint32_t pixels_at;             /* where the pixel rows start */
} __attribute__((packed));

struct info_header {
    uint32_t size;                  /* 40, or more for newer versions */
    int32_t width;
    int32_t height;                 /* negative: the top row comes first */
    uint16_t planes;                /* always 1 */
    uint16_t bits;                  /* bits per pixel */
    uint32_t compression;           /* 0: plain; 3: bit fields (masks) */
    uint32_t image_size, x_resolution, y_resolution, colours, important;
    /* From here on only in newer headers, 52 bytes or more (the alpha
       mask from 56), but see bmp_load for the masks: */
    uint32_t red_mask, green_mask, blue_mask, alpha_mask;
} __attribute__((packed));

#define PLAIN      0
#define BIT_FIELDS 3
#define MAX_SIDE   4096             /* refuse anything bigger: 64 MiB of pixels */

const char *bmp_load(const uint8_t *file, size_t size, struct canvas *out) {
    const struct file_header *f = (const struct file_header *)file;
    const struct info_header *h = (const struct info_header *)(file + sizeof(*f));

    /* A file from the disk can say anything: check every number first. */
    if (size < sizeof(*f) + 40 || f->magic[0] != 'B' || f->magic[1] != 'M') return "not a BMP file";
    if (h->size < 40 || h->size > size - sizeof(*f)) return "damaged header";
    if (h->planes != 1) return "damaged header";
    if (h->bits != 24 && h->bits != 32) return "only 24- and 32-bit pictures are supported";
    bool has_alpha = false;
    if (h->compression == BIT_FIELDS && h->bits == 32) {
        /* We only read the usual layout: bytes B, G, R and maybe A. */
        /* The three masks follow the 40 bytes everyone has: inside a
           newer, longer header, or (with a 40-byte header) just after it.
           Either way they are where red_mask..blue_mask say. */
        if (size < sizeof(*f) + 52) return "no colour masks";
        if (h->red_mask != 0x00FF0000 || h->green_mask != 0x0000FF00 || h->blue_mask != 0x000000FF)
            return "unusual colour masks";
        has_alpha = h->size >= 56 && h->alpha_mask == 0xFF000000;
    } else if (h->compression != PLAIN) {
        return "compressed pictures are not supported";
    }
    bool top_down = h->height < 0;
    int64_t width = h->width, height = top_down ? -(int64_t)h->height : h->height;
    if (width <= 0 || height <= 0 || width > MAX_SIDE || height > MAX_SIDE) return "bad size";

    /* Each row is padded to a multiple of 4 bytes. */
    uint64_t bytes_per_pixel = h->bits / 8;
    uint64_t row_bytes = (width * bytes_per_pixel + 3) & ~3ull;
    if (f->pixels_at > size || size - f->pixels_at < row_bytes * height) return "file too short";

    uint32_t *pixels = kmalloc(width * height * 4);
    if (pixels == NULL) return "not enough memory";
    for (int64_t y = 0; y < height; y++) {
        /* Rows are stored bottom row first, unless the height was negative. */
        const uint8_t *row = file + f->pixels_at + row_bytes * (top_down ? y : height - 1 - y);
        uint32_t *to = pixels + y * width;
        for (int64_t x = 0; x < width; x++) {
            const uint8_t *p = row + x * bytes_per_pixel;
            uint32_t alpha = has_alpha ? p[3] : 255;
            to[x] = alpha << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
        }
    }
    out->pixels = pixels;
    out->width = (int)width;
    out->height = (int)height;
    out->pitch = (int)width;
    return NULL;
}

const char *bmp_load_file(const char *path, struct canvas *out) {
    struct vfs_node node;
    if (!vfs_find(path, &node) || node.is_directory) return "no such file";
    uint8_t *file = vfs_read_file(&node);
    if (file == NULL) return "cannot read it";
    const char *problem = bmp_load(file, node.size, out);
    kfree(file);
    return problem;
}
