// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "vt: " fmt

#include <core/atomic.h>
#include <core/console.h>
#include <core/init.h>
#include <core/print.h>
#include <core/utils.h>
#include <dev/tty/tty.h>
#include <dev/tty/vt.h>
#include <fs/poll.h>
#include <mem/alloc.h>
#include <mem/usercopy.h>
#include <proc/process.h>
#include <proc/signal.h>
#include <sync/mutex.h>
#include <sync/spin.h>
#include <string.h>
#include <zinnia/ioctls.h>

constexpr size_t TAB_WIDTH = 8;
constexpr size_t CSI_MAX_PARAMS = 16;
constexpr uint32_t CSI_MAX_VALUE = 9999;
constexpr mode_t VT_TTY_MODE = 0620;

constexpr uint32_t DEFAULT_FG = 0xaaaaaa;
constexpr uint32_t DEFAULT_FG_BRIGHT = 0xffffff;
constexpr uint32_t DEFAULT_BG = 0x000000;

static const uint32_t palette16[16] = {
    0x000000,
    0xaa0000,
    0x00aa00,
    0xaa5500,
    0x0000aa,
    0xaa00aa,
    0x00aaaa,
    0xaaaaaa,
    0x555555,
    0xff5555,
    0x55ff55,
    0xffff55,
    0x5555ff,
    0xff55ff,
    0x55ffff,
    0xffffff,
};

enum esc_state : uint8_t {
    ESC_GROUND,
    ESC_ESCAPE,
    ESC_CSI,
    ESC_CSI_IGNORE,
    ESC_OSC,
    ESC_OSC_ESCAPE,
    ESC_CHARSET,
};

enum ascii_ctrl : uint8_t {
    ASCII_BEL = 0x07,
    ASCII_ESC = 0x1b,
    ASCII_DEL = 0x7f,
};

enum esc_final : uint8_t {
    ESC_CSI_ENTRY = '[',
    ESC_OSC_ENTRY = ']',
    ESC_SCS_G0 = '(',
    ESC_SCS_G1 = ')',
    ESC_DECSC = '7',
    ESC_DECRC = '8',
    ESC_IND = 'D',
    ESC_NEL = 'E',
    ESC_RI = 'M',
    ESC_RIS = 'c',
};

enum csi_final : uint8_t {
    CSI_CUU = 'A',
    CSI_CUD = 'B',
    CSI_CUF = 'C',
    CSI_CUB = 'D',
    CSI_CNL = 'E',
    CSI_CPL = 'F',
    CSI_CHA = 'G',
    CSI_CUP = 'H',
    CSI_ED = 'J',
    CSI_EL = 'K',
    CSI_IL = 'L',
    CSI_DL = 'M',
    CSI_DCH = 'P',
    CSI_SU = 'S',
    CSI_SD = 'T',
    CSI_ECH = 'X',
    CSI_ICH = '@',
    CSI_HPA = '`',
    CSI_HPR = 'a',
    CSI_VPA = 'd',
    CSI_VPR = 'e',
    CSI_HVP = 'f',
    CSI_SM = 'h',
    CSI_RM = 'l',
    CSI_SGR = 'm',
    CSI_DECSTBM = 'r',
    CSI_SCOSC = 's',
    CSI_SCORC = 'u',
};

enum sgr_code : uint32_t {
    SGR_RESET = 0,
    SGR_BOLD = 1,
    SGR_UNDERLINE = 4,
    SGR_REVERSE = 7,
    SGR_DOUBLE_UNDERLINE = 21,
    SGR_NORMAL_INTENSITY = 22,
    SGR_NO_UNDERLINE = 24,
    SGR_NO_REVERSE = 27,
    SGR_FG = 30,
    SGR_FG_EXTENDED = 38,
    SGR_FG_DEFAULT = 39,
    SGR_BG = 40,
    SGR_BG_EXTENDED = 48,
    SGR_BG_DEFAULT = 49,
    SGR_FG_BRIGHT = 90,
    SGR_BG_BRIGHT = 100,
};

enum sgr_color_mode : uint32_t {
    SGR_COLOR_RGB = 2,
    SGR_COLOR_INDEXED = 5,
};

enum dec_mode : uint32_t {
    DEC_ORIGIN = 6,
    DEC_AUTOWRAP = 7,
    DEC_CURSOR_VISIBLE = 25,
};

enum erase_mode : uint32_t {
    ERASE_TO_END = 0,
    ERASE_TO_START = 1,
    ERASE_ALL = 2,
    ERASE_SCROLLBACK = 3,
};

constexpr uint32_t ANSI_COLORS = 8;

static bool is_c0(uint8_t ch) {
    return ch < 0x20;
}

static bool is_intermediate(uint8_t ch) {
    return ch >= 0x20 && ch <= 0x2f;
}

static bool is_final(uint8_t ch) {
    return ch >= 0x40 && ch <= 0x7e;
}

enum color_kind : uint8_t {
    COLOR_DEFAULT,
    COLOR_INDEXED,
    COLOR_RGB,
};

struct color {
    enum color_kind kind;
    uint32_t value;
};

struct pen {
    struct color fg;
    struct color bg;
    bool bold;
    bool underline;
    bool reverse;
};

struct saved_state {
    size_t cx, cy;
    struct pen pen;
    bool origin;
};

struct vt_term {
    struct tty tty;
    size_t index;
    struct vt_cell* cells;

    size_t cx, cy;
    bool wrap_pending;
    size_t top, bottom;
    bool autowrap;
    bool origin;
    bool cursor_visible;

    struct pen pen;
    struct vt_cell blank;
    struct saved_state saved;

