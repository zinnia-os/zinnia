// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "input: " fmt

#include <core/assert.h>
#include <core/atomic.h>
#include <core/clock.h>
#include <core/print.h>
#include <core/time.h>
#include <core/utils.h>
#include <dev/input/input.h>
#include <fs/sysfs.h>
#include <mem/alloc.h>
#include <mem/usercopy.h>
#include <string.h>
#include <zinnia/ioctls.h>

constexpr size_t EVDEV_QUEUE_SIZE = 256;
static struct sys_node* input_sys;

struct evdev_reader {
    struct input_dev* dev;
    tailq_link(struct evdev_reader) link;
    size_t head;
    size_t len;
    struct input_event events[EVDEV_QUEUE_SIZE];
};

static _Atomic(uint32_t) next_index;

static struct input_dev* input_dev_of(struct chardev* dev) {
    return containerof(dev, struct input_dev, dev);
}

static void set_bit(uint8_t* bits, size_t len, uint16_t n) {
    if (n / 8 < len)
        bits[n / 8] |= 1 << (n % 8);
}

static void reader_push(struct evdev_reader* reader, const struct input_event* ev) {
    if (reader->len == EVDEV_QUEUE_SIZE) {
        reader->head = (reader->head + 1) % EVDEV_QUEUE_SIZE;
        reader->len--;
    }
    reader->events[(reader->head + reader->len) % EVDEV_QUEUE_SIZE] = *ev;
    reader->len++;
}

void input_dev_init(struct input_dev* dev, const char* name, const struct input_id* id) {
    memset(dev, 0, sizeof(*dev));
    dev->name = name;
    dev->id = *id;
    mutex_init(&dev->lock);
    tailq_init(&dev->readers);
    poll_event_init(&dev->read_event);
}

void input_set_capability(struct input_dev* dev, enum input_ev_type type, uint16_t code) {
    dev->ev_bits |= 1U << type;
    switch (type) {
    case EV_KEY:
        set_bit(dev->key_bits, sizeof(dev->key_bits), code);
        break;
    case EV_REL:
        set_bit(dev->rel_bits, sizeof(dev->rel_bits), code);
        break;
    case EV_ABS:
        set_bit(dev->abs_bits, sizeof(dev->abs_bits), code);
        break;
    default:
        break;
    }
}

void input_report(struct input_dev* dev, enum input_ev_type type, uint16_t code, int32_t value) {
    const struct input_event ev = {
        .time = time_tv_from_nano(clock_get_elapsed_ns()),
        .type = type,
        .code = code,
        .value = value,
    };

    mutex_lock(&dev->lock);
    for (struct evdev_reader* r = tailq_first(&dev->readers); r; r = tailq_next(r, link))
        reader_push(r, &ev);
    mutex_unlock(&dev->lock);

    poll_event_notify(&dev->read_event);
    // The console gets every key, even if nobody has the device open.
    input_keymap_event(type, code, value);
}

static errno_t evdev_read(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_read) {
    struct evdev_reader* reader = file->priv;
    struct input_dev* dev = reader->dev;
    *out_read = 0;

    if (iovec_iter_len(buffer) < sizeof(struct input_event))
        return EINVAL;

    struct poll_table table;
    poll_table_init(&table);
    poll_wait(&table, &dev->read_event);

    errno_t status = 0;
    mutex_lock(&dev->lock);
    while (!reader->len) {
        if (vfs_file_nonblocking(file)) {
            status = EAGAIN;
            break;
        }
        if (poll_table_sleep(&table, &dev->lock, nullptr) == EINTR) {
            status = ERESTART;
            break;
        }
    }

    ssize_t total = 0;
    while (!status && reader->len && iovec_iter_len(buffer) >= sizeof(struct input_event)) {
        size_t copied;
        status = iovec_iter_copy_to(buffer, &reader->events[reader->head], sizeof(struct input_event), &copied);
        if (status)
            break;
        reader->head = (reader->head + 1) % EVDEV_QUEUE_SIZE;
        reader->len--;
        total += sizeof(struct input_event);
    }
    mutex_unlock(&dev->lock);
    poll_table_fini(&table);

    if (total) {
        *out_read = total;
        return 0;
    }
    return status;
}

static errno_t evdev_write(struct vfs_file* file, iovec_iter_t* buffer, uint64_t offset, ssize_t* out_written) {
    return EINVAL;
}

static enum poll_flags evdev_poll(struct vfs_file* file, enum poll_flags events, struct poll_table* table) {
    struct evdev_reader* reader = file->priv;
    struct input_dev* dev = reader->dev;

    if (events & (POLLIN | POLLRDNORM))
        poll_wait(table, &dev->read_event);

    mutex_lock(&dev->lock);
    const bool ready = reader->len != 0;
    mutex_unlock(&dev->lock);
    return ready ? POLLIN | POLLRDNORM : 0;
}

static errno_t write_out(uintptr_t arg, const void* src, size_t len) {
    return usercopy_write((__user void*)arg, src, len) ? 0 : EFAULT;
}

static errno_t write_bits(uintptr_t arg, size_t len, const uint8_t* bits, size_t bits_len) {
    uint8_t chunk[64];
    for (size_t done = 0; done < len;) {
        const size_t n = MIN(len - done, sizeof(chunk));
        memset(chunk, 0, n);
        if (done < bits_len)
            memcpy(chunk, bits + done, MIN(n, bits_len - done));
        errno_t status = write_out(arg + done, chunk, n);
        if (status)
            return status;
        done += n;
    }
    return 0;
}

