// SPDX-License-Identifier: BSD-2-Clause-Patent
/* The orientation as iPadOS 17 expects it from an iPad's always-on processor: an IOHIDDevice (usage page 0x20, usage 0x8a) below
 * Apple's IOHIDEventDriver, as ZijinKeysHid.cpp. CoreMotion in backboardd (CLOrientationNotifier) listens to its orientation events,
 * each with the time in a vendor child event, and opens the device through the AppleSPULib plug-in named by IOCFPlugInTypes, user
 * client type 'ashd', to ask for the last orientation. It does not check that the plug-in was there: the properties it needs are set
 * before the device is registered. Found on another board with iOS 27 (UniXNU-fuxi), checked against 21H461's binaries. */
#include "ZijinTouchHidABI.h"
#include "ZijinSensors.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCatalogue.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSUnserialize.h>
#include <mach/kmod.h>

extern "C" {
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void zijin_orientation_static_init(void) __asm__("__GLOBAL__sub_I_ZijinOrientationHid.cpp");
extern kmod_info_t g_kernel_kmod_info;
void proc_selfname(char *buf, int size);
}

namespace {
constexpr UInt32 kSpuClientType = 'ashd';

/* Report 1: seven states, a bit each (0xff0c/0x64 + the UIDeviceOrientation), then the vendor child (0xff15/2): the time, 8 bytes. */
const uint8_t descriptor[] = {
    0x05, 0x20, 0x09, 0x8a, 0xa1, 0x01, 0x85, 0x01,
    0x06, 0x0c, 0xff, 0x19, 0x64, 0x29, 0x6a, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x07, 0x81, 0x02,
    0x75, 0x01, 0x95, 0x01, 0x81, 0x03,
    0x06, 0x00, 0xff, 0x09, 0x23, 0xa1, 0x00, 0x15, 0x00, 0x26, 0xff, 0x00, 0x06, 0x15, 0xff, 0x09, 0x02,
    0x95, 0x08, 0x75, 0x08, 0x81, 0x02, 0xc0, 0xc0,
};

const char personality[] =
    "<array><dict>"
    "<key>IOClass</key><string>IOHIDEventDriver</string>"
    "<key>IOProviderClass</key><string>IOHIDInterface</string>"
    "<key>CFBundleIdentifier</key><string>com.apple.iokit.IOHIDFamily</string>"
    "<key>IOProbeScore</key><integer>6000</integer>"
    "<key>Transport</key><string>SPU</string>"
    "<key>IOPropertyMatch</key><dict><key>Product</key><string>Xiaomi zijin Orientation</string></dict>"
    "<key>DeviceUsagePairs</key><array><dict>"
    "<key>DeviceUsagePage</key><integer>32</integer><key>DeviceUsage</key><integer>138</integer>"
    "</dict></array>"
    "<key>PrimaryUsagePage</key><integer>32</integer><key>PrimaryUsage</key><integer>138</integer>"
    "<key>Built-In</key><true/>"
    "</dict></array>";

const char plugInTypes[] =
    "<dict><key>7ACF5332-1A35-4893-87CB-BA64E1887FAE</key><string>AppleSPU.kext/PlugIns/AppleSPULib.plugin</string></dict>";

IORegistryEntry *findEventDriver(IORegistryEntry *entry, unsigned depth)
{
    if (entry->metaCast("IOHIDEventDriver")) {
        return entry;
    }
    IORegistryEntry *found = nullptr;
    OSIterator *iterator = depth ? entry->getChildIterator(gIOServicePlane) : nullptr;
    while (OSObject *object = iterator && !found ? iterator->getNextObject() : nullptr) {
        IORegistryEntry *child = OSDynamicCast(IORegistryEntry, object);
        found = child ? findEventDriver(child, depth - 1) : nullptr;
    }
    OSSafeReleaseNULL(iterator);
    return found;
}
} // namespace

class ZijinOrientationHid : public IOHIDDevice {
    OSDeclareDefaultStructors(ZijinOrientationHid)
    IOWorkLoop *loop = nullptr;
    uint32_t state = 0;

    static IOReturn deliver(OSObject *owner, void *input, void *, void *, void *)
    {
        ZijinOrientationHid *self = OSDynamicCast(ZijinOrientationHid, owner);
        if (!self || !findEventDriver(self, 4)) {
            return kIOReturnNotReady;
        }
        self->state = *static_cast<uint32_t *>(input);
        // An event comes from a bit that was clear before: none first, then the state, so that the same one can be told again.
        for (unsigned told = 0; told < 2; ++told) {
            uint8_t report[10] = {1, uint8_t(told << self->state)};
            const uint64_t now = mach_absolute_time();
            memcpy(report + 2, &now, sizeof(now));
            IOBufferMemoryDescriptor *buffer = IOBufferMemoryDescriptor::withBytes(report, sizeof(report), kIODirectionNone);
            if (!buffer) {
                return kIOReturnNoMemory;
            }
            IOReturn result = self->handleReport(buffer, 0, 0);
            buffer->release();
            if (result != kIOReturnSuccess) {
                return result;
            }
        }
        return kIOReturnSuccess;
    }

public:
    IOWorkLoop *getWorkLoop() const override
    {
        return loop;
    }

    OSString *newTransportString() const override
    {
        return OSString::withCString("SPU");
    }

