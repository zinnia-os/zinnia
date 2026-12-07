// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/compiler.h>
#include <core/errno.h>
#include <core/initgraph.h>
#include <core/types.h>
#include <core/utils.h>
#include <fs/vfs.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <zinnia/sysfs.h>

struct chardev;
struct blockdev;
struct sys_node;

enum sys_attr_type : uint8_t {
    SYS_U8 = SYSFS_U8,
    SYS_U16 = SYSFS_U16,
    SYS_U32 = SYSFS_U32,
    SYS_U64 = SYSFS_U64,
    SYS_I8 = SYSFS_I8,
    SYS_I16 = SYSFS_I16,
    SYS_I32 = SYSFS_I32,
    SYS_I64 = SYSFS_I64,
    SYS_BOOL = SYSFS_BOOL,
    SYS_STRING = SYSFS_STRING,
};

struct sys_attr {
    const char* name;
    enum sys_attr_type type;
    mode_t mode;
    uint64_t count;
    errno_t (*get)(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len);
    errno_t (*set)(struct sys_node* attr, uint64_t index, size_t count, const void* buf, size_t len);
    const void* arg;
};

struct sys_var {
    void* ptr;
    errno_t (*validate)(const void* value, size_t len);
};

struct sys_link_ops {
    errno_t (*read)(struct sys_node* link, char* buf, size_t size, size_t* out_len);
};

struct sys_devfile {
    enum vfs_node_type type;
    mode_t mode;
    union {
        struct chardev* chr;
        struct blockdev* blk;
    };
};

// Reads an attribute declared with `SYS_ATTR_VAR` straight from its variable.
errno_t sys_var_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len);
// Writes an attribute declared with `SYS_ATTR_VAR` straight into its variable.
errno_t sys_var_set(struct sys_node* attr, uint64_t index, size_t count, const void* buf, size_t len);

#define SYS_ATTR_VAR(attr_name, attr_type, attr_mode, attr_count, var_ptr, var_validate) \
    { \
        .name = (attr_name), \
        .type = (attr_type), \
        .mode = (attr_mode), \
        .count = (attr_count), \
        .get = sys_var_get, \
        .set = ((attr_mode) & 0222) ? sys_var_set : nullptr, \
        .arg = &(const struct sys_var){.ptr = (void*)(var_ptr), .validate = (var_validate)}, \
    }

errno_t sys_subsystem_create(const char* name, struct sys_node** out);
struct sys_node* sys_kernel_node();
errno_t sys_dir_create(struct sys_node* parent, const char* name, mode_t mode, void* priv, struct sys_node** out);
errno_t sys_attr_create(struct sys_node* parent, const struct sys_attr* attr, void* priv);
errno_t sys_attrs_create(struct sys_node* parent, const struct sys_attr* attrs, size_t count, void* priv);
errno_t sys_devfile_create(struct sys_node* parent, const char* name, const struct sys_devfile* file);
errno_t sys_link_create(struct sys_node* parent, const char* name, struct sys_node* target, struct sys_node** out);
errno_t sys_symlink_create(
    struct sys_node* parent,
    const char* name,
    const struct sys_link_ops* ops,
    void* priv,
    struct sys_node** out
);
errno_t sys_device_create(
    struct sys_node* subsystem,
    const char* name,
    const struct sys_devfile* file,
    const struct sys_attr* attrs,
    size_t count,
    void* priv,
    struct sys_node** out
);
void sys_node_remove(struct sys_node* node);
void sys_node_unref(struct sys_node* node);
void* sys_node_priv(struct sys_node* node);
void sys_node_set_release(struct sys_node* node, void (*release)(void* priv));
const struct sys_attr* sys_node_attr(struct sys_node* node);

#define SYS_ATTR_ARG(value) ((const void*)(uintptr_t)(value))

#define SYS_ATTR_TYPE(ctype) \
    _Generic( \
        (ctype)0, \
        uint8_t: SYS_U8, \
        uint16_t: SYS_U16, \
        uint32_t: SYS_U32, \
        uint64_t: SYS_U64, \
        int8_t: SYS_I8, \
        int16_t: SYS_I16, \
        int32_t: SYS_I32, \
        int64_t: SYS_I64, \
        bool: SYS_BOOL \
    )

#define SYS_ATTR(attr_name, ctype, attr_mode, attr_get, ...) \
    SYS_ATTR_ARRAY(attr_name, ctype, 1, attr_mode, attr_get __VA_OPT__(, ) __VA_ARGS__)

#define SYS_ATTR_ARRAY(attr_name, ctype, attr_count, attr_mode, attr_get, ...) \
    SYS_ATTR_ARRAY_RW(attr_name, ctype, attr_count, attr_mode, attr_get, nullptr __VA_OPT__(, ) __VA_ARGS__)

#define SYS_ATTR_ARRAY_RW(attr_name, ctype, attr_count, attr_mode, attr_get, attr_set, ...) \
    { \
        .name = (attr_name), \
        .type = SYS_ATTR_TYPE(ctype), \
        .mode = (attr_mode), \
        .count = (attr_count), \
        .get = (attr_get), \
        .set = (attr_set)__VA_OPT__(, .arg = SYS_ATTR_ARG(__VA_ARGS__)), \
    }

#define SYS_ATTR_STRING(attr_name, max_len, attr_mode, attr_get, ...) \
    { \
        .name = (attr_name), \
        .type = SYS_STRING, \
        .mode = (attr_mode), \
        .count = (max_len), \
        .get = (attr_get)__VA_OPT__(, .arg = SYS_ATTR_ARG(__VA_ARGS__)), \
    }

// Returns the `arg` of the attribute behind `attr` as an integer.
static inline uintptr_t sys_node_arg(struct sys_node* attr) {
    return (uintptr_t)sys_node_attr(attr)->arg;
}

// Copies `value` into an attribute buffer of `*len` bytes and updates `*len`.
static inline errno_t sys_put_string(void* buf, size_t* len, const char* value) {
    if (!value) {
        *len = 0;
        return 0;
    }

    *len = strnlen(value, *len);
    memcpy(buf, value, *len);
    return 0;
}

#define SYS_PUT_FN(suffix, type) \
    static inline errno_t sys_put_##suffix(void* buf, type value) { \
        memcpy(buf, &value, sizeof(value)); \
        return 0; \
    }

SYS_PUT_FN(u8, uint8_t)
SYS_PUT_FN(u16, uint16_t)
SYS_PUT_FN(u32, uint32_t)
SYS_PUT_FN(u64, uint64_t)
SYS_PUT_FN(i8, int8_t)
SYS_PUT_FN(i32, int32_t)

#undef SYS_PUT_FN

errno_t sys_chardev_lookup(dev_t dev, struct chardev** out);
errno_t sys_blockdev_lookup(dev_t dev, struct blockdev** out);
errno_t sys_devnum_alloc_anon(dev_t* out);
void sys_devnum_free_anon(dev_t dev);

INIT_EXTERN(sysfs_stage);
