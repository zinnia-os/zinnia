// SPDX-License-Identifier: BSD-3-Clause

// This file contains a few helpers for basic drivers that don't need complex pipeline setups.

#include <dev/drm/drm.h>

errno_t drm_simple_pipe_create(
    struct drm_device* dev,
    const struct drm_simple_pipe_desc* desc,
    struct drm_simple_pipe* out
) {
    if (desc->num_modes == 0)
        return EINVAL;

    struct drm_simple_pipe pipe = {};
    errno_t status = drm_crtc_create(dev, &pipe.crtc);
    if (status)
        return status;

    const struct drm_encoder_desc encoder = {
        .possible_crtcs = &pipe.crtc,
        .num_possible_crtcs = 1,
        .crtc = pipe.crtc,
    };
    status = drm_encoder_create(dev, &encoder, &pipe.encoder);
    if (status)
        return status;

    const struct drm_plane_desc primary = {
        .type = DRM_PLANE_TYPE_PRIMARY,
        .possible_crtcs = &pipe.crtc,
        .num_possible_crtcs = 1,
        .formats = desc->formats,
        .num_formats = desc->num_formats,
    };
    status = drm_plane_create(dev, &primary, &pipe.primary);
    if (status)
        return status;

    const struct drm_mode_modeinfo* preferred = &desc->modes[0];
    pipe.primary->state.crtc_w = preferred->hdisplay;
    pipe.primary->state.crtc_h = preferred->vdisplay;
    // Source sizes come in 16.16 fixed point.
    pipe.primary->state.src_w = (uint32_t)preferred->hdisplay << 16;
    pipe.primary->state.src_h = (uint32_t)preferred->vdisplay << 16;

    const struct drm_connector_desc connector = {
        .type = desc->connector_type,
        .status = DRM_CONNECTOR_CONNECTED,
        .modes = desc->modes,
        .num_modes = desc->num_modes,
        .possible_encoders = &pipe.encoder,
        .num_possible_encoders = 1,
    };
    status = drm_connector_create(dev, &connector, &pipe.connector);
    if (status)
        return status;

    if (desc->num_cursor_formats) {
        const struct drm_plane_desc cursor = {
            .type = DRM_PLANE_TYPE_CURSOR,
            .possible_crtcs = &pipe.crtc,
            .num_possible_crtcs = 1,
            .formats = desc->cursor_formats,
            .num_formats = desc->num_cursor_formats,
        };
        status = drm_plane_create(dev, &cursor, &pipe.cursor);
        if (status)
            return status;
    }

    *out = pipe;
    return 0;
}
