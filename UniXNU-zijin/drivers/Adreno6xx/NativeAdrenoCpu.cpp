/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoMemory.h"
#include <kern/cpu_data.h>
#include <vm/vm_map.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <pexpert/pexpert.h>
extern "C" boolean_t pmap_valid_page(ppnum_t pn);
extern "C" unsigned int pmap_cache_attributes(ppnum_t pn);
/* The board diagnostic ABI retains these zero-valued counters. */
extern "C" {volatile uint64_t native_adreno_cache_stats[5];}
extern "C" {volatile uint64_t native_adreno_reassert_ticks;}

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{
    if(!out)return kIOReturnBadArgument;
    *out={};
    disable_preemption();
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(out->tcr));
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(out->ttbr0));
    __asm__ volatile("mrs %0, ttbr1_el1" : "=r"(out->ttbr1));
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(out->sctlr));
    out->kernel_page_bytes=page_size;
    out->kernel_map_page_bytes=vm_map_page_size(kernel_map);
    enable_preemption();
    /* The CPU's pages are of 4 or of 16 KiB (TCR_EL1.TG0 and TG1 say it in different codes); the GPU's stay of 4 KiB. */
    const bool native=out->kernel_page_bytes==PAGE_SIZE && out->kernel_map_page_bytes==PAGE_SIZE &&
        ((out->tcr>>14)&3)==(PAGE_SIZE==4096?0u:2u) && ((out->tcr>>30)&3)==(PAGE_SIZE==4096?2u:1u) &&
        (out->sctlr&1) && (out->ttbr1&UINT64_C(0x0000fffffffff000));
    return native?kIOReturnSuccess:kIOReturnUnsupported;
}
NativeAdrenoCpuCacheMode NativeAdrenoQueryPageCacheMode(uint64_t physical)
{
    const uint64_t page=physical>>PAGE_SHIFT;
    if((physical&4095) || page>UINT32_MAX || !pmap_valid_page((ppnum_t)page)) {
        return NativeAdrenoCpuCacheMode::Unknown;
    }

    const unsigned attribute=pmap_cache_attributes((ppnum_t)page)&VM_WIMG_MASK;
    switch(attribute) {
        case VM_WIMG_COPYBACK:
        case VM_WIMG_INNERWBACK:
        case VM_WIMG_WTHRU:
            return NativeAdrenoCpuCacheMode::Cached;
        case VM_WIMG_WCOMB:
            return NativeAdrenoCpuCacheMode::NormalUncached;
        case VM_WIMG_RT: {
            static int managed_rt_normal=-1;
            if(managed_rt_normal<0) {
                int v=0;
                PE_parse_boot_argn("t733-managed-rt-normal",&v,sizeof(v));
                managed_rt_normal=(v==1);
            }
            if(managed_rt_normal) {
                return NativeAdrenoCpuCacheMode::NormalUncached;
            }
            return NativeAdrenoCpuCacheMode::Unknown;
        }
        default:
            return NativeAdrenoCpuCacheMode::Unknown;
    }
}
