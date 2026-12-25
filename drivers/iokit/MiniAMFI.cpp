/*
 * MiniAMFI: minimal stand-in for AppleMobileFileIntegrity's IOKit service so
 * userland callers such as launchd_cache_loader (iOS 13.7) and ExtensionKit
 * find the service, open a user client, and succeed on trust/validation calls
 * (e.g. selector 6 to register a detached plist cdhash).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"

extern "C" void hakios_tl(const char * format, ...) __printflike(1, 2);

class AppleMobileFileIntegrity : public IOService
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrity);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type,
	    OSDictionary * properties, IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
	virtual IOReturn newUserClient(task_t owningTask, void * securityID, UInt32 type,
	    IOUserClient ** handler) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrity, IOService);

bool
AppleMobileFileIntegrity::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleMobileFileIntegrityUserClient");
	setName("AppleMobileFileIntegrity");
	registerService();
	hakios_tl("MiniAMFI: AppleMobileFileIntegrity service is up\n");
	return true;
}

IOReturn
AppleMobileFileIntegrity::newUserClient(task_t owningTask, void * securityID, UInt32 type,
    OSDictionary * properties, IOUserClient ** handler)
{
	char procname[33] = "";
	IOReturn ret = IOService::newUserClient(owningTask, securityID, type, properties, handler);

	proc_selfname(procname, sizeof(procname));
	hakios_tl("MiniAMFI: %s[%d] opens user client type %u = %#x\n", procname, proc_selfpid(),
	    (unsigned) type, ret);
	return ret;
}

IOReturn
AppleMobileFileIntegrity::newUserClient(task_t owningTask, void * securityID, UInt32 type,
    IOUserClient ** handler)
{
	char procname[33] = "";
	IOReturn ret = IOService::newUserClient(owningTask, securityID, type, handler);

	proc_selfname(procname, sizeof(procname));
	hakios_tl("MiniAMFI: %s[%d] opens user client type %u (no props) = %#x\n", procname,
	    proc_selfpid(), (unsigned) type, ret);
	return ret;
}

class AppleMobileFileIntegrityUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleMobileFileIntegrityUserClient);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleMobileFileIntegrityUserClient, IOUserClient);

IOReturn
AppleMobileFileIntegrityUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

IOReturn
AppleMobileFileIntegrityUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	char procname[33] = "";

	(void) dispatch;
	(void) target;
	(void) reference;

	proc_selfname(procname, sizeof(procname));
	hakios_tl("MiniAMFI: %s[%d] sel %u (s:%u->%u b:%u->%u)\n", procname, proc_selfpid(),
	    selector, args->scalarInputCount, args->scalarOutputCount,
	    args->structureInputSize, args->structureOutputSize);

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = 0;
	}
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret = out->prepare();

		if (ret != kIOReturnSuccess) {
			return ret;
		}
		for (uint64_t at = 0; at < out->getLength(); at++) {
			uint8_t zero = 0;

			out->writeBytes(at, &zero, 1);
		}
		out->complete();
		args->structureOutputDescriptorSize = (uint32_t) out->getLength();
	} else if (args->structureOutput != NULL && args->structureOutputSize != 0) {
		memset(args->structureOutput, 0, args->structureOutputSize);
	}
	return kIOReturnSuccess;
}

void
MiniAMFIStart(void)
{
	IOService * resources = IOService::getResourceService();
	AppleMobileFileIntegrity * amfi = OSTypeAlloc(AppleMobileFileIntegrity);

	if (resources == NULL || amfi == NULL || !amfi->init() || !amfi->attach(resources)) {
		OSSafeReleaseNULL(amfi);
		hakios_tl("MiniAMFI: cannot create the service\n");
		return;
	}
	if (!amfi->start(resources)) {
		amfi->detach(resources);
	}
	amfi->release();
}
