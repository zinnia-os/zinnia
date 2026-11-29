// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <fs/vfs.h>
#include <lib/compiler.h>
#include <lib/errno.h>
#include <lib/initgraph.h>
#include <lib/types.h>
#include <lib/utils.h>
#include <stddef.h>
#include <stdint.h>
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

struct sys_attr_ops {
    errno_t (*get)(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len);
    errno_t (*set)(struct sys_node* attr, uint64_t index, size_t count, const void* buf, size_t len);
};

struct sys_attr {
    const char* name;
    enum sys_attr_type type;
    mode_t mode;
    uint64_t size;
    const struct sys_attr_ops* ops;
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

extern const struct sys_attr_ops sys_var_ops;
extern const struct sys_attr_ops sys_var_ro_ops;

#define SYS_ATTR_VAR(attr_name, attr_type, attr_mode, attr_size, var_ptr, var_validate) \
    { \
        .name = (attr_name), \
        .type = (attr_type), \
        .mode = (attr_mode), \
        .size = (attr_size), \
        .ops = ((attr_mode) & 0222) ? &sys_var_ops : &sys_var_ro_ops, \
        .arg = &(const struct sys_var){.ptr = (void*)(var_ptr), .validate = (var_validate)}, \
    }

errno_t sys_subsystem_create(const char* name, struct sys_node** out);
struct sys_node* sys_kernel_node();
errno_t sys_dir_create(struct sys_node* parent, const char* name, mode_t mode, void* priv, struct sys_node** out);
errno_t sys_attr_create(struct sys_node* parent, const struct sys_attr* attr, void* priv, struct sys_node** out);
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

errno_t sys_chardev_lookup(dev_t dev, struct chardev** out);
errno_t sys_blockdev_lookup(dev_t dev, struct blockdev** out);
errno_t sys_devnum_alloc_anon(dev_t* out);
void sys_devnum_free_anon(dev_t dev);

INIT_EXTERN(sysfs_stage);
