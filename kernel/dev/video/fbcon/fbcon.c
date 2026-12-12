// SPDX-License-Identifier: BSD-3-Clause

#include <core/assert.h>
#include <core/console.h>
#include <core/init.h>
#include <core/print.h>
#include <core/utils.h>
#include <dev/tty/vt.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/pmap.h>
#include <mem/vma.h>
#include <stdint.h>
#include <string.h>

static const uint8_t fbcon_font[] = {
#embed "fbcon_font.bin"
};

constexpr size_t FONT_WIDTH = 8;
constexpr size_t FONT_HEIGHT = 12;
constexpr size_t CURSOR_HEIGHT = 2;

static struct {
    struct boot_framebuffer fb;
    uint32_t* back;
    size_t offset_x, offset_y;
    struct vt_backend backend;
} fbcon;

static inline uint8_t* fb_ptr() {
    return HHDM_PTR(fbcon.fb.base);
}

static inline uint32_t* back_row(size_t y) {
    return fbcon.back + y * fbcon.fb.width;
}

static void flush_rect(size_t x, size_t y, size_t w, size_t h) {
    for (size_t j = 0; j < h; j++)
        memcpy((uint32_t*)(fb_ptr() + (y + j) * fbcon.fb.pitch) + x, back_row(y + j) + x, w * sizeof(uint32_t));
}

static uint32_t pack_channel(const struct boot_color* color, uint32_t value) {
    if (color->size <= 8)
        value >>= 8 - color->size;
    else
        value = (value << (color->size - 8)) | (value >> (16 - color->size));
    return value << color->shift;
}

static uint32_t pack_color(const struct boot_framebuffer* fb, uint32_t rgb) {
    return pack_channel(&fb->red, (rgb >> 16) & 0xff) | pack_channel(&fb->green, (rgb >> 8) & 0xff) |
        pack_channel(&fb->blue, rgb & 0xff);
}

static size_t pixel_x(size_t col) {
    return fbcon.offset_x + col * FONT_WIDTH;
}

static size_t pixel_y(size_t row) {
    return fbcon.offset_y + row * FONT_HEIGHT;
}

static void render_glyph(size_t col, size_t row, const struct vt_cell* cell, bool cursor) {
    const uint8_t* glyph = &fbcon_font[cell->ch * FONT_HEIGHT];
    const uint32_t fg = pack_color(&fbcon.fb, cell->fg);
    const uint32_t bg = pack_color(&fbcon.fb, cell->bg);
    const size_t x = pixel_x(col);
    const size_t y = pixel_y(row);

    for (size_t j = 0; j < FONT_HEIGHT; j++) {
        uint32_t* line = back_row(y + j) + x;
        const bool solid =
            (cursor && j >= FONT_HEIGHT - CURSOR_HEIGHT) || ((cell->attr & VT_CELL_UNDERLINE) && j == FONT_HEIGHT - 1);
        for (size_t i = 0; i < FONT_WIDTH; i++)
            line[i] = (solid || (glyph[j] & (0x80 >> i))) ? fg : bg;
    }
}

static void fbcon_draw(struct vt_backend* backend, size_t x, size_t y, const struct vt_cell* cells, size_t count) {
    for (size_t i = 0; i < count; i++)
        render_glyph(x + i, y, &cells[i], false);
    flush_rect(pixel_x(x), pixel_y(y), count * FONT_WIDTH, FONT_HEIGHT);
}

static void fill_pixels(size_t x, size_t y, size_t w, size_t h, uint32_t color) {
    for (size_t j = 0; j < h; j++) {
        uint32_t* row = back_row(y + j) + x;
        for (size_t i = 0; i < w; i++)
            row[i] = color;
    }
    flush_rect(x, y, w, h);
}

static void fbcon_fill(struct vt_backend* backend, size_t x0, size_t x1, size_t y0, size_t y1, uint32_t bg) {
    fill_pixels(pixel_x(x0), pixel_y(y0), (x1 - x0) * FONT_WIDTH, (y1 - y0) * FONT_HEIGHT, pack_color(&fbcon.fb, bg));
}

static void fbcon_move_rows(struct vt_backend* backend, size_t dst, size_t src, size_t count) {
    memmove(back_row(pixel_y(dst)), back_row(pixel_y(src)), count * FONT_HEIGHT * fbcon.fb.width * sizeof(uint32_t));
    flush_rect(0, pixel_y(dst), fbcon.fb.width, count * FONT_HEIGHT);
}

static void fbcon_cursor(struct vt_backend* backend, size_t x, size_t y, const struct vt_cell* cell) {
    render_glyph(x, y, cell, true);
    flush_rect(pixel_x(x), pixel_y(y), FONT_WIDTH, FONT_HEIGHT);
}

static const struct vt_backend_ops fbcon_ops = {
    .draw = fbcon_draw,
    .fill = fbcon_fill,
    .move_rows = fbcon_move_rows,
    .cursor = fbcon_cursor,
};

[[__init]]
void fbcon_init(struct boot_info* info) {
    const struct boot_framebuffer* fb = &info->fb;
    if (!fb->base)
        return;
    if (fb->bytes_per_pixel != 4 || fb->red.size > 16 || fb->green.size > 16 || fb->blue.size > 16)
        return;

    fbcon.fb = *fb;
    fbcon.offset_x = (fb->width % FONT_WIDTH) / 2;
    fbcon.offset_y = (fb->height % FONT_HEIGHT) / 2;
    fbcon.backend = (struct vt_backend){
        .name = "fbcon",
        .ops = &fbcon_ops,
        .cols = fb->width / FONT_WIDTH,
        .rows = fb->height / FONT_HEIGHT,
    };
    if (!fbcon.backend.cols || !fbcon.backend.rows)
        return;

    const size_t pgsz = page_size();
    const phys_t start = ROUND_DOWN(fb->base, pgsz);
    const phys_t end = ROUND_UP(fb->base + fb->pitch * fb->height, pgsz);

    for (phys_t p = start; p < end; p += pgsz) {
        errno_t status =
            pmap_map(&kernel_vma.pmap, (uintptr_t)HHDM_PTR(p), p, PTE_READ | PTE_WRITE, CACHE_WRITE_COMBINE);
        if (status)
            return;
    }

    fbcon.back = mem_alloc(fb->width * fb->height * sizeof(uint32_t), ALLOC_NOZERO);
    if (!fbcon.back)
        return;
    fill_pixels(0, 0, fb->width, fb->height, pack_color(&fbcon.fb, 0));

    errno_t status = vt_bind(&fbcon.backend);
    if (status) {
        log_err("fbcon: Unable to bind to the VT (%i)\n", status);
        mem_free(fbcon.back, fb->width * fb->height * sizeof(uint32_t));
        return;
    }
}
INIT_TASK(fbcon_stage, "dev.video.fbcon", fbcon_init);
INIT_DEPENDS(fbcon_stage, mem_stage);