    enum esc_state esc;
    bool csi_private;
    size_t num_params;
    uint32_t params[CSI_MAX_PARAMS];

    enum vt_kd_mode kd_mode;
    enum vt_kb_mode kb_mode;
    struct vt_mode mode;
    pid_t owner;
    size_t opens;
};

static struct {
    struct spinlock lock;
    struct vt_backend* backend;
    struct vt_backend* prev;
    size_t cols, rows;
    bool cursor_drawn;
    size_t cursor_x, cursor_y;

    struct vt_term terms[VT_COUNT];
    struct vt_term* fg;
    _Atomic(bool) ready;
    bool nodes_ready;
    bool nodes_published;

    mutex_t switch_lock;
    struct vt_term* pending;
    struct poll_event active_event;
    struct chardev current_dev;
} vt;

static inline struct vt_cell* cell_at(struct vt_term* t, size_t x, size_t y) {
    return &t->cells[y * vt.cols + x];
}

static bool visible(struct vt_term* t) {
    return vt.backend && t == vt.fg && t->kd_mode == KD_TEXT;
}

static void draw_cells(struct vt_term* t, size_t x, size_t y, size_t count) {
    if (visible(t) && count)
        vt.backend->ops->draw(vt.backend, x, y, cell_at(t, x, y), count);
}

static uint32_t palette256(uint32_t index) {
    if (index < 16)
        return palette16[index];
    if (index < 232) {
        static const uint8_t levels[6] = {0x00, 0x5f, 0x87, 0xaf, 0xd7, 0xff};
        index -= 16;
        return (levels[index / 36] << 16) | (levels[(index / 6) % 6] << 8) | levels[index % 6];
    }
    const uint32_t gray = 8 + (index - 232) * 10;
    return (gray << 16) | (gray << 8) | gray;
}

static uint32_t resolve_fg(const struct pen* pen) {
    switch (pen->fg.kind) {
    case COLOR_INDEXED:
        return palette256(pen->bold && pen->fg.value < 8 ? pen->fg.value + 8 : pen->fg.value);
    case COLOR_RGB:
        return pen->fg.value;
    default:
        return pen->bold ? DEFAULT_FG_BRIGHT : DEFAULT_FG;
    }
}

static uint32_t resolve_bg(const struct pen* pen) {
    switch (pen->bg.kind) {
    case COLOR_INDEXED:
        return palette256(pen->bg.value);
    case COLOR_RGB:
        return pen->bg.value;
    default:
        return DEFAULT_BG;
    }
}

static void update_blank(struct vt_term* t) {
    uint32_t fg = resolve_fg(&t->pen);
    uint32_t bg = resolve_bg(&t->pen);
    if (t->pen.reverse) {
        const uint32_t tmp = fg;
        fg = bg;
        bg = tmp;
    }
    t->blank = (struct vt_cell){.fg = fg, .bg = bg, .ch = ' '};
}

static struct vt_cell pen_cell(struct vt_term* t, uint8_t ch) {
    struct vt_cell cell = t->blank;
    cell.ch = ch;
    if (t->pen.underline)
        cell.attr |= VT_CELL_UNDERLINE;
    return cell;
}

static void erase(struct vt_term* t, size_t x0, size_t x1, size_t y0, size_t y1) {
    if (x0 >= x1 || y0 >= y1)
        return;
    for (size_t y = y0; y < y1; y++) {
        for (size_t x = x0; x < x1; x++)
            *cell_at(t, x, y) = t->blank;
    }
    if (visible(t))
        vt.backend->ops->fill(vt.backend, x0, x1, y0, y1, t->blank.bg);
}

static void move_rows(struct vt_term* t, size_t dst, size_t src, size_t count) {
    if (!count || dst == src)
        return;
    memmove(cell_at(t, 0, dst), cell_at(t, 0, src), count * vt.cols * sizeof(struct vt_cell));
    if (visible(t))
        vt.backend->ops->move_rows(vt.backend, dst, src, count);
}

static void scroll_up(struct vt_term* t, size_t top, size_t bottom, size_t n) {
    const size_t height = bottom - top + 1;
    n = MIN(n, height);
    move_rows(t, top, top + n, height - n);
    erase(t, 0, vt.cols, bottom + 1 - n, bottom + 1);
}

static void scroll_down(struct vt_term* t, size_t top, size_t bottom, size_t n) {
    const size_t height = bottom - top + 1;
    n = MIN(n, height);
    move_rows(t, top + n, top, height - n);
    erase(t, 0, vt.cols, top, top + n);
}

static void shift_cells(struct vt_term* t, size_t row, size_t dst, size_t src, size_t count) {
    memmove(cell_at(t, dst, row), cell_at(t, src, row), count * sizeof(struct vt_cell));
    const size_t first = MIN(dst, src);
    draw_cells(t, first, row, vt.cols - first);
}

static void set_cursor(struct vt_term* t, size_t x, size_t y) {
    t->cx = MIN(x, vt.cols - 1);
    t->cy = MIN(y, vt.rows - 1);
    t->wrap_pending = false;
}

static void line_feed(struct vt_term* t) {
    if (t->cy == t->bottom)
        scroll_up(t, t->top, t->bottom, 1);
    else if (t->cy + 1 < vt.rows)
        t->cy++;
    t->wrap_pending = false;
}

static void reverse_line_feed(struct vt_term* t) {
    if (t->cy == t->top)
        scroll_down(t, t->top, t->bottom, 1);
    else if (t->cy > 0)
        t->cy--;
    t->wrap_pending = false;
}

