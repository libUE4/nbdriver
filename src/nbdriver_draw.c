// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bounded draw transport. It intentionally does not touch DRM or
 * SurfaceFlinger. This first step gives userspace a stable, validated frame
 * ABI while the device-specific scanout backend is still absent.
 */
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include "nbdriver_abi.h"
#include "nbdriver_draw.h"

static DEFINE_MUTEX(draw_lock);
static struct nbdriver_draw_info draw_info = {
	.abi = NBDRIVER_DRAW_ABI_VERSION,
	.backend = NBDRIVER_DRAW_BACKEND_NONE,
	.max_commands = NBDRIVER_DRAW_MAX_COMMANDS,
	.max_packet = NBDRIVER_DRAW_MAX_PACKET,
};

static int draw_validate(const u8 *packet, u32 bytes)
{
	const struct nbdriver_draw_packet *header = (const void *)packet;
	u32 i;
	if (bytes < sizeof(*header) || bytes > NBDRIVER_DRAW_MAX_PACKET ||
	    header->magic != NBDRIVER_DRAW_MAGIC ||
	    header->version != NBDRIVER_DRAW_ABI_VERSION ||
	    header->bytes != bytes || header->commands > NBDRIVER_DRAW_MAX_COMMANDS ||
	    header->reserved[0] || header->reserved[1] || header->reserved[2])
		return -EINVAL;
	if (sizeof(*header) + (u64)header->commands * sizeof(struct nbdriver_draw_command) > bytes)
		return -EINVAL;
	for (i = 0; i < header->commands; ++i) {
		const struct nbdriver_draw_command *command =
			(const void *)(packet + sizeof(*header) +
					sizeof(*command) * i);
		if (command->reserved[0] || command->reserved[1])
			return -EINVAL;
		switch (command->op) {
		case NBDRIVER_DRAW_LINE:
			if (!command->thickness || command->thickness > 32)
				return -EINVAL;
			break;
		case NBDRIVER_DRAW_RECT:
			if (!command->thickness || command->thickness > 32 ||
			    command->x2 < 1 || command->y2 < 1)
				return -EINVAL;
			break;
		case NBDRIVER_DRAW_FILL:
			if (command->x2 < 1 || command->y2 < 1)
				return -EINVAL;
			break;
		case NBDRIVER_DRAW_TEXT:
			if (!command->scale || command->scale > 8 ||
			    !command->text_bytes ||
			    command->text_offset < sizeof(*header) ||
			    command->text_offset > bytes ||
			    command->text_bytes > bytes - command->text_offset)
				return -EINVAL;
			break;
		default:
			return -EINVAL;
		}
	}
	return 0;
}

long nbdriver_draw_ioctl(unsigned int command, unsigned long argument)
{
	if (command == NBDRIVER_IOC_DRAW_INFO) {
		struct nbdriver_draw_info info;
		mutex_lock(&draw_lock);
		info = draw_info;
		mutex_unlock(&draw_lock);
		return copy_to_user((void __user *)argument, &info, sizeof(info)) ?
			-EFAULT : 0;
	}
	if (command == NBDRIVER_IOC_DRAW_HIDE) {
		mutex_lock(&draw_lock);
		draw_info.enabled = 0;
		mutex_unlock(&draw_lock);
		return 0;
	}
	if (command == NBDRIVER_IOC_DRAW_SUBMIT) {
		struct nbdriver_draw_packet header;
		u8 *packet;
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
		ret = draw_validate(packet, header.bytes);
		kvfree(packet);
		mutex_lock(&draw_lock);
		if (ret) {
			draw_info.rejected++;
			draw_info.last_error = ret;
		} else {
			draw_info.submitted++;
			/* No scanout backend is installed yet: never claim presentation. */
			draw_info.last_error = -EOPNOTSUPP;
		}
		mutex_unlock(&draw_lock);
		return ret ? ret : -EOPNOTSUPP;
	}
	return -ENOTTY;
}

int nbdriver_draw_init(void)
{
	mutex_lock(&draw_lock);
	draw_info.attached = 1;
	draw_info.blocked = 1;
	draw_info.last_error = -EOPNOTSUPP;
	mutex_unlock(&draw_lock);
	return 0;
}

void nbdriver_draw_exit(void)
{
	mutex_lock(&draw_lock);
	draw_info.attached = 0;
	draw_info.enabled = 0;
	mutex_unlock(&draw_lock);
}
