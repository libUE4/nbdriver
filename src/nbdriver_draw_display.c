// SPDX-License-Identifier: GPL-2.0-only
/* Driver-state backend: no process discovery, DRM file or display ioctl. */
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_blend.h>
#include <drm/drm_device.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_property.h>
#include <drm/drm_drv.h>
#include <uapi/drm/msm_drm.h>
#include "nbdriver_draw_backend.h"

#define SLOT_COUNT 3
struct buffer
{
    struct drm_framebuffer *fb;
    u64 sequence;
    u32 pitch;
};
static struct buffer buffers[SLOT_COUNT];
static DEFINE_MUTEX(display_lock);
static struct drm_device *display;
static bool installed, blocked, visible;
static u64 calls, commits, failures, observed;
static int last_error;
static const char *phase = "waiting";
static struct drm_plane *selected;
static struct drm_crtc *target_crtc;
enum
{
    ZPOS,
    ALPHA,
    BLEND,
    SCALER,
    MULTIRECT,
    PROPERTY_COUNT
};
static const char *const names[PROPERTY_COUNT] = {"zpos", "alpha", "blend_op", "scaler_v2",
                                                  "multirect_mode"};
static struct drm_property *properties[PROPERTY_COUNT];
static u64 initial[PROPERTY_COUNT], desired[PROPERTY_COUNT];

