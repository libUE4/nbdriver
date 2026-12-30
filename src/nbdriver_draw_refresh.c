// SPDX-License-Identifier: GPL-2.0-only
#include <linux/atomic.h>
#include <linux/freezer.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/wait.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_uapi.h>
#include <drm/drm_connector.h>
#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_modeset_lock.h>
#include <drm/drm_property.h>
#include "nbdriver_draw_backend.h"
#include "nbdriver_draw_refresh_policy.h"

static unsigned int refresh_hz = 120;
module_param(refresh_hz, uint, 0400);
static DECLARE_WAIT_QUEUE_HEAD(refresh_wait);
static struct task_struct *refresh_thread;
static atomic64_t requested = ATOMIC64_INIT(0);
static atomic64_t handled = ATOMIC64_INIT(0);
static atomic64_t attempts = ATOMIC64_INIT(0);
static atomic64_t commits = ATOMIC64_INIT(0);
static atomic64_t retries = ATOMIC64_INIT(0);
static atomic64_t noops = ATOMIC64_INIT(0);
static int last_error;

bool nbdriver_draw_refresh_is_current(void)
{
    return current == READ_ONCE(refresh_thread);
}

void nbdriver_draw_refresh_wake(void)
{
    atomic64_inc(&requested);
    wake_up(&refresh_wait);
}

/* Fresh autonomous transactions use full damage, not a copied partial ROI.
 * Zero means "clear ROI" in the inspected vendor implementation. No old
 * userspace property addresses or output-fence requests are replayed. */
static int prepare_crtc(struct drm_atomic_state *state, struct drm_crtc *crtc)
{
    struct drm_crtc_state *cs;
    struct drm_connector *connector;
    struct drm_connector_list_iter iter;
    unsigned int i;
    int ret = 0;
    cs = drm_atomic_get_crtc_state(state, crtc);
    if (IS_ERR(cs))
    {
        return PTR_ERR(cs);
    }
    for (i = 0; i < crtc->base.properties->count; i++)
    {
        struct drm_property *p = crtc->base.properties->properties[i];
        if (!strcmp(p->name, "sde_drm_roi_v1"))
        {
            if (!crtc->funcs->atomic_set_property)
            {
                return -EOPNOTSUPP;
            }
            ret = crtc->funcs->atomic_set_property(crtc, cs, p, 0);
            if (ret)
            {
                return ret;
            }
        }
    }
    drm_connector_list_iter_begin(state->dev, &iter);
    drm_for_each_connector_iter (connector, &iter)
    {
        struct drm_connector_state *connection;
        if (!connector->state || connector->state->crtc != crtc)
        {
            continue;
        }
        connection = drm_atomic_get_connector_state(state, connector);
        if (IS_ERR(connection))
        {
            ret = PTR_ERR(connection);
            break;
        }
        for (i = 0; i < connector->base.properties->count; i++)
        {
            struct drm_property *p = connector->base.properties->properties[i];
            if (!strcmp(p->name, "LP"))
            {
                u64 power;
                if (!connector->funcs->atomic_get_property)
                {
                    ret = -EOPNOTSUPP;
                    break;
                }
                ret = connector->funcs->atomic_get_property(connector, connection, p, &power);
                if (!ret && power != 0)
                {
                    ret = -EHOSTDOWN;
                }
            }
            else if (!strcmp(p->name, "sde_drm_roi_v1"))
            {
                ret = connector->funcs->atomic_set_property
                          ? connector->funcs->atomic_set_property(connector, connection, p, 0)
                          : -EOPNOTSUPP;
            }
            if (ret)
            {
                break;
            }
        }
        if (ret)
        {
            break;
        }
    }
    drm_connector_list_iter_end(&iter);
    return ret;
}

