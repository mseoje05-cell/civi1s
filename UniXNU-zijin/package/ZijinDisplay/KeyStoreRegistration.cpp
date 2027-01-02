// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void keyStoreStaticInit(void) __asm__("__GLOBAL__sub_I_NativeKeyStoreEvents.cpp");
extern "C" IOService *native_keyevents_allocate(void);
static IOService *keyService;
static bool attempted;
static uint32_t calls;

// The identity that keys software wrapping: the board's unique chip id.
extern "C" size_t native_aks_device_id(uint8_t *out, size_t capacity) {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    OSData *id = chosen ? OSDynamicCast(OSData, chosen->getProperty("unique-chip-id")) : nullptr;
    size_t bytes = id && id->getLength() >= 8 && id->getLength() <= capacity ? id->getLength() : 0;
    if (bytes) {
        bcopy(id->getBytesNoCopy(), out, bytes);
    }
    OSSafeReleaseNULL(chosen);
    return bytes;
}

extern "C" bool native_aks_state_enabled(void) {
    unsigned enabled = 0;
    return PE_parse_boot_argn("sheng-aks", &enabled, sizeof(enabled)) && enabled == 1;
}

extern "C" uint32_t native_aks_lock_state(void) {
    return 3;
}

extern "C" void native_keyevents_open_refused(void) {
    IOLog("zijin key state: open refused\n");
}

extern "C" void native_aks_opened(void) {
    IOLog("zijin key state: client opened\n");
}

extern "C" void native_aks_call(uint32_t selector, int32_t result) {
    if (calls++ < 32) {
        IOLog("zijin key state: selector=%u result=%x\n", selector, result);
    }
}

extern "C" void t733_keystore_start(void) {
    unsigned enabled = 0;
    if (attempted || !PE_parse_boot_argn("offline-key-events", &enabled, sizeof(enabled)) ||
        enabled != 1 || !native_aks_state_enabled()) {
        return;
    }
    attempted = true;

    const OSSymbol *name = OSSymbol::withCString("AppleKeyStore");
    bool exists = name && OSMetaClass::getMetaClassWithName(name);
    OSSafeReleaseNULL(name);
    if (exists) {
        IOLog("zijin key state: original service class already present\n");
        return;
    }
    IOService *provider = IOService::getResourceService();
    void *handle = provider ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!handle) {
        return;
    }
    keyStoreStaticInit();
    OSReturn status = OSMetaClass::postModLoad(handle);
    if (status) {
        IOLog("zijin key state: class registration failed %x\n", status);
        return;
    }

    IOService *service = native_keyevents_allocate();
    bool attached = service && service->init() && service->attach(provider);
    bool started = attached && service->start(provider);
    if (!started) {
        if (attached) {
            service->detach(provider);
        }
        OSSafeReleaseNULL(service);
        IOLog("zijin key state: service start failed\n");
        return;
    }
    keyService = service;
    IOLog("zijin key state: service ready\n");
}