static void reset_pen(struct vt_term* t) {
    t->pen = (struct pen){};
    update_blank(t);
}

static void save_state(struct vt_term* t) {
    t->saved = (struct saved_state){.cx = t->cx, .cy = t->cy, .pen = t->pen, .origin = t->origin};
}

static void restore_state(struct vt_term* t) {
    t->pen = t->saved.pen;
    t->origin = t->saved.origin;
    update_blank(t);
    set_cursor(t, t->saved.cx, t->saved.cy);
}

static void reset(struct vt_term* t) {
    t->top = 0;
    t->bottom = vt.rows - 1;
    t->autowrap = true;
    t->origin = false;
    t->cursor_visible = true;
    t->esc = ESC_GROUND;
    reset_pen(t);
    erase(t, 0, vt.cols, 0, vt.rows);
    set_cursor(t, 0, 0);
    save_state(t);
}

static void put_glyph(struct vt_term* t, uint8_t ch) {
    if (t->wrap_pending) {
        t->cx = 0;
        line_feed(t);
    }
    *cell_at(t, t->cx, t->cy) = pen_cell(t, ch);
    draw_cells(t, t->cx, t->cy, 1);
    if (t->cx + 1 < vt.cols)
        t->cx++;
    else
        t->wrap_pending = t->autowrap;
}

static void execute(struct vt_term* t, uint8_t ch) {
    switch (ch) {
    case '\n':
    case '\v':
    case '\f':
        line_feed(t);
        break;
    case '\r':
        t->cx = 0;
        t->wrap_pending = false;
        break;
    case '\b':
        if (t->cx > 0)
            t->cx--;
        t->wrap_pending = false;
        break;
    case '\t':
        t->cx = MIN((t->cx / TAB_WIDTH + 1) * TAB_WIDTH, vt.cols - 1);
        t->wrap_pending = false;
        break;
    default:
        break;
    }
}

static uint32_t param(struct vt_term* t, size_t i, uint32_t fallback) {
    return i < t->num_params && t->params[i] ? t->params[i] : fallback;
}

static uint32_t param_raw(struct vt_term* t, size_t i) {
    return i < t->num_params ? t->params[i] : 0;
}

static size_t parse_extended_color(struct vt_term* t, size_t i, struct color* out) {
    switch (param_raw(t, i + 1)) {
    case SGR_COLOR_INDEXED:
        if (i + 2 < t->num_params)
            *out = (struct color){.kind = COLOR_INDEXED, .value = MIN(param_raw(t, i + 2), UINT8_MAX)};
        return 2;
    case SGR_COLOR_RGB:
        if (i + 4 < t->num_params) {
            const uint32_t r = MIN(param_raw(t, i + 2), UINT8_MAX);
            const uint32_t g = MIN(param_raw(t, i + 3), UINT8_MAX);
            const uint32_t b = MIN(param_raw(t, i + 4), UINT8_MAX);
            *out = (struct color){.kind = COLOR_RGB, .value = (r << 16) | (g << 8) | b};
        }
        return 4;
    default:
        return 0;
    }
}

static void sgr(struct vt_term* t) {
    if (t->num_params == 0) {
        reset_pen(t);
        return;
    }

    struct pen* pen = &t->pen;
    for (size_t i = 0; i < t->num_params; i++) {
        const uint32_t p = t->params[i];
        switch (p) {
        case SGR_RESET:
            *pen = (struct pen){};
            break;
        case SGR_BOLD:
            pen->bold = true;
            break;
        case SGR_UNDERLINE:
            pen->underline = true;
            break;
        case SGR_REVERSE:
            pen->reverse = true;
            break;
        case SGR_DOUBLE_UNDERLINE:
        case SGR_NORMAL_INTENSITY:
            pen->bold = false;
            break;
        case SGR_NO_UNDERLINE:
            pen->underline = false;
            break;
        case SGR_NO_REVERSE:
            pen->reverse = false;
            break;
        case SGR_FG_EXTENDED:
            i += parse_extended_color(t, i, &pen->fg);
            break;
        case SGR_FG_DEFAULT:
            pen->fg = (struct color){};
            break;
        case SGR_BG_EXTENDED:
            i += parse_extended_color(t, i, &pen->bg);
            break;
        case SGR_BG_DEFAULT:
            pen->bg = (struct color){};
            break;
        default:
            if (p >= SGR_FG && p < SGR_FG + ANSI_COLORS)
                pen->fg = (struct color){.kind = COLOR_INDEXED, .value = p - SGR_FG};
            else if (p >= SGR_BG && p < SGR_BG + ANSI_COLORS)
                pen->bg = (struct color){.kind = COLOR_INDEXED, .value = p - SGR_BG};
            else if (p >= SGR_FG_BRIGHT && p < SGR_FG_BRIGHT + ANSI_COLORS)
                pen->fg = (struct color){.kind = COLOR_INDEXED, .value = p - SGR_FG_BRIGHT + ANSI_COLORS};
            else if (p >= SGR_BG_BRIGHT && p < SGR_BG_BRIGHT + ANSI_COLORS)
                pen->bg = (struct color){.kind = COLOR_INDEXED, .value = p - SGR_BG_BRIGHT + ANSI_COLORS};
            break;
        }
    }
    update_blank(t);
}

static void set_mode(struct vt_term* t, bool enable) {
    if (!t->csi_private)
        return;
    for (size_t i = 0; i < t->num_params; i++) {
        switch (t->params[i]) {
        case DEC_ORIGIN:
            t->origin = enable;
            set_cursor(t, 0, t->origin ? t->top : 0);
            break;
        case DEC_AUTOWRAP:
            t->autowrap = enable;
            if (!enable)
                t->wrap_pending = false;
            break;
        case DEC_CURSOR_VISIBLE:
            t->cursor_visible = enable;
            break;
        default:
            break;
        }
    }
}