    OSString *newProductString() const override
    {
        return OSString::withCString("Xiaomi zijin Orientation");
    }

    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override
    {
        if (!out) {
            return kIOReturnBadArgument;
        }
        *out = IOBufferMemoryDescriptor::withBytes(descriptor, sizeof(descriptor), kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }

    IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;

    bool start(IOService *provider) override
    {
        OSObject *types = OSUnserializeXML(plugInTypes);
        loop = IOWorkLoop::workLoop();
        bool ready = loop && types && setProperty("IOCFPlugInTypes", types) && setProperty("Built-In", true) &&
            setProperty("NativeSandboxGrantProcess", "backboardd,locationd");
        OSSafeReleaseNULL(types);
        if (!ready || !IOHIDDevice::start(provider)) {
            return false;
        }
        registerService();
        return true;
    }

    void free() override
    {
        OSSafeReleaseNULL(loop);
        IOHIDDevice::free();
    }

    IOReturn publish(uint32_t orientation)
    {
        return loop->runAction(deliver, this, &orientation);
    }

    uint32_t last() const
    {
        return state;
    }
};

class ZijinOrientationClient : public IOUserClient {
    OSDeclareDefaultStructors(ZijinOrientationClient)

public:
    IOReturn clientClose() override
    {
        terminate();
        return kIOReturnSuccess;
    }

    // 4 open, 5 close, 6 a command: one byte asks for the last orientation {the byte, the orientation, the time}; three set it up.
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *arguments, IOExternalMethodDispatch *, OSObject *, void *) override
    {
        static uint32_t said;
        ZijinOrientationHid *device = OSDynamicCast(ZijinOrientationHid, getProvider());
        const uint8_t *in = static_cast<const uint8_t *>(arguments->structureInput);
        uint8_t *out = static_cast<uint8_t *>(arguments->structureOutput);
        const uint32_t inSize = in ? arguments->structureInputSize : 0, outSize = out ? arguments->structureOutputSize : 0;
        const uint8_t command = inSize ? in[0] : 0;

        if (OSIncrementAtomic(&said) < 24) {
            char name[20] = {};
            proc_selfname(name, sizeof(name));
            printf("sensors: %s calls the orientation's method %u: %u bytes (%#x) in, %u out\n", name, selector, inSize, command, outSize);
        }
        arguments->scalarOutputCount = 0;
        arguments->structureOutputSize = 0;
        if (out) {
            bzero(out, outSize);
        }
        if (!device || selector < 4 || selector > 6) {
            return kIOReturnUnsupported;
        }
        if (selector == 6 && inSize == 1 && outSize >= 10) {
            const uint64_t now = mach_absolute_time();
            out[0] = command;
            out[1] = uint8_t(device->last());
            memcpy(out + 2, &now, sizeof(now));
            arguments->structureOutputSize = 10;
        } else if (selector == 6) {
            device->publish(device->last());
        }
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(ZijinOrientationHid, IOHIDDevice)
OSDefineMetaClassAndStructors(ZijinOrientationClient, IOUserClient)

IOReturn ZijinOrientationHid::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
    if (type != kSpuClientType) {
        return IOHIDDevice::newUserClient(task, security, type, properties, handler);
    }
    ZijinOrientationClient *client = OSTypeAlloc(ZijinOrientationClient);
    if (!client || !client->initWithTask(task, security, type, properties) || !client->attach(this)) {
        OSSafeReleaseNULL(client);
        return kIOReturnNoResources;
    }
    client->setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnNoResources;
    }
    *handler = client;
    return kIOReturnSuccess;
}

static ZijinOrientationHid *orientationDevice;

extern "C" bool zijin_orientation_start(void)
{
    int status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (!status) {
        status = OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver", true, false, kOSKextExcludeNone, kOSKextExcludeNone, nullptr);
    }
    OSObject *object = OSUnserializeXML(personality);
    OSArray *personalities = OSDynamicCast(OSArray, object);
    const bool installed = !status && personalities && gIOCatalogue && gIOCatalogue->addDrivers(personalities, false);
    OSSafeReleaseNULL(object);
    const OSSymbol *name = OSSymbol::withCString("IOHIDDevice");
    const OSMetaClass *meta = OSMetaClass::getMetaClassWithName(name);
    const bool compatible = meta && meta->getClassSize() == sizeof(IOHIDDevice);
    OSSafeReleaseNULL(name);
    void *handle = installed && compatible ? OSMetaClass::preModLoad(g_kernel_kmod_info.name) : nullptr;
    if (!handle) {
        printf("sensors: no orientation service: IOHIDFamily %d, personality %d, class %d\n", status, installed, compatible);
        return false;
    }
    zijin_orientation_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        return false;
    }
    OSDictionary *matching = IOService::serviceMatching("IOHIDResource");
    IOService *resource = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!resource) {
        return false;
    }
    ZijinOrientationHid *device = new ZijinOrientationHid;
    const bool attached = device && device->init() && device->attach(resource);
    if (attached && device->start(resource)) {
        orientationDevice = device;
        printf("sensors: the orientation service is registered\n");
    } else {
        if (attached) {
            device->detach(resource);
        }
        OSSafeReleaseNULL(device);
        printf("sensors: THE ORIENTATION SERVICE DID NOT START\n");
    }
    resource->release();
    return orientationDevice != nullptr;
}

extern "C" bool zijin_orientation_publish(uint32_t orientation)
{
    static bool said;
    const IOReturn result = orientationDevice ? orientationDevice->publish(orientation) : kIOReturnNotReady;

    if (result == kIOReturnSuccess && !said) {
        said = true;
        printf("sensors: Apple's event driver has the first orientation, %u\n", orientation);
    }
    return result == kIOReturnSuccess;
}
