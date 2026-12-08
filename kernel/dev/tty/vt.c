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
constexpr mode_t VT_TTY_MODE = 0620;

constexpr uint32_t DEFAULT_FG = 0xaaaaaa;
constexpr uint32_t DEFAULT_BG = 0x000000;

static const struct vt_cell blank = {.fg = DEFAULT_FG, .bg = DEFAULT_BG, .ch = ' '};

enum ascii_ctrl : uint8_t {
    ASCII_DEL = 0x7f,
};

static bool is_c0(uint8_t ch) {
    return ch < 0x20;
}

struct vt_term {
    struct tty tty;
    size_t index;
    struct vt_cell* cells;

    size_t cx, cy;
    bool wrap_pending;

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

static void erase(struct vt_term* t, size_t x0, size_t x1, size_t y0, size_t y1) {
    if (x0 >= x1 || y0 >= y1)
        return;
    for (size_t y = y0; y < y1; y++) {
        for (size_t x = x0; x < x1; x++)
            *cell_at(t, x, y) = blank;
    }
    if (visible(t))
        vt.backend->ops->fill(vt.backend, x0, x1, y0, y1, blank.bg);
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

static void set_cursor(struct vt_term* t, size_t x, size_t y) {
    t->cx = MIN(x, vt.cols - 1);
    t->cy = MIN(y, vt.rows - 1);
    t->wrap_pending = false;
}

static void line_feed(struct vt_term* t) {
    // TODO: Scroll regions.
    if (t->cy + 1 == vt.rows)
        scroll_up(t, 0, vt.rows - 1, 1);
    else
        t->cy++;
    t->wrap_pending = false;
}

static void reset(struct vt_term* t) {
    erase(t, 0, vt.cols, 0, vt.rows);
    set_cursor(t, 0, 0);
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

static void show_cursor(struct vt_term* t) {
    if (!visible(t))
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
        // Hide the cursor.
        if (t == vt.fg) {
            if (vt.cursor_drawn)
                draw_cells(t, vt.cursor_x, vt.cursor_y, 1);
            vt.cursor_drawn = false;
        }

        for (size_t i = 0; i < count; i++) {
            const uint8_t ch = buf[i];
            // TODO: Escape sequences.
            // For now ESC itself is ignored and the rest of the sequence prints as text.
            if (is_c0(ch) || ch == ASCII_DEL) {
                execute(t, ch);
                continue;
            }

            // Put a glyph.
            if (t->wrap_pending) {
                t->cx = 0;
                line_feed(t);
            }
            struct vt_cell* cell = cell_at(t, t->cx, t->cy);
            *cell = blank;
            cell->ch = ch;
            draw_cells(t, t->cx, t->cy, 1);
            if (t->cx + 1 < vt.cols)
                t->cx++;
            else
                t->wrap_pending = true;
        }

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

errno_t vt_bind(struct vt_backend* backend) {
    if (!backend->cols || !backend->rows)
        return EINVAL;

    const bool first = !atomic_load(&vt.ready, ATOMIC_ACQUIRE);
    if (first) {
        // Set up the terminals.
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
    }

    // Allocate the cells.
    const size_t size = backend->cols * backend->rows * sizeof(struct vt_cell);
    struct vt_cell* cells[VT_COUNT];
    for (size_t i = 0; i < VT_COUNT; i++) {
        cells[i] = mem_alloc(size, ALLOC_NOZERO);
        if (!cells[i]) {
            for (size_t j = 0; j < i; j++)
                mem_free(cells[j], size);
            return ENOMEM;
        }
    }

    struct vt_cell* old[VT_COUNT] = {};
    spin_lock(&vt.lock);
    const bool resized = !first && (vt.cols != backend->cols || vt.rows != backend->rows);
    const size_t old_size = vt.cols * vt.rows * sizeof(struct vt_cell);
    if (first) {
        // Attach the cells.
        vt.cols = backend->cols;
        vt.rows = backend->rows;
        for (size_t i = 0; i < VT_COUNT; i++) {
            vt.terms[i].cells = cells[i];
            reset(&vt.terms[i]);
        }
    } else {
        // Copy the old cells over.
        const size_t cols = backend->cols;
        const size_t rows = backend->rows;
        size_t shift[VT_COUNT];
        for (size_t i = 0; i < VT_COUNT; i++) {
            struct vt_term* t = &vt.terms[i];
            old[i] = t->cells;
            shift[i] = t->cy >= rows ? t->cy - rows + 1 : 0;
            for (size_t y = 0; y < rows; y++) {
                for (size_t x = 0; x < cols; x++) {
                    const bool keep = y + shift[i] < vt.rows && x < vt.cols;
                    cells[i][y * cols + x] = keep ? *cell_at(t, x, y + shift[i]) : blank;
                }
            }
            t->cells = cells[i];
        }

        vt.cols = cols;
        vt.rows = rows;
        for (size_t i = 0; i < VT_COUNT; i++)
            set_cursor(&vt.terms[i], vt.terms[i].cx, vt.terms[i].cy - shift[i]);
    }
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