static void set_margins(struct vt_term* t) {
    const size_t top = param(t, 0, 1) - 1;
    const size_t bottom = MIN(param(t, 1, vt.rows), vt.rows) - 1;
    if (top >= bottom)
        return;
    t->top = top;
    t->bottom = bottom;
    set_cursor(t, 0, t->origin ? t->top : 0);
}

static void cursor_position(struct vt_term* t, size_t col, size_t row) {
    if (t->origin)
        set_cursor(t, col, MIN(t->top + row, t->bottom));
    else
        set_cursor(t, col, row);
}

static bool in_region(struct vt_term* t) {
    return t->cy >= t->top && t->cy <= t->bottom;
}

static void erase_display(struct vt_term* t, enum erase_mode mode) {
    switch (mode) {
    case ERASE_TO_END:
        erase(t, t->cx, vt.cols, t->cy, t->cy + 1);
        erase(t, 0, vt.cols, t->cy + 1, vt.rows);
        break;
    case ERASE_TO_START:
        erase(t, 0, vt.cols, 0, t->cy);
        erase(t, 0, t->cx + 1, t->cy, t->cy + 1);
        break;
    case ERASE_ALL:
    case ERASE_SCROLLBACK:
        erase(t, 0, vt.cols, 0, vt.rows);
        break;
    default:
        break;
    }
}

static void erase_line(struct vt_term* t, enum erase_mode mode) {
    switch (mode) {
    case ERASE_TO_END:
        erase(t, t->cx, vt.cols, t->cy, t->cy + 1);
        break;
    case ERASE_TO_START:
        erase(t, 0, t->cx + 1, t->cy, t->cy + 1);
        break;
    case ERASE_ALL:
        erase(t, 0, vt.cols, t->cy, t->cy + 1);
        break;
    default:
        break;
    }
}

static void csi_dispatch(struct vt_term* t, enum csi_final final) {
    const size_t n = param(t, 0, 1);
    const size_t up_limit = t->cy >= t->top ? t->top : 0;
    const size_t down_limit = t->cy <= t->bottom ? t->bottom : vt.rows - 1;

    switch (final) {
    case CSI_CUU:
        set_cursor(t, t->cx, MAX(up_limit, t->cy >= n ? t->cy - n : 0));
        break;
    case CSI_CUD:
    case CSI_VPR:
        set_cursor(t, t->cx, MIN(down_limit, t->cy + n));
        break;
    case CSI_CUF:
    case CSI_HPR:
        set_cursor(t, t->cx + n, t->cy);
        break;
    case CSI_CUB:
        set_cursor(t, t->cx >= n ? t->cx - n : 0, t->cy);
        break;
    case CSI_CNL:
        set_cursor(t, 0, MIN(down_limit, t->cy + n));
        break;
    case CSI_CPL:
        set_cursor(t, 0, MAX(up_limit, t->cy >= n ? t->cy - n : 0));
        break;
    case CSI_CHA:
    case CSI_HPA:
        set_cursor(t, n - 1, t->cy);
        break;
    case CSI_VPA:
        cursor_position(t, t->cx, n - 1);
        break;
    case CSI_CUP:
    case CSI_HVP:
        cursor_position(t, param(t, 1, 1) - 1, n - 1);
        break;
    case CSI_ED:
        erase_display(t, param_raw(t, 0));
        break;
    case CSI_EL:
        erase_line(t, param_raw(t, 0));
        break;
    case CSI_IL:
        if (in_region(t))
            scroll_down(t, t->cy, t->bottom, n);
        t->cx = 0;
        t->wrap_pending = false;
        break;
    case CSI_DL:
        if (in_region(t))
            scroll_up(t, t->cy, t->bottom, n);
        t->cx = 0;
        t->wrap_pending = false;
        break;
    case CSI_ICH: {
        const size_t count = MIN(n, vt.cols - t->cx);
        shift_cells(t, t->cy, t->cx + count, t->cx, vt.cols - t->cx - count);
        erase(t, t->cx, t->cx + count, t->cy, t->cy + 1);
        t->wrap_pending = false;
        break;
    }
    case CSI_DCH: {
        const size_t count = MIN(n, vt.cols - t->cx);
        shift_cells(t, t->cy, t->cx, t->cx + count, vt.cols - t->cx - count);
        erase(t, vt.cols - count, vt.cols, t->cy, t->cy + 1);
        t->wrap_pending = false;
        break;
    }
    case CSI_ECH:
        erase(t, t->cx, MIN(t->cx + n, vt.cols), t->cy, t->cy + 1);
        t->wrap_pending = false;
        break;
    case CSI_SU:
        scroll_up(t, t->top, t->bottom, n);
        break;
    case CSI_SD:
        scroll_down(t, t->top, t->bottom, n);
        break;
    case CSI_DECSTBM:
        set_margins(t);
        break;
    case CSI_SCOSC:
        save_state(t);
        break;
    case CSI_SCORC:
        restore_state(t);
        break;
    case CSI_SGR:
        sgr(t);
        break;
    case CSI_SM:
        set_mode(t, true);
        break;
    case CSI_RM:
        set_mode(t, false);
        break;
    default:
        break;
    }
}

