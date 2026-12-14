// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "plainfb: " fmt

#include <core/assert.h>
#include <core/init.h>
#include <core/print.h>
#include <core/utils.h>
#include <dev/drm/drm.h>
#include <mem/alloc.h>
#include <mem/page.h>
#include <mem/pmap.h>
#include <mem/vma.h>
#include <stdcountof.h>
#include <stdint.h>

struct plainfb_channel {
    uint8_t shift;
    uint8_t size;
};

struct plainfb {
    struct drm_device* dev;
    struct drm_simple_pipe pipe;
    uint8_t* addr;
    size_t len;
    size_t width;
    size_t height;
    size_t pitch;
    uint8_t bytes_per_pixel;
    struct plainfb_channel red;
    struct plainfb_channel green;
    struct plainfb_channel blue;
    mutex_t draw_lock;
    uint32_t* row;
};

static uint32_t unpack_channel(uint32_t pixel, const struct plainfb_channel* channel) {
    const uint32_t value = (pixel >> channel->shift) & ((1U << channel->size) - 1);
    return (value << (8 - channel->size)) & 0xff;
}

static uint32_t unpack_color(const struct plainfb* pfb, uint32_t pixel) {
    return (unpack_channel(pixel, &pfb->red) << 16) | (unpack_channel(pixel, &pfb->green) << 8) |
        unpack_channel(pixel, &pfb->blue);
}

static uint32_t pack_channel(const struct plainfb_channel* channel, uint32_t value) {
    if (channel->size <= 8)
        value >>= 8 - channel->size;
    else
        value = (value << (channel->size - 8)) | (value >> (16 - channel->size));
    return value << channel->shift;
}

static uint32_t pack_color(const struct plainfb* pfb, uint32_t rgb) {
    return pack_channel(&pfb->red, (rgb >> 16) & 0xff) | pack_channel(&pfb->green, (rgb >> 8) & 0xff) |
        pack_channel(&pfb->blue, rgb & 0xff);
}

static void write_pixel(uint8_t* dst, size_t bytes, uint32_t value) {
    for (size_t i = 0; i < bytes; i++)
        dst[i] = (value >> (i * 8)) & 0xff;
}

static uint32_t read_pixel(const uint8_t* src, size_t bytes) {
    uint32_t value = 0;
    for (size_t i = 0; i < bytes; i++)
        value |= (uint32_t)src[i] << (i * 8);
    return value;
}

static uint32_t blend_over(uint32_t src, uint32_t dst, uint32_t alpha) {
    const uint32_t inv = 255 - alpha;
    uint32_t out = 0xff00'0000;
    for (uint32_t shift = 0; shift <= 16; shift += 8) {
        const uint32_t s = (src >> shift) & 0xff;
        const uint32_t d = (dst >> shift) & 0xff;
        out |= (((s * alpha + d * inv) / 255) & 0xff) << shift;
    }

    return out;
}

static void blit_primary(struct plainfb* pfb, struct drm_framebuffer* framebuffer) {
    const size_t bpp_bytes = pfb->bytes_per_pixel;
    const size_t src_stride = framebuffer->pitch;
    const size_t dst_stride = pfb->pitch;
    const size_t copy_w = MIN(framebuffer->width, pfb->width);
    const size_t copy_h = MIN(framebuffer->height, pfb->height);

    for (size_t y = 0; y < copy_h; y++) {
        const size_t src_off = y * src_stride + framebuffer->offset;
        const size_t dst_off = y * dst_stride;
        // Stop before a row runs past one of the buffers.
        if (src_off + copy_w * 4 > framebuffer->bo->size || dst_off + copy_w * bpp_bytes > pfb->len)
            break;

        size_t read;
        // Read one row at a time because the buffer isn't mapped into the kernel.
        if (vmo_read(framebuffer->bo->vmo, src_off, pfb->row, copy_w * 4, &read) || read != copy_w * 4)
            break;

        uint8_t* dst = pfb->addr + dst_off;
        for (size_t x = 0; x < copy_w; x++)
            write_pixel(dst + x * bpp_bytes, bpp_bytes, pack_color(pfb, pfb->row[x]));
    }
}

static void blend_cursor(struct plainfb* pfb, struct drm_framebuffer* framebuffer, int32_t pos_x, int32_t pos_y) {
    // TODO: Blending only works on 32-bit framebuffers for now.
    if (pfb->bytes_per_pixel != 4)
        return;

    const size_t src_stride = framebuffer->pitch;
    const size_t dst_stride = pfb->pitch;
    const int32_t cur_w = framebuffer->width;
    const int32_t cur_h = framebuffer->height;
    const int32_t disp_w = pfb->width;
    const int32_t disp_h = pfb->height;

    uint32_t* line = mem_alloc(cur_w * sizeof(uint32_t), ALLOC_NOZERO);
    if (!line)
        return;

    for (int32_t row = 0; row < cur_h; row++) {
        const int32_t dy = pos_y + row;
        if (dy < 0 || dy >= disp_h)
            continue;

        const size_t src_off = (size_t)row * src_stride;
        if (src_off + cur_w * 4 > framebuffer->bo->size)
            continue;

        size_t read;
        if (vmo_read(framebuffer->bo->vmo, src_off, line, cur_w * 4, &read) || read != (size_t)cur_w * 4)
            continue;

        for (int32_t col = 0; col < cur_w; col++) {
            const int32_t dx = pos_x + col;
            if (dx < 0 || dx >= disp_w)
                continue;

            const size_t dst_off = (size_t)dy * dst_stride + (size_t)dx * 4;
            if (dst_off + 4 > pfb->len)
                continue;

            const uint32_t src = line[col];
            const uint32_t alpha = (src >> 24) & 0xff;
            if (alpha == 0)
                continue;

            uint8_t* dst = pfb->addr + dst_off;
            const uint32_t out =
                alpha == 255 ? src | 0xff00'0000 : blend_over(src, unpack_color(pfb, read_pixel(dst, 4)), alpha);
            write_pixel(dst, 4, pack_color(pfb, out));
        }
    }
    mem_free(line, cur_w * sizeof(uint32_t));
}

