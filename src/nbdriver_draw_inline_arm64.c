// SPDX-License-Identifier: GPL-2.0-only
#include <linux/module.h>
#include <linux/kprobes.h>
#include <linux/cpu.h>
#include <linux/uaccess.h>
#include "nbdriver_draw_backend.h"
#include "nbdriver_draw_inline_plan.h"
#include "nbdriver_ksym.h"

struct nbdriver_draw_vendor_api nbdriver_draw_vendor;
static struct module *vendor_owner;
static int (*draw_copy_from_kernel_nofault)(void *dst, const void *src, size_t size);
noinline notrace int nbdriver_draw_original_check(struct drm_device *dev, struct drm_atomic_state *state)
{
    register unsigned long x0 asm("x0") = (unsigned long)dev;
    register unsigned long x1 asm("x1") = (unsigned long)state;
    asm volatile(".rept 32\n\tnop\n\t.endr\n" : "+r"(x0) : "r"(x1) : "memory");
    return x0;
}
noinline notrace int nbdriver_draw_original_commit(struct drm_device *dev, struct drm_atomic_state *state,
                                          bool nonblock)
{
    register unsigned long x0 asm("x0") = (unsigned long)dev;
    register unsigned long x1 asm("x1") = (unsigned long)state;
    register unsigned long x2 asm("x2") = nonblock;
    asm volatile(".rept 32\n\tnop\n\t.endr\n" : "+r"(x0) : "r"(x1), "r"(x2) : "memory");
    return x0;
}
struct patch
{
    void *target, *stub;
    u32 original, branch, back;
};
static int prepare(struct patch *p, void *target, void *replacement, void *stub)
{
    u32 first, type, stub_type;
    int ret;
    if (!draw_copy_from_kernel_nofault || draw_copy_from_kernel_nofault(&first, target, 4))
    {
        return -EFAULT;
    }
    if (IS_ENABLED(CONFIG_CFI_CLANG))
    {
        if (!draw_copy_from_kernel_nofault ||
            draw_copy_from_kernel_nofault(&type, (u8 *)target - 4, 4) ||
            draw_copy_from_kernel_nofault(&stub_type, (u8 *)stub - 4, 4))
        {
            return -EFAULT;
        }
        if (type != stub_type)
        {
            return -EPROTO;
        }
    }
    if (nbdriver_draw_is_bti(first))
    {
        target = (u8 *)target + 4;
    }
    if (draw_copy_from_kernel_nofault(&first, target, 4))
    {
        return -EFAULT;
    }
    if (!nbdriver_draw_relocatable_entry(first))
    {
        return -EOPNOTSUPP;
    }
    p->target = target;
    p->stub = stub;
    p->original = first;
    ret = nbdriver_draw_branch((unsigned long)target, (unsigned long)replacement, &p->branch);
    if (ret)
    {
        return ret;
    }
    return nbdriver_draw_branch((unsigned long)stub + 8, (unsigned long)target + 4, &p->back);
}
int nbdriver_draw_inline_install(void)
{
    struct kprobe probe = {.symbol_name = "kallsyms_lookup_name"};
    unsigned long (*lookup)(const char *);
    struct module *(*address_owner)(unsigned long);
    int (*patch_text)(void *[], u32[], int);
    struct patch p[2];
    void *targets[2], *addresses[6];
    u32 words[6];
    int ret, i;
    ret = register_kprobe(&probe);
    if (ret)
    {
        return ret;
    }
    lookup = (void *)probe.addr;
    unregister_kprobe(&probe);
    draw_copy_from_kernel_nofault = (void *)nbdriver_ksym_lookup_optional("copy_from_kernel_nofault");
    if (!draw_copy_from_kernel_nofault)
        return -ENOENT;
    targets[0] = (void *)lookup("msm_atomic_check");
    targets[1] = (void *)lookup("msm_atomic_commit");
    address_owner = (void *)lookup("__module_address");
    patch_text = (void *)lookup("aarch64_insn_patch_text");
    if (!targets[0] || !targets[1] || !address_owner || !patch_text)
    {
        return -ENOENT;
    }
    /* Pin the actual loaded driver, not an image at a hard-coded address. */
    preempt_disable();
    vendor_owner = address_owner((unsigned long)targets[0]);
    if (!vendor_owner || strcmp(module_name(vendor_owner), "msm_drm") ||
        address_owner((unsigned long)targets[1]) != vendor_owner || !try_module_get(vendor_owner))
    {
        preempt_enable();
        vendor_owner = NULL;
        return -ENODEV;
    }
    preempt_enable();
    nbdriver_draw_vendor.gem_new = (void *)lookup("msm_gem_new");
    nbdriver_draw_vendor.get_vaddr = (void *)lookup("msm_gem_get_vaddr");
    nbdriver_draw_vendor.put_vaddr = (void *)lookup("msm_gem_put_vaddr");
    nbdriver_draw_vendor.fb_init = (void *)lookup("msm_framebuffer_init");
    if (!nbdriver_draw_vendor.gem_new || !nbdriver_draw_vendor.get_vaddr || !nbdriver_draw_vendor.put_vaddr ||
        !nbdriver_draw_vendor.fb_init)
    {
        ret = -ENOENT;
        goto fail;
    }
    preempt_disable();
    ret = (address_owner((unsigned long)nbdriver_draw_vendor.gem_new) == vendor_owner &&
           address_owner((unsigned long)nbdriver_draw_vendor.get_vaddr) == vendor_owner &&
           address_owner((unsigned long)nbdriver_draw_vendor.put_vaddr) == vendor_owner &&
           address_owner((unsigned long)nbdriver_draw_vendor.fb_init) == vendor_owner)
              ? 0
              : -EXDEV;
    preempt_enable();
    if (ret)
    {
        goto fail;
    }
    ret = prepare(&p[0], targets[0], nbdriver_draw_driver_check, nbdriver_draw_original_check);
    if (ret)
    {
        goto fail;
    }
    ret = prepare(&p[1], targets[1], nbdriver_draw_driver_commit, nbdriver_draw_original_commit);
    if (ret)
    {
        goto fail;
    }
    for (i = 0; i < 2; i++)
    {
        addresses[3 * i] = p[i].stub;
        words[3 * i] = 0xd503245f;
        addresses[3 * i + 1] = (u8 *)p[i].stub + 4;
        words[3 * i + 1] = p[i].original;
        addresses[3 * i + 2] = (u8 *)p[i].stub + 8;
        words[3 * i + 2] = p[i].back;
    }
    cpus_read_lock();
    ret = patch_text(addresses, words, 6);
    cpus_read_unlock();
    if (ret)
    {
        goto fail;
    }
    for (i = 0; i < 2; i++)
    {
        addresses[i] = p[i].target;
        words[i] = p[i].branch;
    }
    /* Both module and driver remain resident after any entry publication attempt. */
    __module_get(THIS_MODULE);
    cpus_read_lock();
    ret = patch_text(addresses, words, 2);
    cpus_read_unlock();
    if (ret)
    {
        pr_err("nbdriver_draw: driver entry patch failed %d; resident pass-through retained\n", ret);
    }
    return ret ? 1 : 0;
fail:
    module_put(vendor_owner);
    vendor_owner = NULL;
    pr_err("nbdriver_draw: driver hook preflight failed %d\n", ret);
    return ret;
}
