// SPDX-License-Identifier: GPL-2.0-only
#include "nbdriver_draw_backend.h"

int nbdriver_draw_backend_init(void)
{
	return nbdriver_draw_display_init();
}

void nbdriver_draw_backend_exit(void)
{
	nbdriver_draw_display_exit();
}

void nbdriver_draw_backend_info(struct nbdriver_draw_info *info)
{
	if (info)
		nbdriver_draw_display_info(info);
}
