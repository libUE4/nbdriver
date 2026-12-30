// SPDX-License-Identifier: GPL-2.0-only
/* MSM-Render style scene store and draw command transport. */
#include <linux/errno.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include "nbdriver_abi.h"
#include "nbdriver_draw.h"
#include "nbdriver_draw_backend.h"
#include "nbdriver_log.h"

unsigned int nbdriver_draw_width = 1264;
unsigned int nbdriver_draw_height = 2780;
static bool nbdriver_draw_scanout;
module_param_named(draw_width, nbdriver_draw_width, uint, 0400);
module_param_named(draw_height, nbdriver_draw_height, uint, 0400);
module_param_named(draw_scanout, nbdriver_draw_scanout, bool, 0400);

static DEFINE_MUTEX(draw_lock);
static DEFINE_MUTEX(draw_client_lock);
static struct nbdriver_draw_image *front;
static bool enabled, ready;
static u64 published, accepted, submitted, rejected;
static struct nbdriver_draw_info draw_info = {
	.abi = NBDRIVER_DRAW_ABI_VERSION,
	.backend = NBDRIVER_DRAW_BACKEND_NONE,
	.max_commands = NBDRIVER_DRAW_MAX_COMMANDS,
	.max_packet = NBDRIVER_DRAW_MAX_PACKET,
};

static void draw_image_release(struct kref *ref)
{
	struct nbdriver_draw_image *image = container_of(ref, struct nbdriver_draw_image, refs);
	kvfree(image->pixels);
	kfree(image);
}

struct nbdriver_draw_image *nbdriver_draw_scene_get(bool *on)
{
	struct nbdriver_draw_image *image;
	mutex_lock(&draw_lock);
	image = front;
	*on = enabled;
	if (image)
		kref_get(&image->refs);
	mutex_unlock(&draw_lock);
	return image;
}

void nbdriver_draw_scene_put(struct nbdriver_draw_image *image)
{
	if (image)
		kref_put(&image->refs, draw_image_release);
}

void nbdriver_draw_scene_accepted(u64 sequence)
{
	mutex_lock(&draw_lock);
	accepted = sequence;
	draw_info.accepted = accepted;
	mutex_unlock(&draw_lock);
}

static void draw_hide(void)
{
	mutex_lock(&draw_lock);
	enabled = false;
	draw_info.enabled = 0;
	mutex_unlock(&draw_lock);
	nbdriver_draw_refresh_wake();
}

