// SPDX-License-Identifier: BSD-2-Clause
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <mach/kmod.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void basebandStaticInit(void) __asm__("__GLOBAL__sub_I_coachz_baseband.cpp");

extern "C" int zijin_baseband_register(void);
extern "C" int zijin_baseband_register(void)
{
    static bool registered;
    if (registered) return 1;
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return 0;
    basebandStaticInit();
    OSReturn status = OSMetaClass::postModLoad(handle);
    IOLog("zijin baseband: class registration %#x\n", status);
    registered = status == kOSReturnSuccess;
    return registered;
}
