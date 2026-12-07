// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/compiler.h>
#include <core/errno.h>
#include <core/utils.h>
#include <stddef.h>
#include <stdint.h>

enum tunable_type : uint8_t {
    TUNABLE_U8,
    TUNABLE_U16,
    TUNABLE_U32,
    TUNABLE_U64,
    TUNABLE_I8,
    TUNABLE_I16,
    TUNABLE_I32,
    TUNABLE_I64,
    TUNABLE_BOOL,
};

enum tunable_flags : uint8_t {
    TUNABLE_HIDDEN = 1 << 0,
    TUNABLE_BOOT = 1 << 1,
};

struct tunable {
    const char* name;
    enum tunable_type type;
    enum tunable_flags flags;
    void* ptr;
    int64_t min;
    uint64_t max;
    errno_t (*validate)(uint64_t value);
};

#define _TUNABLE_TYPE(var_ptr) \
    _Generic( \
        *(var_ptr), \
        uint8_t: TUNABLE_U8, \
        uint16_t: TUNABLE_U16, \
        uint32_t: TUNABLE_U32, \
        uint64_t: TUNABLE_U64, \
        int8_t: TUNABLE_I8, \
        int16_t: TUNABLE_I16, \
        int32_t: TUNABLE_I32, \
        int64_t: TUNABLE_I64, \
        bool: TUNABLE_BOOL \
    )

#define _TUNABLE_ENTRY(x, tunable_name, var_ptr, var_min, var_max, var_validate, tunable_flags) \
    static const struct tunable x = { \
        .name = (tunable_name), \
        .type = _TUNABLE_TYPE(var_ptr), \
        .flags = (tunable_flags), \
        .ptr = (void*)(var_ptr), \
        .min = (var_min), \
        .max = (var_max), \
        .validate = (var_validate), \
    }; \
    [[__used, __section(".tunables")]] \
    static const struct tunable* CONCAT(x, _ptr) = &x

#define TUNABLE(tunable_name, var_ptr, var_min, var_max, var_validate) \
    _TUNABLE_ENTRY(UNIQUE_IDENT(tunable), tunable_name, var_ptr, var_min, var_max, var_validate, 0)

#define TUNABLE_FLAGS(tunable_name, var_ptr, var_min, var_max, var_validate, tunable_flags) \
    _TUNABLE_ENTRY(UNIQUE_IDENT(tunable), tunable_name, var_ptr, var_min, var_max, var_validate, tunable_flags)

const struct tunable* tunable_find(const char* name);

uint64_t tunable_get(const struct tunable* tunable);

errno_t tunable_set(const struct tunable* tunable, uint64_t value);

errno_t tunable_set_string(const char* name, const char* value);

void tunable_cmdline_option(const char* name, const char* value);