static void esc_dispatch(struct vt_term* t, uint8_t ch) {
    t->esc = ESC_GROUND;
    switch (ch) {
    case ESC_CSI_ENTRY:
        t->esc = ESC_CSI;
        t->csi_private = false;
        t->num_params = 0;
        break;
    case ESC_OSC_ENTRY:
        t->esc = ESC_OSC;
        break;
    case ESC_SCS_G0:
    case ESC_SCS_G1:
        t->esc = ESC_CHARSET;
        break;
    case ESC_DECSC:
        save_state(t);
        break;
    case ESC_DECRC:
        restore_state(t);
        break;
    case ESC_IND:
        line_feed(t);
        break;
    case ESC_NEL:
        t->cx = 0;
        line_feed(t);
        break;
    case ESC_RI:
        reverse_line_feed(t);
        break;
    case ESC_RIS:
        reset(t);
        break;
    case ASCII_ESC:
        t->esc = ESC_ESCAPE;
        break;
    default:
        break;
    }
}

static void csi_advance(struct vt_term* t, uint8_t ch) {
    if (ch >= '0' && ch <= '9') {
        if (t->num_params == 0)
            t->params[t->num_params++] = 0;
        uint32_t* p = &t->params[t->num_params - 1];
        *p = MIN(*p * 10 + (ch - '0'), CSI_MAX_VALUE);
    } else if (ch == ';' || ch == ':') {
        if (t->num_params == 0)
            t->params[t->num_params++] = 0;
        if (t->num_params == CSI_MAX_PARAMS)
            t->esc = ESC_CSI_IGNORE;
        else
            t->params[t->num_params++] = 0;
    } else if (ch == '?' && t->num_params == 0) {
        t->csi_private = true;
    } else if (is_final(ch)) {
        t->esc = ESC_GROUND;
        csi_dispatch(t, ch);
    } else if (is_intermediate(ch)) {
        t->esc = ESC_CSI_IGNORE;
    } else if (ch == ASCII_ESC) {
        t->esc = ESC_ESCAPE;
    } else if (is_c0(ch)) {
        execute(t, ch);
    } else {
        t->esc = ESC_CSI_IGNORE;
    }
}

static void put_char(struct vt_term* t, uint8_t ch) {
    switch (t->esc) {
    case ESC_GROUND:
        break;
    case ESC_ESCAPE:
        esc_dispatch(t, ch);
        return;
    case ESC_CSI:
        csi_advance(t, ch);
        return;
    case ESC_CSI_IGNORE:
        if (is_final(ch))
            t->esc = ESC_GROUND;
        else if (ch == ASCII_ESC)
            t->esc = ESC_ESCAPE;
        return;
    case ESC_OSC:
        if (ch == ASCII_BEL)
            t->esc = ESC_GROUND;
        else if (ch == ASCII_ESC)
            t->esc = ESC_OSC_ESCAPE;
        return;
    case ESC_OSC_ESCAPE:
        t->esc = ch == '\\' ? ESC_GROUND : ESC_OSC;
        return;
    case ESC_CHARSET:
        t->esc = ESC_GROUND;
        return;
    }

    if (ch == ASCII_ESC)
        t->esc = ESC_ESCAPE;
    else if (is_c0(ch) || ch == ASCII_DEL)
        execute(t, ch);
    else
        put_glyph(t, ch);
}

static void hide_cursor(struct vt_term* t) {
    if (t != vt.fg)
        return;
    if (vt.cursor_drawn)
        draw_cells(t, vt.cursor_x, vt.cursor_y, 1);
    vt.cursor_drawn = false;
}

static void show_cursor(struct vt_term* t) {
    if (!t->cursor_visible || !visible(t))
        return;
    vt.cursor_x = t->cx;
    vt.cursor_y = t->cy;
    vt.cursor_drawn = true;
    vt.backend->ops->cursor(vt.backend, t->cx, t->cy, cell_at(t, t->cx, t->cy));
}

static void redraw(struct vt_term* t) {
    for (size_t y = 0; y < vt.rows; y++)
        draw_cells(t, 0, y, vt.cols);
    show_cursor(t);
}

static struct vt_term* term_of(struct tty* tty) {
    return containerof(tty, struct vt_term, tty);
}

static struct vt_term* term_at(uintptr_t index) {
    return index >= 1 && index <= VT_COUNT ? &vt.terms[index - 1] : nullptr;
}

static void write_term(struct vt_term* t, const char* buf, size_t count) {
    spin_lock(&vt.lock);
    if (t->cells) {
        hide_cursor(t);
        for (size_t i = 0; i < count; i++)
            put_char(t, (uint8_t)buf[i]);
        show_cursor(t);
    }
    spin_unlock(&vt.lock);
}

static void vt_console_write(struct console* con, const char* buf, size_t count) {
    write_term(&vt.terms[0], buf, count);
}

static struct tty* vt_console_get_tty(struct console* con) {
    return &vt.terms[0].tty;
}

static struct console vt_console = {
    .name = "tty0",
    .priority = CONSOLE_PRIO_DISPLAY,
    .write = vt_console_write,
    .get_tty = vt_console_get_tty,
};

static bool notify_owner(struct vt_term* t, signal_t sig) {
    struct process* proc = process_lookup(t->owner);
    if (!proc)
        return false;

    const struct sig_info info = signal_info_kernel();
    const bool alive = signal_send(proc, 0, &info);
    if (alive)
        signal_send(proc, sig, &info);
    process_unref(proc);
    return alive;
}

static void set_kd_mode(struct vt_term* t, enum vt_kd_mode mode) {
    spin_lock(&vt.lock);
    if (t->kd_mode != mode) {
        if (t == vt.fg)
            vt.cursor_drawn = false;
        t->kd_mode = mode;
        if (t->cells && visible(t))
            redraw(t);
    }
    spin_unlock(&vt.lock);
}

