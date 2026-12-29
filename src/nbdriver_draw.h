/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_DRAW_H
#define NBDRIVER_DRAW_H
#include <linux/types.h>
long nbdriver_draw_ioctl(unsigned int command, unsigned long argument);
int nbdriver_draw_init(void);
void nbdriver_draw_exit(void);
#endif
