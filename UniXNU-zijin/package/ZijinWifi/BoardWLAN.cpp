/*
 * HakiosWLAN: the registry entries by which Darwin finds the Wi-Fi interface.
 *
 * en0 is made with the BSD interface KPI (bsd/dev/board/net.c) and has no IOKit object behind
 * it of its own; Darwin looks for two, as IO80211Family would have made them:
 *
 *   - wifid's device is whatever service has the property IO80211InterfaceRole =
 *     "Infrastructure", and IO80211.framework binds to an interface through a service whose
 *     IOInterfaceName is the interface's name. The service has no user client, on purpose:
 *     the framework's attempt to open one fails, it says "Falling back to IOCTL path", and
 *     from then on every request is an ioctl on a socket, which drivers/wifi/hakios_apple80211.c
 *     answers.
 *   - SystemConfiguration (SCNetworkInterfaceCopyAll) lists the network interfaces it finds as
 *     objects of the class IONetworkInterface, and calls one a Wi-Fi interface when its parent
 *     is of the class IO80211Controller; type, unit, name and built-in-ness are properties of
 *     the interface, the hardware address one of the controller. configd makes a network
 *     service (DHCP and the rest) for an interface it has listed, and only an interface with a
 *     service can be the one the system routes through -- which wifid waits for after a join
 *     ("failed to become routable interface") before Settings ticks the network.
 *
 *   - MobileGestalt, which lsd asks for the Wi-Fi address of every bundle it registers, looks the
 *     address up as the property local-mac-address of the device tree's "wlan" node, as a phone
 *     has it; without that it waits, up to 5 s every time, for a service of the class
 *     IONetworkController under that node. With neither, each such question cost 5 s, and a
 *     LaunchServices database rebuilt in full (a first boot on an empty data volume) takes hours,
 *     SpringBoard waiting. (Found by the ios-sapphire port, patches 0157 and 0158, which carries
 *     this file on: github.com/Angelpro09xd/ios-sapphire, APSL 2.0.)
 *
 * So: a controller of the class IO80211Controller -- an IOEthernetController and so an
 * IONetworkController, as in IO80211Family -- under the "wlan" node (the platform when there is
 * none), the radio's address on that node as local-mac-address, and below the controller one
 * object that is both, an IONetworkInterface with wifid's properties. The classes are ours, named
 * as IO80211Family and IONetworkingFamily name theirs; none has anything but properties.
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>

extern "C" void HakiosWLANStart(const char * interface, const uint8_t * address);

class IONetworkController : public IOService
{
	OSDeclareDefaultStructors(IONetworkController);
};

OSDefineMetaClassAndStructors(IONetworkController, IOService);

class IOEthernetController : public IONetworkController
{
	OSDeclareDefaultStructors(IOEthernetController);
};

OSDefineMetaClassAndStructors(IOEthernetController, IONetworkController);

class IO80211Controller : public IOEthernetController
{
	OSDeclareDefaultStructors(IO80211Controller);
};

OSDefineMetaClassAndStructors(IO80211Controller, IOEthernetController);

class IONetworkInterface : public IOService
{
	OSDeclareDefaultStructors(IONetworkInterface);
};

OSDefineMetaClassAndStructors(IONetworkInterface, IOService);

class HakiosWLAN : public IONetworkInterface
{
	OSDeclareDefaultStructors(HakiosWLAN);

public:
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(HakiosWLAN, IONetworkInterface);

/* There is none (see the top); that somebody asked shows that the service was found. */
IOReturn
HakiosWLAN::newUserClient(task_t owningTask, void * securityID, UInt32 type, OSDictionary * properties, IOUserClient ** handler)
{
	static unsigned said;

	if (said++ < 8) {
		IOLog("HakiosWLAN: a user client of type %u is asked for: there is none\n", (unsigned) type);
	}
	return kIOReturnUnsupported;
}

/*
 * iOS 17's configd names no interface, and tells nobody that the interfaces are all there (wifid waits to hear it), before it
 * has found a service of the class IONetworkStack and opened it. What it sends there are names for interfaces that have none;
 * ours is made with its name. (Known from UniXNU-sheng's WifiNet.cpp.)
 */
class IONetworkStackUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(IONetworkStackUserClient);