static void switch_to_locked(struct vt_term* to);

static void reset_term_locked(struct vt_term* t) {
    t->mode = (struct vt_mode){.mode = VT_AUTO};
    t->owner = 0;
    spin_lock(&vt.lock);
    t->kb_mode = K_XLATE;
    spin_unlock(&vt.lock);
    set_kd_mode(t, KD_TEXT);

    if (t == vt.fg && vt.pending)
        switch_to_locked(vt.pending);
}

static void switch_to_locked(struct vt_term* to) {
    vt.pending = nullptr;

    spin_lock(&vt.lock);
    vt.fg = to;
    vt.cursor_drawn = false;
    if (to->cells && visible(to))
        redraw(to);
    spin_unlock(&vt.lock);

    poll_event_notify(&vt.active_event);

    if (to->mode.mode == VT_PROCESS && !notify_owner(to, to->mode.acqsig))
        reset_term_locked(to);
}

static void request_switch_locked(struct vt_term* to) {
    struct vt_term* from = vt.fg;
    if (to == from)
        return;

    if (from->mode.mode != VT_PROCESS) {
        switch_to_locked(to);
        return;
    }

    const bool signaled = vt.pending != nullptr;
    vt.pending = to;
    if (!signaled && !notify_owner(from, from->mode.relsig))
        reset_term_locked(from);
}

errno_t vt_activate(size_t index) {
    if (!atomic_load(&vt.ready, ATOMIC_ACQUIRE))
        return ENXIO;
    struct vt_term* to = term_at(index);
    if (!to)
        return EINVAL;

    mutex_lock(&vt.switch_lock);
    request_switch_locked(to);
    mutex_unlock(&vt.switch_lock);
    return 0;
}

static struct vt_term* xlate_foreground() {
    if (!atomic_load(&vt.ready, ATOMIC_ACQUIRE))
        return nullptr;

    spin_lock(&vt.lock);
    // Programs in raw keyboard mode read the keyboard themselves and don't want our hotkeys.
    struct vt_term* t = vt.fg->kb_mode == K_XLATE ? vt.fg : nullptr;
    spin_unlock(&vt.lock);
    return t;
}

void vt_hotkey(size_t index) {
    if (xlate_foreground())
        vt_activate(index);
}

void vt_input(const char* buf, size_t len) {
    struct vt_term* t = xlate_foreground();
    if (t)
        tty_input(&t->tty, buf, len);
}

static errno_t vt_tty_write(struct tty* tty, const char* buf, size_t len) {
    write_term(term_of(tty), buf, len);
    return 0;
}

static void vt_tty_echo(struct tty* tty, const char* buf, size_t len) {
    write_term(term_of(tty), buf, len);
}

static errno_t vt_tty_open(struct tty* tty, struct vfs_file* file) {
    mutex_lock(&vt.switch_lock);
    term_of(tty)->opens++;
    mutex_unlock(&vt.switch_lock);
    return 0;
}

static void vt_tty_close(struct tty* tty, struct vfs_file* file) {
    struct vt_term* t = term_of(tty);
    mutex_lock(&vt.switch_lock);
    if (--t->opens == 0)
        reset_term_locked(t);
    mutex_unlock(&vt.switch_lock);
}

static errno_t check_control(struct vt_term* t) {
    struct process* proc = process_current();
    process_session_lock();
    const bool ctty = proc->ctty == &t->tty;
    process_session_unlock();
    return ctty || ident_is_root(&proc->identity, false) ? 0 : EPERM;
}

static int open_query() {
    mutex_lock(&vt.switch_lock);
    int found = -1;
    for (size_t i = 0; i < VT_COUNT; i++) {
        if (!vt.terms[i].opens) {
            found = vt.terms[i].index;
            break;
        }
    }
    mutex_unlock(&vt.switch_lock);
    return found;
}

static int active_index() {
    mutex_lock(&vt.switch_lock);
    const int index = vt.fg->index;
    mutex_unlock(&vt.switch_lock);
    return index;
}

static errno_t get_state(uintptr_t arg) {
    mutex_lock(&vt.switch_lock);
    struct vt_stat state = {.v_active = vt.fg->index};
    for (size_t i = 0; i < VT_COUNT; i++) {
        if (vt.terms[i].opens)
            state.v_state |= 1U << vt.terms[i].index;
    }
    mutex_unlock(&vt.switch_lock);
    return usercopy_write((__user void*)arg, &state, sizeof(state)) ? 0 : EFAULT;
}

static errno_t get_vt_mode(struct vt_term* t, uintptr_t arg) {
    mutex_lock(&vt.switch_lock);
    const struct vt_mode mode = t->mode;
    mutex_unlock(&vt.switch_lock);
    return usercopy_write((__user void*)arg, &mode, sizeof(mode)) ? 0 : EFAULT;
}

static errno_t set_vt_mode(struct vt_term* t, uintptr_t arg) {
    struct vt_mode mode;
    if (!usercopy_read(&mode, (const __user void*)arg, sizeof(mode)))
        return EFAULT;
    if (mode.mode == VT_PROCESS) {
        if (!sig_valid(mode.relsig) || !sig_valid(mode.acqsig))
            return EINVAL;
    } else if (mode.mode != VT_AUTO) {
        return EINVAL;
    }

    const pid_t owner = mode.mode == VT_PROCESS ? process_current()->pid : 0;
    mutex_lock(&vt.switch_lock);
    t->mode = mode;
    t->owner = owner;
    if (mode.mode == VT_AUTO && t == vt.fg && vt.pending)
        switch_to_locked(vt.pending);
    mutex_unlock(&vt.switch_lock);
    return 0;
}