long nbdriver_draw_ioctl(unsigned int command, unsigned long argument)
{
	if (command == NBDRIVER_IOC_DRAW_INFO) {
		struct nbdriver_draw_info info;
		mutex_lock(&draw_lock);
		info = draw_info;
		info.width = nbdriver_draw_width;
		info.height = nbdriver_draw_height;
		info.published = published;
		info.accepted = accepted;
		info.submitted = submitted;
		info.rejected = rejected;
		mutex_unlock(&draw_lock);
		return copy_to_user((void __user *)argument, &info, sizeof(info)) ? -EFAULT : 0;
	}
	if (command == NBDRIVER_IOC_DRAW_HIDE) {
		if (!READ_ONCE(ready))
			return -EAGAIN;
		draw_hide();
		return 0;
	}
	if (command != NBDRIVER_IOC_DRAW_SUBMIT)
		return -ENOTTY;
	if (!READ_ONCE(ready))
		return -EAGAIN;
	{
		struct nbdriver_draw_packet header;
		u8 *packet;
		struct nbdriver_draw_image *image = NULL, *old;
		struct nbdriver_draw_canvas canvas;
		bool on;
		int ret;
		if (copy_from_user(&header, (void __user *)argument, sizeof(header)))
			return -EFAULT;
		if (header.bytes < sizeof(header) || header.bytes > NBDRIVER_DRAW_MAX_PACKET)
			return -EINVAL;
		packet = kvmalloc(header.bytes, GFP_KERNEL);
		if (!packet)
			return -ENOMEM;
		if (copy_from_user(packet, (void __user *)argument, header.bytes)) {
			kvfree(packet);
			return -EFAULT;
		}
		ret = nbdriver_draw_validate(packet, header.bytes);
		if (ret)
			goto out_packet;
		mutex_lock(&draw_client_lock);
		image = kzalloc(sizeof(*image), GFP_KERNEL);
		if (!image) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		kref_init(&image->refs);
		image->pixels = kvzalloc((size_t)nbdriver_draw_width * nbdriver_draw_height * 4,
					 GFP_KERNEL);
		if (!image->pixels) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		if (!(header.flags & NBDRIVER_DRAW_CLEAR)) {
			old = nbdriver_draw_scene_get(&on);
			if (old)
				memcpy(image->pixels, old->pixels,
				       (size_t)nbdriver_draw_width * nbdriver_draw_height * 4);
			nbdriver_draw_scene_put(old);
		}
		canvas = (struct nbdriver_draw_canvas){
			.pixels = image->pixels,
			.width = nbdriver_draw_width,
			.height = nbdriver_draw_height,
			.stride = nbdriver_draw_width,
		};
		ret = nbdriver_draw_render(&canvas, packet, NULL, NULL);
		if (ret)
			goto out_unlock;
		mutex_lock(&draw_lock);
		old = front;
		image->sequence = ++published;
		front = image;
		enabled = true;
		draw_info.enabled = 1;
		draw_info.published = published;
		draw_info.backend = NBDRIVER_DRAW_BACKEND_SCANOUT;
		mutex_unlock(&draw_lock);
		image = NULL;
		nbdriver_draw_scene_put(old);
		nbdriver_draw_refresh_wake();
		mutex_lock(&draw_lock);
		submitted++;
		draw_info.submitted = submitted;
		draw_info.last_error = 0;
		mutex_unlock(&draw_lock);
out_unlock:
		nbdriver_draw_scene_put(image);
		mutex_unlock(&draw_client_lock);
out_packet:
		if (ret) {
			mutex_lock(&draw_lock);
			rejected++;
			draw_info.rejected = rejected;
			draw_info.last_error = ret;
			mutex_unlock(&draw_lock);
		}
		kvfree(packet);
		return ret ? ret : (int)header.bytes;
	}
}

int nbdriver_draw_init(void)
{
	int ret = 0;
	if (!nbdriver_draw_width || nbdriver_draw_width > 1440 ||
	    !nbdriver_draw_height || nbdriver_draw_height > 3200)
		return -EINVAL;
	mutex_lock(&draw_lock);
	draw_info.attached = 1;
	draw_info.width = nbdriver_draw_width;
	draw_info.height = nbdriver_draw_height;
	draw_info.backend = NBDRIVER_DRAW_BACKEND_NONE;
	draw_info.blocked = 1;
	draw_info.last_error = -EOPNOTSUPP;
	mutex_unlock(&draw_lock);
	if (nbdriver_draw_scanout) {
		ret = nbdriver_draw_backend_init();
		if (ret) {
			nbd_warn("stage=draw_backend status=blocked error=%d\n", ret);
			return 0;
		}
		mutex_lock(&draw_lock);
		draw_info.backend = NBDRIVER_DRAW_BACKEND_SCANOUT;
		draw_info.blocked = 0;
		draw_info.last_error = 0;
		mutex_unlock(&draw_lock);
	}
	WRITE_ONCE(ready, true);
	nbd_info("stage=draw_init scanout=%u backend=%u width=%u height=%u\n",
		 nbdriver_draw_scanout, draw_info.backend, nbdriver_draw_width, nbdriver_draw_height);
	return 0;
}

void nbdriver_draw_exit(void)
{
	WRITE_ONCE(ready, false);
	nbdriver_draw_backend_exit();
	draw_hide();
	mutex_lock(&draw_lock);
	draw_info.attached = 0;
	draw_info.enabled = 0;
	mutex_unlock(&draw_lock);
	nbdriver_draw_scene_put(front);
	front = NULL;
}
