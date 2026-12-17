// SPDX-License-Identifier: BSD-3-Clause

#pragma once

#include <core/atomic.h>
#include <core/errno.h>
#include <core/initgraph.h>
#include <core/radix.h>
#include <core/refcount.h>
#include <core/tailq.h>
#include <core/vec.h>
#include <dev/char/chardev.h>
#include <fs/poll.h>
#include <mem/vmo.h>
#include <sync/mutex.h>
#include <stddef.h>
#include <stdint.h>
#include <zinnia/drm.h>

enum drm_mode_object_type : uint32_t;

enum drm_mode_prop_flags : uint32_t;

enum drm_mode_flags : uint32_t;

enum drm_mode_type : uint32_t;

enum drm_plane_type : uint32_t;

enum drm_connector_status : uint32_t {
    DRM_CONNECTOR_CONNECTED = DRM_MODE_CONNECTED,
    DRM_CONNECTOR_DISCONNECTED = DRM_MODE_DISCONNECTED,
    DRM_CONNECTOR_UNKNOWN = DRM_MODE_UNKNOWNCONNECTION,
};

enum drm_connector_type : uint32_t {
    DRM_CONNECTOR_UNKNOWN_TYPE = DRM_MODE_CONNECTOR_Unknown,
    DRM_CONNECTOR_VGA = DRM_MODE_CONNECTOR_VGA,
    DRM_CONNECTOR_DVII = DRM_MODE_CONNECTOR_DVII,
    DRM_CONNECTOR_DVID = DRM_MODE_CONNECTOR_DVID,
    DRM_CONNECTOR_DVIA = DRM_MODE_CONNECTOR_DVIA,
    DRM_CONNECTOR_COMPOSITE = DRM_MODE_CONNECTOR_Composite,
    DRM_CONNECTOR_SVIDEO = DRM_MODE_CONNECTOR_SVIDEO,
    DRM_CONNECTOR_LVDS = DRM_MODE_CONNECTOR_LVDS,
    DRM_CONNECTOR_COMPONENT = DRM_MODE_CONNECTOR_Component,
    DRM_CONNECTOR_DIN9PIN = DRM_MODE_CONNECTOR_9PinDIN,
    DRM_CONNECTOR_DISPLAYPORT = DRM_MODE_CONNECTOR_DisplayPort,
    DRM_CONNECTOR_HDMIA = DRM_MODE_CONNECTOR_HDMIA,
    DRM_CONNECTOR_HDMIB = DRM_MODE_CONNECTOR_HDMIB,
    DRM_CONNECTOR_TV = DRM_MODE_CONNECTOR_TV,
    DRM_CONNECTOR_EDP = DRM_MODE_CONNECTOR_eDP,
    DRM_CONNECTOR_VIRTUAL = DRM_MODE_CONNECTOR_VIRTUAL,
    DRM_CONNECTOR_DSI = DRM_MODE_CONNECTOR_DSI,
    DRM_CONNECTOR_DPI = DRM_MODE_CONNECTOR_DPI,
    DRM_CONNECTOR_WRITEBACK = DRM_MODE_CONNECTOR_WRITEBACK,
    DRM_CONNECTOR_SPI = DRM_MODE_CONNECTOR_SPI,
    DRM_CONNECTOR_USB = DRM_MODE_CONNECTOR_USB,
    DRM_CONNECTOR_TYPE_COUNT,
};

struct drm_device;
struct drm_file;
struct drm_gem_object;

struct drm_mode_object {
    struct drm_device* dev;
    uint32_t id;
    enum drm_mode_object_type type;
    struct refcount rc;
    void (*free_cb)(struct drm_mode_object* obj);
};

enum drm_property_kind {
    DRM_PROP_KIND_ENUM,
    DRM_PROP_KIND_RANGE,
    DRM_PROP_KIND_SIGNED_RANGE,
    DRM_PROP_KIND_OBJECT,
    DRM_PROP_KIND_BLOB,
};

struct drm_prop_enum_entry {
    uint64_t value;
    const char* name;
};

struct drm_property {
    struct drm_mode_object base;
    const char* name;
    enum drm_mode_prop_flags flags;
    enum drm_property_kind kind;
    union {
        struct {
            const struct drm_prop_enum_entry* entries;
            size_t count;
        } enums;
        struct {
            uint64_t min, max;
        } range;
        struct {
            int64_t min, max;
        } signed_range;
        enum drm_mode_object_type object;
    };
};

