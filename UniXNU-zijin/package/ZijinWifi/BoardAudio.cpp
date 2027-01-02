/*
 * ZijinAudio: the way of iPadOS's sound to the speakers. The output device itself is a plug-in of the audio server
 * (hal/ZijinAudio.c), whose sandbox opens no device node of ours; it opens this service, which the kernel grants it by name.
 *   method 0: whole frames, 16-bit stereo at 48 kHz (never waits)
 *   method 1: { eighths of a dB under the loudest, muted }
 *   method 2: a line for the kernel's log
 */
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeysPrivate.h>
#include <IOKit/IOPlatformExpert.h>

extern "C" {
uint32_t zijin_audio_play(const int16_t * frames, uint32_t count);
void zijin_audio_set_volume(uint32_t below, bool muted);
void zijin_mic_open(void);
void zijin_mic_close(void);
uint32_t zijin_mic_read(int16_t * out, uint32_t max_frames);
void ZijinAudioStart(void);
}

class ZijinAudioClient : public IOUserClient
{
	OSDeclareDefaultStructors(ZijinAudioClient);

	bool mic_opened = false;

public:
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * arguments, IOExternalMethodDispatch *,
	    OSObject *, void *) APPLE_KEXT_OVERRIDE;
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE
	{
		if (mic_opened) {
			mic_opened = false;
			zijin_mic_close();
		}
		terminate();
		return kIOReturnSuccess;
	}
};

OSDefineMetaClassAndStructors(ZijinAudioClient, IOUserClient);

IOReturn
ZijinAudioClient::externalMethod(uint32_t selector, IOExternalMethodArguments * a, IOExternalMethodDispatch *, OSObject *, void *)
{
	if (selector == 0 && a->structureInput != NULL) {
		zijin_audio_play((const int16_t *) a->structureInput, a->structureInputSize / 4);
	} else if (selector == 1 && a->scalarInputCount == 2 && a->scalarInput[0] <= 960) {
		zijin_audio_set_volume((uint32_t) a->scalarInput[0], a->scalarInput[1] != 0);
	} else if (selector == 2 && a->structureInput != NULL) {
		printf("%.*s", (int) a->structureInputSize, (const char *) a->structureInput);
	} else if (selector == 3) {
		if (!mic_opened) {
			mic_opened = true;
			zijin_mic_open();
		}
	} else if (selector == 4) {
		if (mic_opened) {
			mic_opened = false;
			zijin_mic_close();
		}
	} else if (selector == 5 && a->structureOutput != NULL) {
		if (!mic_opened) {
			a->structureOutputSize = 0;
			return kIOReturnSuccess;
		}
		uint32_t max_frames = a->structureOutputSize / 2;
		uint32_t got = zijin_mic_read((int16_t *) a->structureOutput, max_frames);
		a->structureOutputSize = got * 2;
	} else {
		return kIOReturnBadArgument;
	}
	return kIOReturnSuccess;
}

class ZijinAudio : public IOService
{
	OSDeclareDefaultStructors(ZijinAudio);

public:
	virtual IOReturn newUserClient(task_t task, void * security, UInt32 type, OSDictionary *, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(ZijinAudio, IOService);

IOReturn
ZijinAudio::newUserClient(task_t task, void * security, UInt32 type, OSDictionary *, IOUserClient ** handler)
{
	ZijinAudioClient * client = OSTypeAlloc(ZijinAudioClient);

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
ZijinAudioStart(void)
{
	IOService * platform = IOService::getPlatform();
	ZijinAudio * service = OSTypeAlloc(ZijinAudio);

	if (platform == NULL || service == NULL || !service->init() || !service->attach(platform)) {
		OSSafeReleaseNULL(service);
		return;
	}
	service->setName("ZijinAudio");
	service->setProperty("NativeSandboxGrantProcess", "audiomxd,mediaserverd");
	if (!service->start(platform)) {
		service->detach(platform);
		service->release();
		return;
	}
	service->registerService();
}
