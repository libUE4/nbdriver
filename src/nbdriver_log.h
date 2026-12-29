/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef NBDRIVER_LOG_H
#define NBDRIVER_LOG_H

#include <linux/kernel.h>
#include <linux/ratelimit.h>

/*
 * 加载失败时要能从 dmesg 直接读出「哪一步、哪个符号、什么错误」。
 * 统一前缀便于 grep：nbdriver: stage=... 。
 */
#define nbd_err(fmt, ...) \
	pr_err_ratelimited("nbdriver: " fmt, ##__VA_ARGS__)
#define nbd_warn(fmt, ...) \
	pr_warn_ratelimited("nbdriver: " fmt, ##__VA_ARGS__)
/* Release build: type-check INFO messages without emitting or evaluating them.
 * Keep rate-limited warnings and errors for real failures. */
#define nbd_info(fmt, ...) \
	no_printk(KERN_INFO "nbdriver: " fmt, ##__VA_ARGS__)

/* 解析失败只报一次，避免同一符号刷屏。 */
void nbdriver_log_missing_once(const char *stage, const char *symbol, int error);

#endif /* NBDRIVER_LOG_H */
