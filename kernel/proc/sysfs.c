// SPDX-License-Identifier: BSD-3-Clause

#include <core/atomic.h>
#include <core/errno.h>
#include <core/init.h>
#include <core/initgraph.h>
#include <core/print.h>
#include <core/tailq.h>
#include <core/utils.h>
#include <fs/sysfs.h>
#include <fs/vfs.h>
#include <mem/vma.h>
#include <proc/private.h>
#include <proc/process.h>
#include <proc/sched.h>
#include <sync/mutex.h>
#include <sync/spin.h>
#include <stdcountof.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <zinnia/limits.h>

static struct sys_node* proc_sys;

static errno_t pid_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_i32(buf, ((struct process*)sys_node_priv(attr))->pid);
}

static errno_t ppid_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_i32(buf, process_parent_pid(sys_node_priv(attr)));
}

// The arg is the offset of the group or session ID inside the process.
static errno_t session_id_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    const uint8_t* proc = sys_node_priv(attr);
    // Job control changes these under the session lock, not the process lock.
    mutex_lock(&session_lock);
    const pid_t value = *(const pid_t*)(proc + sys_node_arg(attr));
    mutex_unlock(&session_lock);

    return sys_put_i32(buf, value);
}

// The arg is the offset of the ID inside the process identity.
static errno_t ident_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    uint32_t value;

    mutex_lock(&proc->lock);
    memcpy(&value, (const uint8_t*)&proc->identity + sys_node_arg(attr), sizeof(value));
    mutex_unlock(&proc->lock);

    return sys_put_u32(buf, value);
}

static errno_t umask_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    mutex_lock(&proc->lock);
    const mode_t mask = proc->umask;
    mutex_unlock(&proc->lock);
    return sys_put_u32(buf, mask);
}

static errno_t nice_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_i8(buf, ((struct process*)sys_node_priv(attr))->nice);
}

static errno_t threads_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    uint64_t threads = 0;
    spin_lock(&proc->tasks_lock);
    for (struct task* task = tailq_first(&proc->tasks); task; task = tailq_next(task, process_link))
        threads++;
    spin_unlock(&proc->tasks_lock);

    return sys_put_u64(buf, threads);
}

static errno_t state_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    // The state changes under the tree lock when the process exits.
    mutex_lock(&tree_lock);
    const bool zombie = proc->state == PROCESS_ZOMBIE;
    mutex_unlock(&tree_lock);

    if (zombie)
        return sys_put_string(buf, out_len, "zombie");
    if (atomic_load(&proc->signals.stopped, ATOMIC_ACQUIRE))
        return sys_put_string(buf, out_len, "stopped");
    return sys_put_string(buf, out_len, "running");
}

static errno_t exit_status_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    mutex_lock(&tree_lock);
    const int status = proc->exit_status;
    mutex_unlock(&tree_lock);
    return sys_put_i32(buf, status);
}

static errno_t name_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    mutex_lock(&proc->lock);
    errno_t status = sys_put_string(buf, out_len, proc->name);
    mutex_unlock(&proc->lock);
    return status;
}

// The arg is the offset of the path inside the process.
static errno_t path_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);

    mutex_lock(&proc->lock);
    const struct vfs_path* src = (const struct vfs_path*)((const uint8_t*)proc + sys_node_arg(attr));
    // Kernel threads might not have a root or cwd and read back empty.
    const bool valid = src->mount != nullptr;
    struct vfs_path path = valid ? vfs_path_clone(*src) : (struct vfs_path){};
    mutex_unlock(&proc->lock);

    if (!valid) {
        *out_len = 0;
        return 0;
    }

    size_t len;
    // The path is our own reference now and needs no process lock to walk.
    errno_t status = vfs_path_absolute(path, nullptr, buf, *out_len, &len);
    vfs_path_drop(path);
    if (status)
        return status;
    *out_len = len;
    return 0;
}

static errno_t cmdline_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    mutex_lock(&proc->lock);
    const size_t len = MIN(proc->cmdline_len, *out_len);
    memcpy(buf, proc->cmdline, len);
    mutex_unlock(&proc->lock);
    *out_len = len;
    return 0;
}

// The arg says whether we want the user time or the system time.
static errno_t time_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    uint64_t utime, stime;
    process_times(sys_node_priv(attr), &utime, &stime);
    return sys_put_u64(buf, sys_node_arg(attr) ? utime : stime);
}

static errno_t start_time_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    return sys_put_u64(buf, ((struct process*)sys_node_priv(attr))->start_ns);
}

// The arg says whether we want the resident or the virtual size.
static errno_t mem_get(struct sys_node* attr, uint64_t index, size_t count, void* buf, size_t* out_len) {
    struct process* proc = sys_node_priv(attr);
    mutex_lock(&proc->lock);
    // Kernel processes share the kernel address space and report zero for it.
    struct vma* space = proc->space != &kernel_vma ? proc->space : nullptr;
    if (space)
        vma_ref(space);
    mutex_unlock(&proc->lock);

    uint64_t value = 0;
    if (space) {
        value = sys_node_arg(attr) ? vma_resident_size(space) : vma_virtual_size(space);
        vma_unref(space);
    }
    return sys_put_u64(buf, value);
}