static void plainfb_commit(struct drm_device* dev) {
    struct plainfb* pfb = dev->priv;

    struct drm_plane_state primary;
    drm_plane_state_get(pfb->pipe.primary, &primary);
    struct drm_plane_state cursor;
    drm_plane_state_get(pfb->pipe.cursor, &cursor);

    // Lock this so only one commit can access the rows buffer.
    mutex_lock(&pfb->draw_lock);
    if (primary.fb)
        blit_primary(pfb, primary.fb);
    if (cursor.fb)
        blend_cursor(pfb, cursor.fb, cursor.crtc_x - cursor.hot_x, cursor.crtc_y - cursor.hot_y);
    mutex_unlock(&pfb->draw_lock);

    drm_plane_state_put(&primary);
    drm_plane_state_put(&cursor);
}

static const struct drm_driver plainfb_driver = {
    .name = "plainfb",
    .desc = "Plain Framebuffer",
    .date = "0",
    .major = 0,
    .minor = 1,
    .patchlevel = 0,
    .commit = plainfb_commit,
};

static void plainfb_init(struct boot_info* info) {
    const struct boot_framebuffer* fb = &info->fb;
    if (!fb->base) {
        log_warn("No framebuffer passed, not creating a plainfb card!\n");
        return;
    }

    const size_t pgsz = page_size();
    const phys_t start = ROUND_DOWN(fb->base, pgsz);
    const phys_t end = ROUND_UP(fb->base + fb->pitch * fb->height, pgsz);
    for (phys_t p = start; p < end; p += pgsz) {
        errno_t status =
            pmap_map(&kernel_vma.pmap, (uintptr_t)HHDM_PTR(p), p, PTE_READ | PTE_WRITE, CACHE_WRITE_COMBINE);
        assert(status == 0, "Unable to map the framebuffer (%i)", status);
    }

    struct plainfb* pfb = mem_alloc(sizeof(*pfb), 0);
    assert(pfb, "Unable to allocate plainfb");

    // Copy data over from the boot framebuffer.
    pfb->addr = HHDM_PTR(fb->base);
    pfb->len = fb->pitch * fb->height;
    pfb->width = fb->width;
    pfb->height = fb->height;
    pfb->pitch = fb->pitch;
    pfb->bytes_per_pixel = fb->bytes_per_pixel;
    pfb->red = (struct plainfb_channel){.shift = fb->red.shift, .size = fb->red.size};
    pfb->green = (struct plainfb_channel){.shift = fb->green.shift, .size = fb->green.size};
    pfb->blue = (struct plainfb_channel){.shift = fb->blue.shift, .size = fb->blue.size};
    pfb->row = mem_alloc(fb->width * sizeof(uint32_t), ALLOC_NOZERO);
    assert(pfb->row, "Unable to allocate plainfb");

    mutex_init(&pfb->draw_lock);

    errno_t status = drm_dev_alloc(&plainfb_driver, pfb, &pfb->dev);
    assert(status == 0, "Unable to create plainfb DRM card (%i)", status);
    struct drm_device* dev = pfb->dev;

    struct drm_mode_modeinfo modes[1 + countof(drm_dmt_modes)];
    size_t num_modes = 0;
    // We want the preferred mode first, then every standard mode of the same size.
    modes[num_modes++] = drm_mode_synthesize_preferred(fb->width, fb->height);
    for (size_t i = 0; i < countof(drm_dmt_modes); i++) {
        if (drm_dmt_modes[i].hdisplay == fb->width && drm_dmt_modes[i].vdisplay == fb->height)
            modes[num_modes++] = drm_dmt_modes[i];
    }

    const uint32_t formats[] = {DRM_FORMAT_XRGB8888};
    const uint32_t cursor_formats[] = {DRM_FORMAT_ARGB8888};
    const struct drm_simple_pipe_desc pipe = {
        .connector_type = DRM_CONNECTOR_VIRTUAL,
        .modes = modes,
        .num_modes = num_modes,
        .formats = formats,
        .num_formats = countof(formats),
        .cursor_formats = cursor_formats,
        .num_cursor_formats = countof(cursor_formats),
    };
    status = drm_simple_pipe_create(dev, &pipe, &pfb->pipe);
    assert(status == 0, "Unable to create plainfb DRM card (%i)", status);

    status = drm_dev_register(dev);
    assert(status == 0, "Unable to create plainfb DRM card (%i)", status);
}

INIT_TASK(plainfb_stage, "dev.video.drm.plainfb", plainfb_init);
INIT_DEPENDS(plainfb_stage, drm_stage);
INIT_EXTERN(fbcon_stage);
INIT_DEPENDS(plainfb_stage, fbcon_stage);