static errno_t release_display(struct vt_term* t, uintptr_t arg) {
    errno_t status = 0;
    mutex_lock(&vt.switch_lock);
    if (t->mode.mode != VT_PROCESS)
        status = EINVAL;
    else if (arg == VT_ACKACQ)
        status = 0;
    else if (t != vt.fg || !vt.pending)
        status = EINVAL;
    else if (arg == VT_TRUE)
        switch_to_locked(vt.pending);
    else if (arg == VT_FALSE)
        vt.pending = nullptr;
    else
        status = EINVAL;
    mutex_unlock(&vt.switch_lock);
    return status;
}

static errno_t wait_active(struct vt_term* target) {
    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &vt.active_event);

    errno_t status = 0;
    mutex_lock(&vt.switch_lock);
    while (vt.fg != target) {
        if (poll_table_sleep(&table, &vt.switch_lock, nullptr) == EINTR) {
            status = ERESTART;
            break;
        }
    }
    mutex_unlock(&vt.switch_lock);
    poll_table_fini(&table);
    return status;
}

static errno_t set_kd(struct vt_term* t, uintptr_t arg) {
    if (arg != KD_TEXT && arg != KD_GRAPHICS)
        return EINVAL;
    mutex_lock(&vt.switch_lock);
    set_kd_mode(t, arg);
    mutex_unlock(&vt.switch_lock);
    return 0;
}

static errno_t set_kb(struct vt_term* t, uintptr_t arg) {
    if (arg != K_RAW && arg != K_XLATE && arg != K_CODE && arg != K_OFF)
        return EINVAL;
    spin_lock(&vt.lock);
    t->kb_mode = arg;
    spin_unlock(&vt.lock);
    return 0;
}

static int get_kd_mode(struct vt_term* t) {
    spin_lock(&vt.lock);
    const int mode = t->kd_mode;
    spin_unlock(&vt.lock);
    return mode;
}

static int get_kb_mode(struct vt_term* t) {
    spin_lock(&vt.lock);
    const int mode = t->kb_mode;
    spin_unlock(&vt.lock);
    return mode;
}

static bool needs_control(uint32_t request) {
    switch (request) {
    case VT_SETMODE:
    case VT_RELDISP:
    case VT_ACTIVATE:
    case KDSETMODE:
    case KDSKBMODE:
        return true;
    default:
        return false;
    }
}

static errno_t vt_tty_ioctl(
    struct tty* tty,
    struct vfs_file* file,
    uintptr_t request,
    uintptr_t arg,
    uintptr_t* out_result
) {
    struct vt_term* t = term_of(tty);
    if (needs_control(request)) {
        errno_t status = check_control(t);
        if (status)
            return status;
    }

    switch ((uint32_t)request) {
    case VT_OPENQRY:
        return tty_write_int(arg, open_query());
    case VT_GETMODE:
        return get_vt_mode(t, arg);
    case VT_SETMODE:
        return set_vt_mode(t, arg);
    case VT_RELDISP:
        return release_display(t, arg);
    case VT_ACTIVATE:
        return vt_activate(arg);
    case VT_WAITACTIVE: {
        struct vt_term* target = arg ? term_at(arg) : t;
        return target ? wait_active(target) : EINVAL;
    }
    case VT_GETACTIVE:
        return tty_write_int(arg, active_index());
    case VT_GETINDEX:
        return tty_write_int(arg, t->index);
    case VT_GETSTATE:
        return get_state(arg);
    case KDGETMODE:
        return tty_write_int(arg, get_kd_mode(t));
    case KDSETMODE:
        return set_kd(t, arg);
    case KDGKBMODE:
        return tty_write_int(arg, get_kb_mode(t));
    case KDSKBMODE:
        return set_kb(t, arg);
    default:
        return ENOTTY;
    }
}

static const struct tty_ops vt_tty_ops = {
    .write = vt_tty_write,
    .echo = vt_tty_echo,
    .open = vt_tty_open,
    .close = vt_tty_close,
    .ioctl = vt_tty_ioctl,
};

static errno_t current_open(struct chardev* dev, struct vfs_file* file) {
    mutex_lock(&vt.switch_lock);
    struct vt_term* t = vt.fg;
    mutex_unlock(&vt.switch_lock);
    return tty_attach_file(&t->tty, file);
}

static const struct chardev_ops current_dev_ops = {.open = current_open};

static void publish_nodes(bool stage) {
    spin_lock(&vt.lock);
    if (stage)
        vt.nodes_ready = true;
    const bool publish = vt.nodes_ready && atomic_load(&vt.ready, ATOMIC_ACQUIRE) && !vt.nodes_published;
    if (publish)
        vt.nodes_published = true;
    spin_unlock(&vt.lock);

    if (!publish)
        return;

    for (size_t i = 0; i < VT_COUNT; i++) {
        errno_t status = tty_register(&vt.terms[i].tty, VT_TTY_MODE);
        if (status)
            log_err("Unable to create /sys/tty/%s (%i)\n", vt.terms[i].tty.name, status);
    }

    chardev_init(&vt.current_dev, &current_dev_ops, nullptr);
    errno_t status = tty_register_chardev("tty0", &vt.current_dev, VT_TTY_MODE);
    if (status)
        log_err("Unable to create /sys/tty/tty0 (%i)\n", status);
}