public:
	virtual IOReturn setProperties(OSObject *) APPLE_KEXT_OVERRIDE { return kIOReturnSuccess; }
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE { terminate(); return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(IONetworkStackUserClient, IOUserClient);

class IONetworkStack : public IOService
{
	OSDeclareDefaultStructors(IONetworkStack);

public:
	virtual IOReturn newUserClient(task_t task, void * security, UInt32 type, OSDictionary * properties,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(IONetworkStack, IOService);

IOReturn
IONetworkStack::newUserClient(task_t task, void * security, UInt32 type, OSDictionary *, IOUserClient ** handler)
{
	IONetworkStackUserClient * client = OSTypeAlloc(IONetworkStackUserClient);

	if (client == NULL || !client->initWithTask(task, security, type) || !client->attach(this)) {
		OSSafeReleaseNULL(client);
		return kIOReturnNoResources;
	}
	if (!client->start(this)) {
		client->detach(this);
		client->release();
		return kIOReturnNoResources;
	}
	IOLog("HakiosWLAN: the network stack is opened\n");
	*handler = client;
	return kIOReturnSuccess;
}

/* attach, start, register: the service, or NULL */
static IOService *
publish(IOService * service, IOService * provider, const char * name)
{
	if (service == NULL || !service->attach(provider)) {
		OSSafeReleaseNULL(service);
		return NULL;
	}
	service->setName(name);
	if (!service->start(provider)) {
		service->detach(provider);
		service->release();
		return NULL;
	}
	service->registerService();
	return service;
}

/*
 * MobileGestalt waits up to 5 s, in whoever asks (Settings' first start, SpringBoard, wifid three times over), for what an iPad always
 * has: the Wi-Fi chip's driver (whose vendor it reads), the diagnostic data's (serial number, region: none here) and the radio's address
 * in the device tree. So they are there before the first program is: the answers are the same as after the wait, only at once.
 */
class AppleOLYHAL : public IOService
{
	OSDeclareDefaultStructors(AppleOLYHAL);
};

OSDefineMetaClassAndStructors(AppleOLYHAL, IOService);

class AppleDiagnosticDataAccessReadOnly : public IOService
{
	OSDeclareDefaultStructors(AppleDiagnosticDataAccessReadOnly);
};

OSDefineMetaClassAndStructors(AppleDiagnosticDataAccessReadOnly, IOService);

extern "C" void
ZijinHardwareAnswers(const uint8_t * address)
{
	static const uint8_t vendor[4] = {0xcb, 0x17, 0, 0};            /* Qualcomm's on PCI */
	IOService * platform = IOService::getPlatform();
	IORegistryEntry * chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
	IOService * chip = OSTypeAlloc(AppleOLYHAL), * data = OSTypeAlloc(AppleDiagnosticDataAccessReadOnly);

	if (chosen != NULL && address != NULL) {
		chosen->setProperty("mac-address-wifi0", (void *)(uintptr_t) address, 6);
	}
	OSSafeReleaseNULL(chosen);
	if (chip != NULL && chip->init()) {
		chip->setProperty("vendor-id", (void *)(uintptr_t) vendor, sizeof(vendor));
		(void) publish(chip, platform, "AppleOLYHAL");
	}
	if (data != NULL && data->init()) {
		(void) publish(data, platform, "AppleDiagnosticDataAccessReadOnly");
	}
}

/* Once, when the interface of a radio exists. */
void
HakiosWLANStart(const char * interface, const uint8_t * address)
{
	static bool started;

	/*
	 * (net.c calls this for every wireless link it attaches: a second -- a re-attach -- made a second controller under the
	 * same "wlan" node, both interfaces marked primary. The first one stands for the radio.)
	 */
	if (OSCompareAndSwap8(0, 1, (volatile UInt8 *) &started) == false) {
		IOLog("HakiosWLAN: %s: the radio's services are there already\n", interface);
		return;
	}
	IOService * platform = IOService::getPlatform();
	OSDictionary * match = IOService::nameMatching("wlan");
	IOService * node = match != NULL ? IOService::copyMatchingService(match) : NULL;   /* the device tree's */
	IO80211Controller * controller = OSTypeAlloc(IO80211Controller);
	HakiosWLAN * wlan = OSTypeAlloc(HakiosWLAN);
	OSData * mac;
	OSNumber * number;
	unsigned long long unit = 0;

	if (platform == NULL || controller == NULL || wlan == NULL || !controller->init() || !wlan->init()) {
		OSSafeReleaseNULL(controller);
		OSSafeReleaseNULL(wlan);
		OSSafeReleaseNULL(node);
		OSSafeReleaseNULL(match);
		IOLog("HakiosWLAN: cannot create the services\n");
		started = 0;                    /* (nothing made: the next attach tries again) */
		return;
	}
	if ((mac = OSData::withBytes(address, 6)) != NULL) {
		controller->setProperty("IOMACAddress", mac);
		if (node != NULL) {
			node->setProperty("local-mac-address", mac);     /* where MobileGestalt reads it first */
		}
		mac->release();
	}
	controller->setProperty("IOBuiltin", true);
	OSSafeReleaseNULL(match);
	controller = (IO80211Controller *) publish(controller, node != NULL ? node : platform, "HakiosWLANController");
	OSSafeReleaseNULL(node);
	if (controller == NULL) {
		wlan->release();
		IOLog("HakiosWLAN: the controller did not start\n");
		started = 0;                    /* (no controller under the node: the next attach tries again) */
		return;
	}

	IONetworkStack * stack = OSTypeAlloc(IONetworkStack);
	if (stack != NULL && stack->init() && publish(stack, platform, "IONetworkStack") != NULL) {
		stack->release();
	}

	wlan->setProperty("IOInterfaceName", interface);
	wlan->setProperty("BSD Name", interface);
	wlan->setProperty("IOInterfaceNamePrefix", "en");
	if ((number = OSNumber::withNumber(6ULL, 32)) != NULL) {        /* IFT_ETHER */
		wlan->setProperty("IOInterfaceType", number);
		number->release();
	}
	/* (the whole number after "en": en10's unit is 10, not 1) */
	for (const char * digit = interface + 2; *digit >= '0' && *digit <= '9'; digit++) {
		unit = unit * 10 + (unsigned long long) (*digit - '0');
	}
	if ((number = OSNumber::withNumber(unit, 32)) != NULL) {
		wlan->setProperty("IOInterfaceUnit", number);
		number->release();
	}
	wlan->setProperty("IOBuiltin", true);
	wlan->setProperty("IOPrimaryInterface", true);
	wlan->setProperty("IO80211InterfaceRole", "Infrastructure");
	if (publish(wlan, controller, "HakiosWLAN") == NULL) {
		IOLog("HakiosWLAN: the service did not start\n");
	} else {
		wlan->release();
	}
	controller->release();
}