struct drm_crtc {
    struct drm_mode_object base;
    uint32_t active;
    uint32_t mode_id;
};

struct drm_encoder {
    struct drm_mode_object base;
    vec(struct drm_crtc*) possible_crtcs;
    struct drm_crtc* active_crtc;
};

struct drm_connector {
    struct drm_mode_object base;
    enum drm_connector_status state;
    enum drm_connector_type connector_type;
    uint32_t connector_type_id;
    vec(struct drm_mode_modeinfo) modes;
    vec(struct drm_encoder*) possible_encoders;
    uint32_t crtc_id;
};

struct drm_framebuffer {
    struct drm_mode_object base;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t offset;
    struct drm_gem_object* bo;
};

struct drm_plane_state {
    struct drm_framebuffer* fb;
    uint32_t crtc_id;
    int32_t crtc_x;
    int32_t crtc_y;
    int32_t hot_x;
    int32_t hot_y;
    uint32_t crtc_w;
    uint32_t crtc_h;
    uint32_t src_x;
    uint32_t src_y;
    uint32_t src_w;
    uint32_t src_h;
};

struct drm_plane {
    struct drm_mode_object base;
    vec(struct drm_crtc*) possible_crtcs;
    enum drm_plane_type plane_type;
    vec(uint32_t) formats;
    struct drm_plane_state state;
};

struct drm_encoder_desc {
    struct drm_crtc* const* possible_crtcs;
    size_t num_possible_crtcs;
    struct drm_crtc* crtc;
};

struct drm_plane_desc {
    enum drm_plane_type type;
    struct drm_crtc* const* possible_crtcs;
    size_t num_possible_crtcs;
    const uint32_t* formats;
    size_t num_formats;
};

struct drm_connector_desc {
    enum drm_connector_type type;
    enum drm_connector_status status;
    const struct drm_mode_modeinfo* modes;
    size_t num_modes;
    struct drm_encoder* const* possible_encoders;
    size_t num_possible_encoders;
};

struct drm_framebuffer_desc {
    struct drm_gem_object* bo;
    uint32_t width;
    uint32_t height;
    uint32_t format;
    uint32_t pitch;
};

struct drm_simple_pipe_desc {
    enum drm_connector_type connector_type;
    const struct drm_mode_modeinfo* modes;
    size_t num_modes;
    const uint32_t* formats;
    size_t num_formats;
    const uint32_t* cursor_formats;
    size_t num_cursor_formats;
};

struct drm_simple_pipe {
    struct drm_crtc* crtc;
    struct drm_encoder* encoder;
    struct drm_plane* primary;
    struct drm_plane* cursor;
    struct drm_connector* connector;
};

struct drm_gem_funcs {
    void (*free)(struct drm_gem_object* obj);
};

struct drm_gem_object {
    struct refcount rc;
    struct drm_device* dev;
    size_t size;
    struct vmo* vmo;
    uint32_t name;
    uint64_t offset;
    size_t handle_count;
    const struct drm_gem_funcs* funcs;
};

struct drm_driver {
    const char* name;
    const char* desc;
    const char* date;
    int32_t major;
    int32_t minor;
    int32_t patchlevel;

    // Creates a dumb buffer. Uses shmem if not set.
    errno_t (*create_dumb)(
        struct drm_file* file,
        uint32_t width,
        uint32_t height,
        uint32_t bpp,
        struct drm_gem_object** out_bo,
        uint32_t* out_pitch
    );

    // Creates a framebuffer. Uses `drm_framebuffer_create` as a fallback if not set.
    errno_t (*create_fb)(struct drm_file* file, const struct drm_framebuffer_desc* desc, struct drm_framebuffer** out);

    // Puts the current plane states on the screen.
    void (*commit)(struct drm_device* dev);

    errno_t (*open)(struct drm_file* file);

    void (*postclose)(struct drm_file* file);

    // Handles an ioctl in the driver range.
    errno_t (*ioctl)(struct drm_file* file, uint32_t request, uintptr_t arg, uintptr_t* out_result);

    errno_t (*import_bo)(struct drm_file* file, struct drm_gem_object* bo);
};

struct sys_node;

struct drm_device {
    const struct drm_driver* driver;
    void* priv;
    mutex_t lock;

    struct radix_tree objects;

    vec(struct drm_crtc*) crtcs;
    vec(struct drm_encoder*) encoders;
    vec(struct drm_connector*) connectors;
    vec(struct drm_plane*) planes;
    vec(struct drm_framebuffer*) framebuffers;

