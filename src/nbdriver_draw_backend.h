/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_DRAW_BACKEND_H
#define NBDRIVER_DRAW_BACKEND_H

#include <linux/types.h>
#include <linux/kref.h>
#include <drm/drm_atomic.h>
#include <drm/drm_device.h>
#include <drm/drm_gem.h>
#include <drm/drm_framebuffer.h>
#include "nbdriver_abi.h"
#include "nbdriver_cfi.h"

struct nbdriver_draw_image {
	struct kref refs;
	u64 sequence;
	u32 *pixels;
};

struct nbdriver_draw_canvas {
	unsigned int *pixels;
	unsigned int width, height, stride;
};

typedef const struct nbdriver_draw_glyph *(*nbdriver_draw_glyph_lookup)(void *, unsigned int);

int nbdriver_draw_validate(const void *packet, unsigned int bytes);
int nbdriver_draw_render(struct nbdriver_draw_canvas *canvas, const void *packet,
			 nbdriver_draw_glyph_lookup lookup, void *context);

extern unsigned int nbdriver_draw_width, nbdriver_draw_height;
struct nbdriver_draw_image *nbdriver_draw_scene_get(bool *enabled);
void nbdriver_draw_scene_put(struct nbdriver_draw_image *image);
void nbdriver_draw_scene_accepted(u64 sequence);

struct nbdriver_draw_vendor_api {
	struct drm_gem_object *(*gem_new)(struct drm_device *, uint32_t, uint32_t);
	void *(*get_vaddr)(struct drm_gem_object *);
	void (*put_vaddr)(struct drm_gem_object *);
	struct drm_framebuffer *(*fb_init)(struct drm_device *, const struct drm_mode_fb_cmd2 *,
					       struct drm_gem_object **);
};
struct nbdriver_draw_refresh_info {
	u64 requested, handled, attempts, commits, retries, noops;
	u32 target_hz, running;
	s32 last_error;
	u32 reserved;
};
extern struct nbdriver_draw_vendor_api nbdriver_draw_vendor;

int nbdriver_draw_backend_init(void);
void nbdriver_draw_backend_exit(void);
void nbdriver_draw_backend_info(struct nbdriver_draw_info *info);
int nbdriver_draw_display_init(void);
void nbdriver_draw_display_exit(void);
void nbdriver_draw_display_info(struct nbdriver_draw_info *info);
struct drm_device *nbdriver_draw_display_get_device(void);
struct drm_crtc *nbdriver_draw_display_get_crtc(void);
void nbdriver_draw_refresh_wake(void);
bool nbdriver_draw_refresh_is_current(void);
void nbdriver_draw_refresh_get_info(struct nbdriver_draw_refresh_info *info);
int nbdriver_draw_refresh_start(void);
void nbdriver_draw_refresh_stop(void);

int nbdriver_draw_driver_check(struct drm_device *dev, struct drm_atomic_state *state);
int nbdriver_draw_driver_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
int nbdriver_draw_original_check(struct drm_device *dev, struct drm_atomic_state *state);
int nbdriver_draw_original_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock);
int nbdriver_draw_inline_install(void);
void nbdriver_draw_inline_exit(void);

#endif