static int refresh_once(void)
{
    struct drm_device *dev = nbdriver_draw_display_get_device();
    struct drm_modeset_acquire_ctx context;
    struct drm_atomic_state *state;
    struct drm_crtc *crtc, *preferred;
    int ret, index;
    unsigned int backoffs = 0;
    if (!dev)
    {
        return -EAGAIN;
    }
    if (!drm_dev_enter(dev, &index))
    {
        drm_dev_put(dev);
        return -ENODEV;
    }
    drm_modeset_acquire_init(&context, DRM_MODESET_ACQUIRE_INTERRUPTIBLE);
    state = drm_atomic_state_alloc(dev);
    if (!state)
    {
        ret = -ENOMEM;
        goto out_context;
    }
    state->acquire_ctx = &context;
    state->allow_modeset = false;
retry:
    state->allow_modeset = false;
    ret = drm_modeset_lock_all_ctx(dev, &context);
    if (ret)
    {
        goto finish;
    }
    preferred = nbdriver_draw_display_get_crtc();
    ret = -EHOSTDOWN;
    drm_for_each_crtc (crtc, dev)
    {
        if (preferred && preferred != crtc)
        {
            continue;
        }
        if (!crtc->state || !crtc->state->active || !crtc->state->enable ||
            crtc->state->mode.hdisplay < nbdriver_draw_width || crtc->state->mode.vdisplay < nbdriver_draw_height)
        {
            continue;
        }
        ret = prepare_crtc(state, crtc);
        break;
    }
    if (!ret)
    {
        /* Blocking kernel commit: one in flight, normal check and completion.
         * Both hooks recognize this thread; no second injection or recursion. */
        ret = drm_atomic_commit(state);
    }
finish:
    if (ret == -EDEADLK && ++backoffs <= 4 && !kthread_should_stop())
    {
        drm_atomic_state_clear(state);
        ret = drm_modeset_backoff(&context);
        if (!ret)
        {
            goto retry;
        }
    }
    drm_atomic_state_put(state);
out_context:
    drm_modeset_drop_locks(&context);
    drm_modeset_acquire_fini(&context);
    drm_dev_exit(index);
    drm_dev_put(dev);
    return ret;
}

static int refresh_main(void *unused)
{
    u64 deadline = 0;
    set_freezable();
    while (!kthread_should_stop())
    {
        u64 generation, now, started;
        int ret;
        ret = wait_event_freezable(refresh_wait,
                                   kthread_should_stop() ||
                                       atomic64_read(&requested) != atomic64_read(&handled));
        if (kthread_should_stop())
        {
            break;
        }
        if (ret)
        {
            continue;
        }
        now = ktime_get_ns();
        if (now < deadline)
        {
            wait_event_interruptible_hrtimeout(refresh_wait, kthread_should_stop(),
                                               ns_to_ktime(deadline - now));
        }
        if (kthread_should_stop())
        {
            break;
        }
        if (try_to_freeze())
        {
            continue;
        }
        generation = atomic64_read(&requested);
        started = ktime_get_ns();
        atomic64_inc(&attempts);
        ret = refresh_once();
        WRITE_ONCE(last_error, nbdriver_draw_refresh_noop(ret) ? 0 : ret);
        if (!ret)
        {
            atomic64_inc(&commits);
        }
        else if (nbdriver_draw_refresh_noop(ret))
        {
            atomic64_inc(&noops);
        }
        if (nbdriver_draw_refresh_retryable(ret))
        {
            atomic64_inc(&retries);
        }
        else
        {
            /* A newer publication during this attempt remains pending. */
            atomic64_set(&handled, generation);
        }
        deadline = max(started + nbdriver_draw_refresh_delay(ret, refresh_hz), ktime_get_ns());
    }
    return 0;
}

int nbdriver_draw_refresh_start(void)
{
    if (!refresh_hz || refresh_hz > 240)
    {
        return -EINVAL;
    }
    refresh_thread = kthread_create(refresh_main, NULL, "nbdriver_draw_refresh");
    if (IS_ERR(refresh_thread))
    {
        int ret = PTR_ERR(refresh_thread);
        refresh_thread = NULL;
        return ret;
    }
    wake_up_process(refresh_thread);
    return 0;
}

void nbdriver_draw_refresh_stop(void)
{
    if (refresh_thread)
    {
        kthread_stop(refresh_thread);
        refresh_thread = NULL;
    }
}

void nbdriver_draw_refresh_get_info(struct nbdriver_draw_refresh_info *info)
{
    info->requested = atomic64_read(&requested);
    info->handled = atomic64_read(&handled);
    info->attempts = atomic64_read(&attempts);
    info->commits = atomic64_read(&commits);
    info->retries = atomic64_read(&retries);
    info->noops = atomic64_read(&noops);
    info->target_hz = refresh_hz;
    info->running = !!READ_ONCE(refresh_thread);
    info->last_error = READ_ONCE(last_error);
}