    struct radix_tree offsets;
    uint64_t next_offset_page;
    struct radix_tree names;
    uint32_t next_name;
    _Atomic(uint32_t) connector_type_ids[DRM_CONNECTOR_TYPE_COUNT];

    struct {
        struct drm_property* type;
        struct drm_property* fb_id;
        struct drm_property* crtc_id;
        struct drm_property* src_x;
        struct drm_property* src_y;
        struct drm_property* src_w;
        struct drm_property* src_h;
        struct drm_property* crtc_x;
        struct drm_property* crtc_y;
        struct drm_property* crtc_w;
        struct drm_property* crtc_h;
        struct drm_property* mode_id;
        struct drm_property* active;
    } props;

    _Atomic(uint32_t) next_id;
    uint32_t index;
    struct chardev card;
    struct chardev render;
    struct sys_node* parent;
    size_t open_count;
    bool console_suspended;
};

struct drm_pending_event;

struct drm_file {
    struct drm_device* dev;
    bool render;
    mutex_t lock;
    struct radix_tree handles;
    uint32_t next_handle;
    vec(struct drm_framebuffer*) framebuffers;
    uint32_t active_crtc_id;
    struct drm_framebuffer* active_fb;
    tailq_head(struct drm_pending_event) events;
    size_t event_space;
    struct poll_event read_event;
    _Atomic(uint32_t) flip_sequence;
    _Atomic(bool) atomic_cap;
    _Atomic(bool) universal_planes_cap;
    bool cursor_used;
    // Private driver data.
    void* driver_priv;
};

// Allocates a device for `driver`.
errno_t drm_dev_alloc(const struct drm_driver* driver, void* priv, struct drm_device** out);
// Frees an unregistered device and every mode object on it.
void drm_dev_free(struct drm_device* dev);
// Publishes the card and render nodes of `dev`.
errno_t drm_dev_register(struct drm_device* dev);

errno_t drm_crtc_create(struct drm_device* dev, struct drm_crtc** out);
errno_t drm_encoder_create(struct drm_device* dev, const struct drm_encoder_desc* desc, struct drm_encoder** out);
errno_t drm_plane_create(struct drm_device* dev, const struct drm_plane_desc* desc, struct drm_plane** out);
errno_t drm_connector_create(struct drm_device* dev, const struct drm_connector_desc* desc, struct drm_connector** out);

// Creates one CRTC with an encoder, a primary plane, a connector and an optional cursor plane.
errno_t drm_simple_pipe_create(
    struct drm_device* dev,
    const struct drm_simple_pipe_desc* desc,
    struct drm_simple_pipe* out
);

// Copies the current state of `plane` into `out` and takes a reference to its framebuffer.
void drm_plane_state_get(struct drm_plane* plane, struct drm_plane_state* out);
// Drops the framebuffer reference taken by `drm_plane_state_get`.
void drm_plane_state_put(struct drm_plane_state* state);

// Creates a framebuffer that shows the buffer in `desc`.
errno_t drm_framebuffer_create(
    struct drm_device* dev,
    const struct drm_framebuffer_desc* desc,
    struct drm_framebuffer** out
);
void drm_framebuffer_ref(struct drm_framebuffer* fb);
void drm_framebuffer_unref(struct drm_framebuffer* fb);

// Initializes a buffer object, allocated by a driver and backed by `vmo`.
errno_t drm_gem_object_init(
    struct drm_device* dev,
    struct drm_gem_object* obj,
    const struct drm_gem_funcs* funcs,
    size_t size,
    struct vmo* vmo
);
// Creates a buffer object backed by anonymous memory.
errno_t drm_gem_shmem_create(struct drm_device* dev, size_t size, struct drm_gem_object** out);
void drm_gem_object_ref(struct drm_gem_object* obj);
void drm_gem_object_unref(struct drm_gem_object* obj);

void drm_mode_object_ref(struct drm_mode_object* obj);
void drm_mode_object_unref(struct drm_mode_object* obj);
// Returns a new reference to the object with this id and type, or null.
struct drm_mode_object* drm_mode_object_find(struct drm_device* dev, uint32_t id, enum drm_mode_object_type type);
struct drm_mode_modeinfo drm_mode_synthesize_preferred(uint32_t width, uint32_t height);
extern const struct drm_mode_modeinfo drm_dmt_modes[88];

INIT_EXTERN(drm_stage);
