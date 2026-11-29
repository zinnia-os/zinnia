// SPDX-License-Identifier: BSD-3-Clause

#define LOG_FMT(fmt) "tunable: " fmt

#include <fs/sysfs.h>
#include <lib/atomic.h>
#include <lib/init.h>
#include <lib/print.h>
#include <lib/tunable.h>
#include <mem/alloc.h>
#include <stdcountof.h>
#include <string.h>

extern const struct tunable* __ld_tunables_start[];
extern const struct tunable* __ld_tunables_end[];

static size_t tunable_width(const struct tunable* tunable) {
    switch (tunable->type) {
    case TUNABLE_U16:
    case TUNABLE_I16:
        return 2;
    case TUNABLE_U32:
    case TUNABLE_I32:
        return 4;
    case TUNABLE_U64:
    case TUNABLE_I64:
        return 8;
    default:
        return 1;
    }
}

static bool tunable_signed(const struct tunable* tunable) {
    return tunable->type >= TUNABLE_I8 && tunable->type <= TUNABLE_I64;
}

const struct tunable* tunable_find(const char* name) {
    for (const struct tunable** it = __ld_tunables_start; it < __ld_tunables_end; it++) {
        if (!strcmp((*it)->name, name))
            return *it;
    }
    return nullptr;
}

uint64_t tunable_get(const struct tunable* tunable) {
    uint64_t value;

    switch (tunable_width(tunable)) {
    case 1:
        value = atomic_load((const _Atomic(uint8_t)*)tunable->ptr, ATOMIC_RELAXED);
        break;
    case 2:
        value = atomic_load((const _Atomic(uint16_t)*)tunable->ptr, ATOMIC_RELAXED);
        break;
    case 4:
        value = atomic_load((const _Atomic(uint32_t)*)tunable->ptr, ATOMIC_RELAXED);
        break;
    default:
        value = atomic_load((const _Atomic(uint64_t)*)tunable->ptr, ATOMIC_RELAXED);
        break;
    }

    // Sign-extend signed values to 64 bits.
    if (tunable_signed(tunable)) {
        const unsigned unused_bits = 64 - tunable_width(tunable) * 8;
        value = (uint64_t)((int64_t)(value << unused_bits) >> unused_bits);
    }
    return value;
}

errno_t tunable_set(const struct tunable* tunable, uint64_t value) {
    const size_t width = tunable_width(tunable);

    if (tunable_signed(tunable)) {
        const int64_t signed_value = (int64_t)value;
        const int64_t type_min = -((int64_t)1 << (width * 8 - 1));
        const int64_t type_max = (int64_t)(((uint64_t)1 << (width * 8 - 1)) - 1);

        const bool fits = signed_value >= type_min && signed_value <= type_max;
        const bool too_small = signed_value < tunable->min;
        const bool too_large = tunable->max <= INT64_MAX && signed_value > (int64_t)tunable->max;
        if (!fits || too_small || too_large)
            return EINVAL;
    } else {
        const uint64_t type_max = tunable->type == TUNABLE_BOOL ? 1
            : width == 8                                        ? UINT64_MAX
                                                                : ((uint64_t)1 << (width * 8)) - 1;

        const bool fits = value <= type_max;
        const bool too_small = tunable->min > 0 && value < (uint64_t)tunable->min;
        const bool too_large = value > tunable->max;
        if (!fits || too_small || too_large)
            return EINVAL;
    }

    if (tunable->validate) {
        errno_t status = tunable->validate(value);
        if (status)
            return status;
    }

    switch (width) {
    case 1:
        atomic_store((_Atomic(uint8_t)*)tunable->ptr, (uint8_t)value, ATOMIC_RELAXED);
        break;
    case 2:
        atomic_store((_Atomic(uint16_t)*)tunable->ptr, (uint16_t)value, ATOMIC_RELAXED);
        break;
    case 4:
        atomic_store((_Atomic(uint32_t)*)tunable->ptr, (uint32_t)value, ATOMIC_RELAXED);
        break;
    default:
        atomic_store((_Atomic(uint64_t)*)tunable->ptr, value, ATOMIC_RELAXED);
        break;
    }
    return 0;
}

