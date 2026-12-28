/*
 * ZijinHaptic: the way of iPadOS's haptics to the motor. The "Actuator" is a device of the audio server's plug-in (hal/ZijinAudio.c), whose
 * sandbox opens no device node of ours; it opens this service, which the kernel grants it by name, as ZijinAudio (ZijinWifi/BoardAudio.cpp).
 *   method 0: samples of the one channel, 16 bits at 48 kHz (never waits)
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOPlatformExpert.h>
#include "ZijinHaptic.h"

class ZijinHapticClient : public IOUserClient
{
	OSDeclareDefaultStructors(ZijinHapticClient);

public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * arguments, IOExternalMethodDispatch *,
	    OSObject *, void *) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(ZijinHapticClient, IOUserClient);

IOReturn
ZijinHapticClient::externalMethod(uint32_t selector, IOExternalMethodArguments * a, IOExternalMethodDispatch *, OSObject *, void *)
{
	if (selector != 0 || a->structureInput == NULL) {
		return kIOReturnBadArgument;
	}
	zijin_haptic_play((const int16_t *) a->structureInput, a->structureInputSize / 2);
	return kIOReturnSuccess;
}

class ZijinHaptic : public IOService
{
	OSDeclareDefaultStructors(ZijinHaptic);

public:
	virtual IOReturn newUserClient(task_t task, void * security, UInt32 type, OSDictionary *, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(ZijinHaptic, IOService);

IOReturn
ZijinHaptic::newUserClient(task_t task, void * security, UInt32 type, OSDictionary *, IOUserClient ** handler)
{
	ZijinHapticClient * client = OSTypeAlloc(ZijinHapticClient);

	if (client == NULL || !client->initWithTask(task, security, type) || !client->attach(this)) {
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

void
ZijinHapticStart(void)
{
	IOService * platform = IOService::getPlatform();

	/* boot-arg haptic=5 is some 5 s into the kernel's life here: the platform is there long since */
	ZijinHaptic * service = platform ? OSTypeAlloc(ZijinHaptic) : NULL;

	if (service == NULL || !service->init() || !service->attach(platform)) {
		OSSafeReleaseNULL(service);
		printf("haptic: no service for iPadOS\n");
		return;
	}
	service->setName("ZijinHaptic");
	service->setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
	if (!service->start(platform)) {
		service->detach(platform);
		service->release();
		return;
	}
	service->registerService();
}