static void error(int ret)
{
    last_error = ret;
    if (ret != -EDEADLK && ret != -EAGAIN && ret != -EBUSY && ret != -EHOSTDOWN && ret != -ENOSPC)
    {
        failures++;
        blocked = true;
        pr_warn_ratelimited("msmr: phase=%s error=%d\n", phase, ret);
    }
}
static bool own_fb(struct drm_framebuffer *fb)
{
    unsigned int i;
    if (!fb)
    {
        return false;
    }
    for (i = 0; i < SLOT_COUNT; i++)
    {
        if (buffers[i].fb == fb)
        {
            return true;
        }
    }
    return false;
}
static int enum_value(struct drm_property *p, const char *name, u64 *value)
{
    struct drm_property_enum *e;
    list_for_each_entry (e, &p->enum_list, head)
    {
        if (!strcmp(e->name, name))
        {
            *value = e->value;
            return 0;
        }
    }
    return -ENOENT;
}
static int set_value(struct drm_plane *plane, struct drm_plane_state *ps, struct drm_property *p,
                     u64 value)
{
    if (p == plane->zpos_property)
    {
        ps->zpos = value;
        return 0;
    }
    if (p == plane->alpha_property)
    {
        ps->alpha = value;
        return 0;
    }
    if (p == plane->blend_mode_property)
    {
        ps->pixel_blend_mode = value;
        return 0;
    }
    return plane->funcs->atomic_set_property
               ? plane->funcs->atomic_set_property(plane, ps, p, value)
               : -EOPNOTSUPP;
}
static int get_value(struct drm_plane *plane, struct drm_plane_state *ps, struct drm_property *p,
                     u64 *value)
{
    if (p == plane->zpos_property)
    {
        *value = ps->zpos;
        return 0;
    }
    if (p == plane->alpha_property)
    {
        *value = ps->alpha;
        return 0;
    }
    if (p == plane->blend_mode_property)
    {
        *value = ps->pixel_blend_mode;
        return 0;
    }
    return plane->funcs->atomic_get_property
               ? plane->funcs->atomic_get_property(plane, ps, p, value)
               : -EOPNOTSUPP;
}
static int capture_properties(struct drm_plane *plane, struct drm_plane_state *ps)
{
    unsigned int i, j;
    int ret;
    memset(properties, 0, sizeof(properties));
    memset(initial, 0, sizeof(initial));
    memset(desired, 0, sizeof(desired));
    for (i = 0; i < plane->base.properties->count; i++)
    {
        struct drm_property *p = plane->base.properties->properties[i];
        if (!strcmp(p->name, "primary_smart_plane_id"))
        {
            return -EOPNOTSUPP;
        }
        for (j = 0; j < PROPERTY_COUNT; j++)
        {
            if (strcmp(p->name, names[j]) && !(j == BLEND && !strcmp(p->name, "pixel blend mode")))
            {
                continue;
            }
            if (p->flags & DRM_MODE_PROP_IMMUTABLE)
            {
                return -EOPNOTSUPP;
            }
            properties[j] = p;
            /* Old scaler value is a stale userspace pointer, never replay it. */
            if (j != SCALER)
            {
                ret = get_value(plane, ps, p, &initial[j]);
                if (ret)
                {
                    return ret;
                }
            }
        }
    }
    if (!properties[ZPOS] || !properties[ALPHA] || !properties[BLEND])
    {
        return -ENOENT;
    }
    if (properties[ZPOS]->num_values < 2 || properties[ZPOS]->values[0] > 10 ||
        properties[ZPOS]->values[1] < 10)
    {
        return -ERANGE;
    }
    desired[ZPOS] = 10;
    if (properties[ALPHA]->num_values < 2)
    {
        return -ERANGE;
    }
    desired[ALPHA] = properties[ALPHA]->values[1];
    ret = enum_value(properties[BLEND],
                     properties[BLEND] == plane->blend_mode_property ? "Pre-multiplied"
                                                                     : "premultiplied",
                     &desired[BLEND]);
    if (ret)
    {
        return ret;
    }
    if (properties[MULTIRECT])
    {
        return enum_value(properties[MULTIRECT], "none", &desired[MULTIRECT]);
    }
    return 0;
}
static int choose_plane(struct drm_device *dev, struct drm_atomic_state *state)
{
    struct drm_crtc *crtc;
    struct drm_crtc_state *cs;
    struct drm_plane *plane;
    struct drm_plane_state *ps;
    unsigned int j;
    int i, ret;
    target_crtc = NULL;
    for_each_new_crtc_in_state (state, crtc, cs, i)
    {
        if (cs->active && cs->mode.hdisplay >= nbdriver_draw_width && cs->mode.vdisplay >= nbdriver_draw_height)
        {
            target_crtc = crtc;
            break;
        }
    }
    if (!target_crtc)
    {
        return -EAGAIN;
    }
    drm_for_each_plane (plane, dev)
    {
        bool format = false;
        if (!(plane->possible_crtcs & drm_crtc_mask(target_crtc)))
        {
            continue;
        }
        /* Never take over a plane included by the caller. */
        if (drm_atomic_get_new_plane_state(state, plane))
        {
            continue;
        }
        for (j = 0; j < plane->format_count; j++)
        {
            if (plane->format_types[j] == DRM_FORMAT_ARGB8888)
            {
                format = true;
            }
        }
        if (!format)
        {
            continue;
        }
        /* Inspect under the transaction's ww lock before adding a new plane state. */
        ret = drm_modeset_lock(&plane->mutex, state->acquire_ctx);
        if (ret)
        {
            return ret;
        }
        ps = plane->state;
        if (!ps)
        {
            continue;
        }
        if (ps->crtc || ps->fb)
        {
            continue;
        }
        ret = capture_properties(plane, ps);
        if (ret)
        {
            continue;
        }
        ps = drm_atomic_get_plane_state(state, plane);
        if (IS_ERR(ps))
        {
            return PTR_ERR(ps);
        }
        selected = plane;
        return 0;
    }
    return -ENOSPC;
}
static int acquire_buffer(struct drm_device *dev, struct nbdriver_draw_image *image, struct buffer **out)
{
    struct buffer *b;
    struct drm_gem_object *gem;
    struct drm_mode_fb_cmd2 cmd = {
        .width = nbdriver_draw_width, .height = nbdriver_draw_height, .pixel_format = DRM_FORMAT_ARGB8888};
    struct drm_gem_object *bos[4] = {0};
    void *map;
    u32 i, y;
    int ret;
    for (i = 0; i < SLOT_COUNT; i++)
    {
        if (buffers[i].fb && buffers[i].sequence == image->sequence)
        {
            *out = &buffers[i];
            return 0;
        }
    }
    for (i = 0; i < SLOT_COUNT; i++)
    {
        if (!buffers[i].fb || drm_framebuffer_read_refcount(buffers[i].fb) == 1)
        {
            break;
        }
    }
    if (i == SLOT_COUNT)
    {
        return -EAGAIN;
    }
    b = &buffers[i];
    if (!b->fb)
    {
        b->pitch = ALIGN(nbdriver_draw_width * 4, 256);
        cmd.pitches[0] = b->pitch;
        gem = nbdriver_draw_vendor.gem_new(dev, PAGE_ALIGN((size_t)b->pitch * nbdriver_draw_height),
                                  MSM_BO_SCANOUT | MSM_BO_WC);
        if (IS_ERR(gem))
        {
            return PTR_ERR(gem);
        }
        if (!gem)
        {
            return -ENOMEM;
        }
        bos[0] = gem;
        /* Vendor fb_init consumes the GEM reference only on success. */
        b->fb = nbdriver_draw_vendor.fb_init(dev, &cmd, bos);
        if (IS_ERR(b->fb))
        {
            ret = PTR_ERR(b->fb);
            b->fb = NULL;
            drm_gem_object_put(gem);
            return ret;
        }
    }
    map = nbdriver_draw_vendor.get_vaddr(b->fb->obj[0]);
    if (IS_ERR(map))
    {
        return PTR_ERR(map);
    }
    if (!map)
    {
        return -ENOMEM;
    }
    memset(map, 0, (size_t)b->pitch * nbdriver_draw_height);
    for (y = 0; y < nbdriver_draw_height; y++)
    {
        memcpy((u8 *)map + (size_t)y * b->pitch, image->pixels + (size_t)y * nbdriver_draw_width,
               nbdriver_draw_width * 4);
    }
    wmb();
    nbdriver_draw_vendor.put_vaddr(b->fb->obj[0]);
    b->sequence = image->sequence;
    *out = b;
    return 0;
}
static int reset_plane(struct drm_plane_state *ps)
{
    int ret;
    unsigned int i;
    ret = drm_atomic_set_crtc_for_plane(ps, NULL);
    if (ret)
    {
        return ret;
    }
    drm_atomic_set_fb_for_plane(ps, NULL);
    for (i = 0; i < PROPERTY_COUNT; i++)
    {
        if (properties[i])
        {
            ret = set_value(selected, ps, properties[i], initial[i]);
            if (ret)
            {
                return ret;
            }
        }
    }
    return 0;
}
int nbdriver_draw_driver_check(struct drm_device *dev, struct drm_atomic_state *state)
{
    struct nbdriver_draw_image *image = NULL;
    struct buffer *b;
    struct drm_plane_state *ps;
    struct drm_crtc_state *cs;
    bool on, changed = false, just_selected = false;
    bool autonomous = nbdriver_draw_refresh_is_current();
    unsigned int i;
    int ret = 0, original;
    if (!READ_ONCE(installed) || !state->acquire_ctx || !mutex_trylock(&display_lock))
    {
        return autonomous ? -EAGAIN : nbdriver_draw_original_check(dev, state);
    }
    calls++;
    if (display && display != dev)
    {
        goto passthrough;
    }
    /* Learn the device on ordinary system traffic even before a scene exists. */
    if (!display)
    {
        display = dev;
        drm_dev_get(dev);
        nbdriver_draw_refresh_wake();
    }
    image = nbdriver_draw_scene_get(&on);
    if (image && observed != image->sequence)
    {
        observed = image->sequence;
        blocked = false;
        last_error = 0;
    }
    if ((!on || !image || blocked) && !selected)
    {
        if (autonomous)
        {
            ret = -ENODATA;
            goto autonomous_done;
        }
        goto passthrough;
    }
    if (!selected)
    {
        phase = "choose_plane";
        ret = choose_plane(dev, state);
        if (ret)
        {
            goto preparation_failed;
        }
        just_selected = true;
    }
    ps = drm_atomic_get_new_plane_state(state, selected);
    if (ps)
    {
        /* If caller supplies its own buffer, leave its complete state untouched. */
        if (ps->fb && !own_fb(ps->fb))
        {
            selected = NULL;
            target_crtc = NULL;
            goto passthrough;
        }
        if (!ps->fb && !just_selected && !autonomous)
        {
            selected = NULL;
            target_crtc = NULL;
            goto passthrough;
        }
    }
    else
    {
        ps = drm_atomic_get_plane_state(state, selected);
        if (IS_ERR(ps))
        {
            ret = PTR_ERR(ps);
            goto preparation_failed;
        }
        if (ps->fb && !own_fb(ps->fb))
        {
            selected = NULL;
            target_crtc = NULL;
            goto passthrough;
        }
    }
    cs = drm_atomic_get_crtc_state(state, target_crtc);
    if (IS_ERR(cs))
    {
        ret = PTR_ERR(cs);
        goto preparation_failed;
    }
    if (!on || !image || blocked || !cs->active || cs->mode.hdisplay < nbdriver_draw_width ||
        cs->mode.vdisplay < nbdriver_draw_height)
    {
        if (own_fb(ps->fb))
        {
            phase = "clear";
            ret = reset_plane(ps);
            changed = !ret;
        }
        goto prepared;
    }
    phase = "buffer";
    ret = acquire_buffer(dev, image, &b);
    if (ret)
    {
        goto preparation_failed;
    }
    if (autonomous && selected->state && selected->state->fb == b->fb && ps->fb == b->fb)
    {
        nbdriver_draw_scene_accepted(image->sequence);
        ret = -EALREADY;
        goto autonomous_done;
    }
    phase = "plane_state";
    ret = drm_atomic_set_crtc_for_plane(ps, target_crtc);
    if (ret)
    {
        goto preparation_failed;
    }
    drm_atomic_set_fb_for_plane(ps, b->fb);
    ps->crtc_x = 0;
    ps->crtc_y = 0;
    ps->crtc_w = nbdriver_draw_width;
    ps->crtc_h = nbdriver_draw_height;
    ps->src_x = 0;
    ps->src_y = 0;
    ps->src_w = nbdriver_draw_width << 16;
    ps->src_h = nbdriver_draw_height << 16;
    ps->rotation = DRM_MODE_ROTATE_0;
    for (i = 0; i < PROPERTY_COUNT; i++)
    {
        if (properties[i])
        {
            ret = set_value(selected, ps, properties[i], desired[i]);
            if (ret)
            {
                goto preparation_failed;
            }
        }
    }
    changed = true;
prepared:
    if (ret)
    {
        goto preparation_failed;
    }
    if (autonomous && !changed)
    {
        ret = -ENODATA;
        goto autonomous_done;
    }
    phase = changed ? "driver_check" : "pass";
    original = nbdriver_draw_original_check(dev, state);
    if (original && changed)
    {
        error(original);
    }
    nbdriver_draw_scene_put(image);
    mutex_unlock(&display_lock);
    return original;
preparation_failed:
    if (ret == -EDEADLK)
    {
        /* Preserve DRM's normal wound/wait backoff protocol. */
        nbdriver_draw_scene_put(image);
        mutex_unlock(&display_lock);
        return ret;
    }
    if (ret == -EAGAIN || ret == -ENOSPC)
    {
        last_error = ret;
        if (autonomous)
        {
            goto autonomous_done;
        }
        goto passthrough;
    }
    error(ret);
    nbdriver_draw_scene_put(image);
    mutex_unlock(&display_lock);
    return ret;
autonomous_done:
    nbdriver_draw_scene_put(image);
    mutex_unlock(&display_lock);
    return ret;
passthrough:
    nbdriver_draw_scene_put(image);
    mutex_unlock(&display_lock);
    return autonomous ? -EAGAIN : nbdriver_draw_original_check(dev, state);
}
int nbdriver_draw_driver_commit(struct drm_device *dev, struct drm_atomic_state *state, bool nonblock)
{
    struct drm_plane *plane;
    struct drm_plane_state *ps, *old_ps;
    u64 sequence = 0;
    bool was_ours = false;
    int i, j, ret;
    if (READ_ONCE(installed) && mutex_trylock(&display_lock))
    {
        if (dev == display)
        {
            for_each_oldnew_plane_in_state (state, plane, old_ps, ps, i)
            {
                for (j = 0; j < SLOT_COUNT; j++)
                {
                    if (ps->fb && ps->fb == buffers[j].fb)
                    {
                        sequence = buffers[j].sequence;
                    }
                }
                if (selected == plane || own_fb(old_ps->fb))
                {
                    was_ours = true;
                }
            }
        }
        mutex_unlock(&display_lock);
    }
    /* The vendor may consume/release state: never dereference it after this call. */
    ret = nbdriver_draw_original_commit(dev, state, nonblock);
    if (mutex_trylock(&display_lock))
    {
        if (dev == display && (sequence || was_ours))
        {
            if (!ret)
            {
                commits++;
                visible = !!sequence;
                if (sequence)
                {
                    nbdriver_draw_scene_accepted(sequence);
                }
                else if (!nbdriver_draw_refresh_is_current())
                {
                    /* A system transition removed our plane; retry once resources return. */
                    nbdriver_draw_refresh_wake();
                }
            }
            else
            {
                error(ret);
            }
        }
        mutex_unlock(&display_lock);
    }
    return ret;
}
void nbdriver_draw_display_info(struct nbdriver_draw_info *info)
{
    mutex_lock(&display_lock);
    info->backend = 2;
    info->attached = installed;
    info->visible = visible;
    info->blocked = blocked;
    info->last_error = last_error;
    info->plane = selected ? selected->base.id : 0;
    info->commits = commits;
    info->failures = failures;
    mutex_unlock(&display_lock);
}
struct drm_device *nbdriver_draw_display_get_device(void)
{
    struct drm_device *dev;
    mutex_lock(&display_lock);
    dev = installed ? display : NULL;
    if (dev)
    {
        drm_dev_get(dev);
    }
    mutex_unlock(&display_lock);
    return dev;
}
struct drm_crtc *nbdriver_draw_display_get_crtc(void)
{
    /* Caller holds the device's modeset locks; never invert those with display_lock. */
    return READ_ONCE(target_crtc);
}
int nbdriver_draw_display_init(void)
{
    int ret = nbdriver_draw_refresh_start();
    if (ret)
    {
        return ret;
    }
    ret = nbdriver_draw_inline_install();
    if (ret < 0)
    {
        nbdriver_draw_refresh_stop();
        return ret;
    }
    if (ret > 0)
    {
        blocked = true;
        last_error = -EIO;
        nbdriver_draw_refresh_stop();
        return 0;
    }
    WRITE_ONCE(installed, true);
    pr_info("msmr: direct MSM hooks and active refresh thread installed\n");
    return 0;
}
void nbdriver_draw_display_exit(void)
{
    nbdriver_draw_refresh_stop();
}
