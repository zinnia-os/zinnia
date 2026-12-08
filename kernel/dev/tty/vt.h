// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/errno.h>
#include <stddef.h>
#include <stdint.h>
#include <zinnia/console.h>

constexpr size_t VT_COUNT = 6;

enum vt_switch_mode : uint8_t;

enum vt_release : uint8_t;

enum vt_kd_mode : uint8_t;

enum vt_kb_mode : uint8_t;

enum vt_cell_attr : uint8_t {
    VT_CELL_UNDERLINE = 1 << 0,
};

struct vt_cell {
    uint32_t fg;
    uint32_t bg;
    uint8_t ch;
    enum vt_cell_attr attr;
};

struct vt_backend;

struct vt_backend_ops {
    void (*draw)(struct vt_backend* backend, size_t x, size_t y, const struct vt_cell* cells, size_t count);
    void (*fill)(struct vt_backend* backend, size_t x0, size_t x1, size_t y0, size_t y1, uint32_t bg);
    void (*move_rows)(struct vt_backend* backend, size_t dst, size_t src, size_t count);
    void (*cursor)(struct vt_backend* backend, size_t x, size_t y, const struct vt_cell* cell);
};

struct vt_backend {
    const char* name;
    const struct vt_backend_ops* ops;
    size_t cols;
    size_t rows;
};

errno_t vt_bind(struct vt_backend* backend);
void vt_unbind(struct vt_backend* backend);
void vt_suspend();
void vt_resume();
errno_t vt_activate(size_t index);
void vt_hotkey(size_t index);
void vt_input(const char* buf, size_t len);