static errno_t get_event_bits(struct input_dev* dev, uint32_t type, uintptr_t arg, size_t len) {
    switch (type) {
    // Type 0 asks for the bitmap of supported event types.
    case 0: {
        uint8_t ev_bits[EV_CNT / 8];
        for (size_t i = 0; i < sizeof(ev_bits); i++)
            ev_bits[i] = (dev->ev_bits >> (i * 8)) & 0xff;
        return write_bits(arg, len, ev_bits, sizeof(ev_bits));
    }
    case EV_KEY:
        return write_bits(arg, len, dev->key_bits, sizeof(dev->key_bits));
    case EV_REL:
        return write_bits(arg, len, dev->rel_bits, sizeof(dev->rel_bits));
    case EV_ABS:
        return write_bits(arg, len, dev->abs_bits, sizeof(dev->abs_bits));
    default:
        return write_bits(arg, len, nullptr, 0);
    }
}

static errno_t evdev_ioctl(struct vfs_file* file, uintptr_t request, uintptr_t arg, uintptr_t* out_result) {
    struct evdev_reader* reader = file->priv;
    struct input_dev* dev = reader->dev;

    if (__IOC_GROUP(request) != 'E')
        return ENOTTY;

    const uint32_t num = __IOC_NUM(request);
    const size_t len = __IOC_LEN(request);
    *out_result = 0;

    switch (num) {
    case __IOC_NUM(EVIOCGVERSION): {
        const int version = EV_VERSION;
        return write_out(arg, &version, sizeof(version));
    }
    case __IOC_NUM(EVIOCGID):
        return write_out(arg, &dev->id, sizeof(dev->id));
    case __IOC_NUM(EVIOCGNAME(0)): {
        const size_t name_len = strlen(dev->name);
        const size_t copy_len = len ? MIN(len - 1, name_len) : 0;
        if (len) {
            errno_t status = write_out(arg, dev->name, copy_len);
            if (status)
                return status;
            status = write_out(arg + copy_len, "", 1);
            if (status)
                return status;
        }
        *out_result = copy_len + 1;
        return 0;
    }
    case __IOC_NUM(EVIOCGPHYS(0)):
    case __IOC_NUM(EVIOCGUNIQ(0)):
        return len ? write_out(arg, "", 1) : 0;
    // TODO: We don't track any of these states yet.
    case __IOC_NUM(EVIOCGPROP(0)):
    case __IOC_NUM(EVIOCGKEY(0)):
    case __IOC_NUM(EVIOCGLED(0)):
    case __IOC_NUM(EVIOCGSND(0)):
    case __IOC_NUM(EVIOCGSW(0)): {
        errno_t status = write_bits(arg, len, nullptr, 0);
        if (!status)
            *out_result = len;
        return status;
    }
    // TODO: Nobody gets exclusive access yet.
    case __IOC_NUM(EVIOCGRAB):
    case __IOC_NUM(EVIOCREVOKE):
    case __IOC_NUM(EVIOCSCLOCKID):
        return 0;
    default:
        break;
    }

    // These ioctls encode the axis or event type in the number itself.
    // That's why they can't be handled in the switch above.
    if (num >= __IOC_NUM(EVIOCGABS(0)) && num < __IOC_NUM(EVIOCGABS(0)) + ABS_CNT)
        return write_out(arg, &dev->absinfo[num - __IOC_NUM(EVIOCGABS(0))], sizeof(struct input_absinfo));

    if (num >= __IOC_NUM(EVIOCGBIT(0, 0)) && num < __IOC_NUM(EVIOCGBIT(0, 0)) + EV_CNT) {
        errno_t status = get_event_bits(dev, num - __IOC_NUM(EVIOCGBIT(0, 0)), arg, len);
        if (!status)
            *out_result = len;
        return status;
    }

    log_warn("Unhandled evdev ioctl %#x\n", num);
    return ENOTTY;
}

static void evdev_release(struct vfs_file* file) {
    struct evdev_reader* reader = file->priv;
    struct input_dev* dev = reader->dev;

    mutex_lock(&dev->lock);
    tailq_remove(&dev->readers, reader, link);
    mutex_unlock(&dev->lock);

    mem_free(reader, sizeof(*reader));
}

static const struct vfs_file_ops evdev_file_ops = {
    .read = evdev_read,
    .write = evdev_write,
    .ioctl = evdev_ioctl,
    .poll = evdev_poll,
    .release = evdev_release,
};

static errno_t evdev_open(struct chardev* chardev, struct vfs_file* file) {
    struct input_dev* dev = input_dev_of(chardev);

    struct evdev_reader* reader = mem_alloc(sizeof(*reader), 0);
    if (!reader)
        return ENOMEM;
    reader->dev = dev;

    mutex_lock(&dev->lock);
    tailq_insert_tail(&dev->readers, reader, link);
    mutex_unlock(&dev->lock);

    file->priv = reader;
    vfs_stream_open(file);
    return 0;
}

static const struct chardev_ops evdev_dev_ops = {
    .open = evdev_open,
};

errno_t input_dev_register(struct input_dev* dev) {
    dev->index = atomic_fetch_add(&next_index, 1, ATOMIC_RELAXED);
    chardev_init(&dev->dev, &evdev_dev_ops, &evdev_file_ops);

    char name[32];
    ksnprintf(name, sizeof(name), "event%u", dev->index);
    const struct sys_devfile file = {.type = VNODE_CHARDEV, .mode = 0666, .chr = &dev->dev};
    return sys_device_create(input_sys, name, &file, nullptr, 0, dev, nullptr);
}

static void input_stage_init(struct boot_info* info) {
    errno_t status = sys_subsystem_create("input", &input_sys);
    assert(status == 0, "Unable to create /sys/input (%i)", status);
}

INIT_TASK(input_stage, "dev.input", input_stage_init);
INIT_DEPENDS(input_stage, sysfs_stage);