static const struct sys_attr proc_attrs[] = {
    SYS_ATTR("pid", int32_t, 0444, pid_get),
    SYS_ATTR("ppid", int32_t, 0444, ppid_get),
    SYS_ATTR("pgid", int32_t, 0444, session_id_get, offsetof(struct process, pgid)),
    SYS_ATTR("sid", int32_t, 0444, session_id_get, offsetof(struct process, sid)),
    SYS_ATTR("uid", uint32_t, 0444, ident_get, offsetof(struct ident, uid)),
    SYS_ATTR("euid", uint32_t, 0444, ident_get, offsetof(struct ident, euid)),
    SYS_ATTR("gid", uint32_t, 0444, ident_get, offsetof(struct ident, gid)),
    SYS_ATTR("egid", uint32_t, 0444, ident_get, offsetof(struct ident, egid)),
    SYS_ATTR("umask", uint32_t, 0444, umask_get),
    SYS_ATTR("nice", int8_t, 0444, nice_get),
    SYS_ATTR("threads", uint64_t, 0444, threads_get),
    SYS_ATTR_STRING("state", 16, 0444, state_get),
    SYS_ATTR("exit_status", int32_t, 0444, exit_status_get),
    SYS_ATTR_STRING("name", PROCESS_NAME_MAX, 0444, name_get),
    SYS_ATTR_STRING("cwd", __PATH_MAX, 0400, path_get, offsetof(struct process, cwd)),
    SYS_ATTR_STRING("root", __PATH_MAX, 0400, path_get, offsetof(struct process, root)),
    SYS_ATTR_STRING("cmdline", PROCESS_CMDLINE_MAX, 0444, cmdline_get),
    SYS_ATTR("utime", uint64_t, 0444, time_get, true),
    SYS_ATTR("stime", uint64_t, 0444, time_get, false),
    SYS_ATTR("start_time", uint64_t, 0444, start_time_get),
    SYS_ATTR("rss", uint64_t, 0444, mem_get, true),
    SYS_ATTR("vsize", uint64_t, 0444, mem_get, false),
};

static errno_t exe_read(struct sys_node* link, char* buf, size_t size, size_t* out_len) {
    struct process* proc = sys_node_priv(link);

    mutex_lock(&proc->lock);
    // Kernel processes never ran an executable.
    const bool valid = proc->exe.mount != nullptr;
    struct vfs_path exe = valid ? vfs_path_clone(proc->exe) : (struct vfs_path){};
    mutex_unlock(&proc->lock);
    if (!valid)
        return ENOENT;

    errno_t status = vfs_path_absolute(exe, nullptr, buf, size, out_len);
    vfs_path_drop(exe);
    return status;
}

static errno_t self_read(struct sys_node* link, char* buf, size_t size, size_t* out_len) {
    const size_t len = ksnprintf(buf, size, "%d", process_current()->pid);
    if (len >= size)
        return ENAMETOOLONG;
    *out_len = len;
    return 0;
}

static const struct sys_link_ops exe_link_ops = {.read = exe_read};
static const struct sys_link_ops self_link_ops = {.read = self_read};

static void process_sys_release(void* priv) {
    process_unref(priv);
}

void process_sys_add(struct process* proc) {
    // This can run before sysfs is up, and the init hook adds the kernel process later.
    if (!proc_sys)
        return;

    char name[16];
    ksnprintf(name, sizeof(name), "%d", proc->pid);
    errno_t status = sys_dir_create(proc_sys, name, 0555, proc, &proc->sys);
    if (status) {
        log_warn("process: Unable to create /sys/proc/%d (%i)\n", proc->pid, status);
        return;
    }

    // Readers can hold the directory open after the process is gone.
    process_ref(proc);
    sys_node_set_release(proc->sys, process_sys_release);
    status = sys_attrs_create(proc->sys, proc_attrs, countof(proc_attrs), proc);
    if (!status)
        status = sys_symlink_create(proc->sys, "exe", &exe_link_ops, proc, nullptr);

    struct sys_node* tasks = nullptr;
    if (!status)
        status = sys_dir_create(proc->sys, "tasks", 0555, nullptr, &tasks);
    if (status) {
        log_warn("process: Unable to fill /sys/proc/%d (%i)\n", proc->pid, status);
        return;
    }

    // Tasks created before this directory existed get their nodes now.
    task_sys_publish(proc, tasks);
}

[[__init]]
static void process_sysfs_init(struct boot_info* info) {
    errno_t status = sys_subsystem_create("proc", &proc_sys);
    if (!status)
        status = sys_symlink_create(proc_sys, "self", &self_link_ops, nullptr, nullptr);
    if (status) {
        log_warn("process: Unable to create /sys/proc (%i)\n", status);
        return;
    }

    // The kernel process existed long before sysfs.
    process_sys_add(process_kernel());
}

INIT_TASK(process_sys_stage, "lib.process.sys", process_sysfs_init);
INIT_DEPENDS(process_sys_stage, sysfs_stage);