errno_t tunable_set_string(const char* name, const char* value) {
    const struct tunable* tunable = tunable_find(name);
    if (!tunable)
        return ENOENT;

    const char* text = value;

    // Booleans accept a few common spellings.
    if (tunable->type == TUNABLE_BOOL) {
        static const char* const true_words[] = {"1", "true", "yes", "on"};
        static const char* const false_words[] = {"0", "false", "no", "off"};

        for (size_t i = 0; i < countof(true_words); i++) {
            if (!strcmp(text, true_words[i]))
                return tunable_set(tunable, 1);
            if (!strcmp(text, false_words[i]))
                return tunable_set(tunable, 0);
        }
        return EINVAL;
    }

    // Parse negative numbers.
    const bool negative = *text == '-';
    if (negative) {
        if (!tunable_signed(tunable))
            return EINVAL;
        text++;
    }

    // Parse the base prefix.
    unsigned base = 10;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        text += 2;
    } else if (text[0] == '0' && (text[1] == 'o' || text[1] == 'O')) {
        base = 8;
        text += 2;
    } else if (text[0] == '0' && (text[1] == 'b' || text[1] == 'B')) {
        base = 2;
        text += 2;
    }

    if (*text == '\0')
        return EINVAL;

    uint64_t magnitude = 0;
    for (; *text; text++) {
        unsigned digit;
        if (*text >= '0' && *text <= '9')
            digit = *text - '0';
        else if (*text >= 'a' && *text <= 'f')
            digit = *text - 'a' + 10;
        else if (*text >= 'A' && *text <= 'F')
            digit = *text - 'A' + 10;
        else if (*text == '\'' || *text == '_')
            continue;
        else
            return EINVAL;

        if (digit >= base)
            return EINVAL;
        if (magnitude > (UINT64_MAX - digit) / base)
            return EINVAL;
        magnitude = magnitude * base + digit;
    }

    if (negative) {
        if (magnitude > (uint64_t)INT64_MAX + 1)
            return EINVAL;
        return tunable_set(tunable, -magnitude);
    }
    return tunable_set(tunable, magnitude);
}

void tunable_cmdline_option(const char* name, const char* value) {
    errno_t status = tunable_set_string(name, value);
    if (status == ENOENT)
        log_warn("Unknown tunable \"%s\"\n", name);
    else if (status)
        log_warn("Ignoring invalid value \"%s\" for \"%s\" (%i)\n", value, name, status);
}

static errno_t attr_get(struct sys_node* node, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const struct tunable* tunable = sys_node_priv(node);
    const size_t width = tunable_width(tunable);
    const uint64_t value = tunable_get(tunable);

    memcpy(buf, &value, width);
    *out_len = width;
    return 0;
}

static errno_t attr_set(struct sys_node* node, uint64_t index, size_t count, const void* buf, size_t len) {
    const struct tunable* tunable = sys_node_priv(node);
    const size_t width = tunable_width(tunable);

    uint64_t value = 0;
    memcpy(&value, buf, width);
    // Sign-extend signed values to 64 bits.
    if (tunable_signed(tunable)) {
        const unsigned unused_bits = 64 - width * 8;
        value = (uint64_t)((int64_t)(value << unused_bits) >> unused_bits);
    }

    return tunable_set(tunable, value);
}

static const struct sys_attr_ops tunable_attr_ops = {
    .get = attr_get,
    .set = attr_set,
};

static const struct sys_attr_ops tunable_attr_ro_ops = {
    .get = attr_get,
};

[[__init]]
static void tunable_sysfs_init(struct boot_info* info) {
    for (const struct tunable** it = __ld_tunables_start; it < __ld_tunables_end; it++) {
        const struct tunable* tunable = *it;
        if (tunable->flags & TUNABLE_HIDDEN)
            continue;

        struct sys_attr* attr = mem_alloc(sizeof(*attr), 0);
        if (!attr) {
            log_warn("Unable to publish \"%s\" in /sys/kernel\n", tunable->name);
            continue;
        }

        static const enum sys_attr_type attr_types[] = {
            [TUNABLE_U8] = SYS_U8,
            [TUNABLE_U16] = SYS_U16,
            [TUNABLE_U32] = SYS_U32,
            [TUNABLE_U64] = SYS_U64,
            [TUNABLE_I8] = SYS_I8,
            [TUNABLE_I16] = SYS_I16,
            [TUNABLE_I32] = SYS_I32,
            [TUNABLE_I64] = SYS_I64,
            [TUNABLE_BOOL] = SYS_BOOL,
        };

        const bool read_only = tunable->flags & TUNABLE_BOOT;
        *attr = (struct sys_attr){
            .name = tunable->name,
            .type = attr_types[tunable->type],
            .mode = read_only ? 0444 : 0644,
            .size = tunable_width(tunable),
            .ops = read_only ? &tunable_attr_ro_ops : &tunable_attr_ops,
        };

        errno_t status = sys_attr_create(sys_kernel_node(), attr, (void*)tunable, nullptr);
        if (status) {
            log_warn("Unable to publish \"%s\" in /sys/kernel (%i)\n", tunable->name, status);
            mem_free(attr, sizeof(*attr));
        }
    }
}

INIT_TASK(tunable_sysfs_stage, "lib.tunable.sysfs", tunable_sysfs_init);
INIT_DEPENDS(tunable_sysfs_stage, sysfs_stage);