static errno_t init_terms() {
    mutex_init(&vt.switch_lock);
    poll_event_init(&vt.active_event);

    for (size_t i = 0; i < VT_COUNT; i++) {
        struct vt_term* t = &vt.terms[i];
        char name[TTY_NAME_MAX];
        ksnprintf(name, sizeof(name), "tty%zu", i + 1);

        errno_t status = tty_init(&t->tty, name, &vt_tty_ops);
        if (status)
            return status;
        t->index = i + 1;
        t->kd_mode = KD_TEXT;
        t->kb_mode = K_XLATE;
        t->mode = (struct vt_mode){.mode = VT_AUTO};
    }
    vt.fg = &vt.terms[0];
    return 0;
}

static size_t resize_copy(struct vt_term* t, struct vt_cell* cells, size_t cols, size_t rows) {
    const size_t shift = t->cy >= rows ? t->cy - rows + 1 : 0;
    for (size_t y = 0; y < rows; y++) {
        for (size_t x = 0; x < cols; x++) {
            const bool keep = y + shift < vt.rows && x < vt.cols;
            cells[y * cols + x] = keep ? *cell_at(t, x, y + shift) : t->blank;
        }
    }
    t->cells = cells;
    return shift;
}

static void resize_finish(struct vt_term* t, size_t shift) {
    t->top = 0;
    t->bottom = vt.rows - 1;
    t->saved.cx = MIN(t->saved.cx, vt.cols - 1);
    t->saved.cy = MIN(t->saved.cy, vt.rows - 1);
    set_cursor(t, t->cx, t->cy - shift);
}

static errno_t alloc_cells(size_t size, struct vt_cell* out[VT_COUNT]) {
    for (size_t i = 0; i < VT_COUNT; i++) {
        out[i] = mem_alloc(size, ALLOC_NOZERO);
        if (!out[i]) {
            for (size_t j = 0; j < i; j++)
                mem_free(out[j], size);
            return ENOMEM;
        }
    }
    return 0;
}

static void attach_cells_locked(struct vt_backend* backend, struct vt_cell* cells[VT_COUNT]) {
    vt.cols = backend->cols;
    vt.rows = backend->rows;
    for (size_t i = 0; i < VT_COUNT; i++) {
        vt.terms[i].cells = cells[i];
        reset(&vt.terms[i]);
    }
}

static void resize_cells_locked(
    struct vt_backend* backend,
    struct vt_cell* cells[VT_COUNT],
    struct vt_cell* old[VT_COUNT]
) {
    size_t shift[VT_COUNT];
    for (size_t i = 0; i < VT_COUNT; i++) {
        old[i] = vt.terms[i].cells;
        shift[i] = resize_copy(&vt.terms[i], cells[i], backend->cols, backend->rows);
    }

    vt.cols = backend->cols;
    vt.rows = backend->rows;
    for (size_t i = 0; i < VT_COUNT; i++)
        resize_finish(&vt.terms[i], shift[i]);
}

errno_t vt_bind(struct vt_backend* backend) {
    if (!backend->cols || !backend->rows)
        return EINVAL;

    const bool first = !atomic_load(&vt.ready, ATOMIC_ACQUIRE);
    if (first) {
        errno_t status = init_terms();
        if (status)
            return status;
    }

    struct vt_cell* cells[VT_COUNT];
    errno_t status = alloc_cells(backend->cols * backend->rows * sizeof(struct vt_cell), cells);
    if (status)
        return status;

    struct vt_cell* old[VT_COUNT] = {};
    spin_lock(&vt.lock);
    const bool resized = !first && (vt.cols != backend->cols || vt.rows != backend->rows);
    const size_t old_size = vt.cols * vt.rows * sizeof(struct vt_cell);
    if (first)
        attach_cells_locked(backend, cells);
    else
        resize_cells_locked(backend, cells, old);
    vt.backend = backend;
    vt.cursor_drawn = false;
    if (visible(vt.fg))
        redraw(vt.fg);
    spin_unlock(&vt.lock);

    log("Bound to \"%s\" (%zux%zu)\n", backend->name, backend->cols, backend->rows);

    const struct __winsize winsize = {.ws_row = backend->rows, .ws_col = backend->cols};
    if (first) {
        for (size_t i = 0; i < VT_COUNT; i++)
            vt.terms[i].tty.winsize = winsize;
        atomic_store(&vt.ready, true, ATOMIC_RELEASE);
        console_register(&vt_console);
        publish_nodes(false);
        return 0;
    }

    for (size_t i = 0; i < VT_COUNT; i++)
        mem_free(old[i], old_size);
    if (resized) {
        for (size_t i = 0; i < VT_COUNT; i++)
            tty_set_winsize(&vt.terms[i].tty, &winsize);
    }
    return 0;
}

void vt_unbind(struct vt_backend* backend) {
    spin_lock(&vt.lock);
    if (vt.backend == backend) {
        vt.backend = nullptr;
        vt.cursor_drawn = false;
    }
    spin_unlock(&vt.lock);
}

void vt_suspend() {
    spin_lock(&vt.lock);
    if (vt.backend) {
        vt.prev = vt.backend;
        vt.backend = nullptr;
        vt.cursor_drawn = false;
    }
    spin_unlock(&vt.lock);
}

void vt_resume() {
    spin_lock(&vt.lock);
    struct vt_backend* prev = vt.prev;
    vt.prev = nullptr;
    const bool rebind = prev && !vt.backend;
    spin_unlock(&vt.lock);

    if (rebind)
        vt_bind(prev);
}

static void vt_stage_init(struct boot_info* info) {
    publish_nodes(true);
}

INIT_TASK(vt_stage, "dev.tty.vt", vt_stage_init);
INIT_DEPENDS(vt_stage, tty_stage);
