/*
 * MiniAppleKeyStore: a stand-in for Apple's AppleKeyStore (the kernel side of the keybag,
 * which on real hardware talks to the Secure Enclave), as seen by MobileKeyBag.framework
 * and libaks.
 *
 * Software screen-lock passcodes are verified against root-owned persistent salted hashes.
 * The lock state starts locked on reboot when a passcode is present. This is not Secure Enclave
 * protection and does not encrypt the data volume. The keychain (securityd) gives every item a key of its own and
 * has it wrapped by the key of the item's protection class (kAKSWrapKey) before it stores it, and
 * unwrapped (kAKSUnwrapKey) to read the item: that is answered, so that the keychain works -- but
 * with nothing secret to wrap with, the "wrapping" is a reversible transformation and protects
 * nothing (the keychain's persistence follows the configured /private/var data volume).
 * Requests that would need real keys or bags otherwise (creating or loading bags, keys kept in the
 * key store) are refused, logged once.
 *
 * The protocol was worked out from the user-space side of Darwin userland 16.5: selectors, and the
 * DER-encoded answers ("SET of SEQUENCE { UTF8String key, INTEGER value }").
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <sys/systm.h>
#include <sys/proc.h>

#include "MiniDrivers.h"
#include "MiniPasscodeStorage.h"

enum {
	kAKSOpenCheck           = 0x00,
	kAKSGetLockState        = 0x07,         /* in: handle; out: state flags */
	kAKSLockDevice          = 0x08,
	kAKSUnlockDevice        = 0x09,
	kAKSWrapKey             = 0x0a,         /* in: handle, class; a key; out: the class, the key wrapped */
	kAKSUnwrapKey           = 0x0b,         /* in: handle, class; a wrapped key; out: the key */
	kAKSUnlockBag           = 0x0c,
	kAKSGetSystem           = 0x0e,         /* out: the handle of the system keybag */
	kAKSGetDeviceState      = 0x11,         /* in: handle; out: DER */
	kAKSGetBagUUID          = 0x17,         /* out: 16 bytes */
	kAKSAssertHold          = 0x1a,
	kAKSAssertDrop          = 0x1b,
	kAKSGetConfiguration    = 0x1f,         /* in: handle; out: DER (a big buffer, so out of line) */
	kAKSLockDeviceNow       = 0x20,
	kAKSGetExtendedState    = 0x23,         /* as kAKSGetDeviceState */
	kAKSGeneration          = 0x28,
	kAKSAssertPromote       = 0x64,
	kAKSAssertConsume       = 0x65,
	kAKSNotifyStateSet      = 0x66,         /* "the first-unlock notification has been posted" */
	kAKSNotifyStateIsSet    = 0x67,
	kAKSPrewarm             = 0x73,
	kAKSVerifyPasscode      = 0x2a,
	kHakiosChangePasscode   = 0xf0,
	kHakiosPasscodeInput    = 0xf1,         /* read-only native keyboard metadata */
};

/* state flags: bit 1 no passcode, bit 2 unlocked since boot */
#define kAKSStateFlags          0x6
/* lock state: 0 unlocked, 1 locked, 2 locking, 3 disabled (no passcode) */
#define kAKSLockStateDisabled   3

static uint64_t gAKSLogged[4];          /* selectors already reported */
static bool     gAKSNotifyState;
static IOService *gAKSService;

/* Append SEQUENCE { UTF8String key, positive INTEGER value }; returns the new length. */
static size_t
derPut(uint8_t * buf, size_t length, const char * key, uint64_t value)
{
	size_t keyLength = strlen(key);
	uint8_t integer[9];
	size_t n = 0;
	do { integer[8 - n++] = (uint8_t)value; value >>= 8; } while (value);
	if (integer[9 - n] & 0x80) integer[8 - n++] = 0;

	buf[length++] = 0x30;
	buf[length++] = (uint8_t) (keyLength + 4 + n);
	buf[length++] = 0x0c;
	buf[length++] = (uint8_t) keyLength;
	memcpy(buf + length, key, keyLength);
	length += keyLength;
	buf[length++] = 0x02;
	buf[length++] = (uint8_t)n;
	memcpy(buf + length, integer + 9 - n, n);
	length += n;
	return length;
}

/* The answer to "device state": every field zero, except the two that say "no passcode, unlocked". */
static size_t
deviceState(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "sb", gPC.retry_at > pc_seconds() ? gPC.retry_at - pc_seconds() : 0);
	length = derPut(buf, length, "sr", 0);
	length = derPut(buf, length, "ss", (gPC.record.enabled ? (gPC.locked ? 1 : 0) : 2) | (gPC.first_unlocked ? 4 : 0));
	length = derPut(buf, length, "sas", 0);         /* assertion set */
	length = derPut(buf, length, "sfa", gPC.record.failures);
	length = derPut(buf, length, "sgs", 0);         /* generation state */
	length = derPut(buf, length, "sls", gPC.record.enabled ? (gPC.locked ? 1 : 0) : kAKSLockStateDisabled);
	length = derPut(buf, length, "sgpe", 0);        /* grace period enabled */
	length = derPut(buf, length, "srcd", 0);        /* recovery countdown */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

static size_t
configuration(uint8_t * buf)
{
	size_t length = 2;

	length = derPut(buf, length, "bd", 0);          /* backoff delay */
	length = derPut(buf, length, "gp", 0);          /* grace period */
	length = derPut(buf, length, "mua", 10);        /* maximum unlock attempts */
	buf[0] = 0x31;
	buf[1] = (uint8_t) (length - 2);
	return length;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

class AppleKeyStore : public IOService
{
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	virtual bool start(IOService * provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService * provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	setName("AppleKeyStore");
	registerService();
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient
{
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

	static IOReturn answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length);

public:
	virtual IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	virtual IOReturn registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	virtual IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments * args,
	    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	if (!isInactive()) {
		terminate();
	}
	return kIOReturnSuccess;
}

/* keybagd asks to be told about keys to back up and bags to save; there never are any. */
IOReturn
AppleKeyStoreUserClient::registerNotificationPort(mach_port_t port, UInt32 type, io_user_reference_t refCon)
{
	releaseNotificationPort(port);
	return kIOReturnSuccess;
}

/*
 * kAKSWrapKey and kAKSUnwrapKey. A wrapped key is 8 bytes longer than the key, as with AES key
 * wrap (RFC 3394), which is what callers size their buffers for: a mark, the class, and the key
 * mixed with a fixed pattern. Not encryption: there is no secret here to encrypt with.
 */
static const uint8_t kWrapMark[4] = { 'H', 'K', 'w', 'r' };

static void
wrapMix(uint8_t * bytes, size_t length)
{
	for (size_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}

/* A structure answer; a big buffer on the other side arrives as a memory descriptor. */
IOReturn
AppleKeyStoreUserClient::answer(IOExternalMethodArguments * args, const uint8_t * bytes, size_t length)
{
	if (args->structureOutputDescriptor != NULL) {
		IOMemoryDescriptor * out = args->structureOutputDescriptor;
		IOReturn ret;

		if (out->getLength() < length) {
			return kIOReturnNoSpace;
		}
		ret = out->prepare();
		if (ret == kIOReturnSuccess) {
			out->writeBytes(0, bytes, length);
			out->complete();
			args->structureOutputDescriptorSize = (uint32_t) length;
		}
		return ret;
	}
	if (args->structureOutput == NULL || args->structureOutputSize < length) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, bytes, length);
	args->structureOutputSize = (uint32_t) length;
	return kIOReturnSuccess;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments * args,
    IOExternalMethodDispatch * dispatch, OSObject * target, void * reference)
{
	static const uint8_t bagUUID[16] = { 0x72, 0x65, 0x64, 0x77, 0x6f, 0x6f, 0x64, 0x00, 0x6b, 0x65, 0x79, 0x62, 0x61, 0x67, 0x00, 0x01 };
	uint8_t der[128];
	uint64_t * out = args->scalarOutput;
	if (!gPCLock) return kIOReturnNoResources;
	IOLockLock(gPCLock);
	struct Unlock {
		bool changed = false;
		~Unlock() {
			IOLockUnlock(gPCLock);
			if (changed && gAKSService) {
				/* MKBEventsRegister subscribes to IOGeneralInterest on this
				 * service. The matched 20F66 callback accepts these two AKS
				 * state/secret-change messages, then re-reads real state. */
				gAKSService->messageClients(0xe3ffd00d);
				gAKSService->messageClients(0xe3ffd00f);
			}
		}
	} unlock;
	if (selector == kAKSGetLockState || selector == kAKSGetDeviceState || selector == kAKSGetExtendedState ||
	    selector == kAKSLockDevice || selector == kAKSLockDeviceNow || selector == kAKSUnlockDevice ||
	    selector == kAKSUnlockBag || selector == kAKSVerifyPasscode || selector == kHakiosChangePasscode ||
	    selector == kHakiosPasscodeInput) {
		int error = pc_load(&gPC);
		if (error) return pc_result(error);
	}

	switch (selector) {
	case kHakiosPasscodeInput:
		if (args->scalarOutputCount < 1) return kIOReturnBadArgument;
		out[0] = gPC.record.enabled ? gPC.input_type : PC_INPUT_UNKNOWN;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;
	case kAKSOpenCheck:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertPromote:
	case kAKSAssertConsume:
	case kAKSPrewarm:
		return kIOReturnSuccess;
	case kAKSLockDevice:
	case kAKSLockDeviceNow:
		unlock.changed = gPC.locked != (gPC.record.enabled != 0);
		gPC.locked = gPC.record.enabled != 0;
		return kIOReturnSuccess;
	case kAKSUnlockBag:
		return gPC.record.enabled ? kIOReturnUnsupported : kIOReturnSuccess;
	case kAKSUnlockDevice: {
		uint8_t secret[PC_MAX_SECRET];
		if (args->scalarInputCount != 3 || args->scalarInput[0] != 0 ||
		    args->scalarInput[2] > sizeof(secret)) return kIOReturnBadArgument;
		size_t n = (size_t)args->scalarInput[2];
		if (n && copyin((user_addr_t)args->scalarInput[1], secret, n)) return kIOReturnBadArgument;
		bool wasLocked = gPC.locked, wasFirstUnlocked = gPC.first_unlocked;
		int error = pc_unlock(&gPC, secret, n);
		if (!error) unlock.changed = wasLocked != gPC.locked || wasFirstUnlocked != gPC.first_unlocked;
		pc_clear(secret, sizeof(secret));
		if (n || !gPC.record.enabled) IOLog("MiniAppleKeyStore: software screen unlock result=%d\n", error);
		return pc_result(error);
	}
	case kAKSVerifyPasscode:
	case kHakiosChangePasscode: {
		const uint8_t *fields[2]; size_t sizes[2];
		if (!pc_arrays(args->structureInput, args->structureInputSize, fields, sizes, 2))
			return kIOReturnBadArgument;
		int error = selector == kHakiosChangePasscode ?
		    pc_change(&gPC, fields[0], sizes[0], fields[1], sizes[1]) :
		    pc_authenticate(&gPC, fields[0], sizes[0]);
		if (!error && selector == kHakiosChangePasscode) unlock.changed = true;
		if (selector == kHakiosChangePasscode || sizes[0] || !gPC.record.enabled)
		IOLog("MiniAppleKeyStore: software passcode %s result=%d enabled=%u\n",
		    selector == kHakiosChangePasscode ? "change" : "verify", error, gPC.record.enabled);
		return pc_result(error);
	}

	case kAKSGetLockState:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = (gPC.record.enabled ? (gPC.locked ? 1 : 0) : 2) | (gPC.first_unlocked ? 4 : 0);
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	case kAKSGetSystem:
	case kAKSGeneration:
		if (args->scalarOutputCount >= 1) {
			out[0] = 0;
			args->scalarOutputCount = 1;
		}
		return kIOReturnSuccess;

	case kAKSGetDeviceState:
	case kAKSGetExtendedState:
		return answer(args, der, deviceState(der));

	case kAKSGetConfiguration:
		return answer(args, der, configuration(der));

	case kAKSGetBagUUID:
		return answer(args, bagUUID, sizeof(bagUUID));

	case kAKSNotifyStateSet:
		gAKSNotifyState = true;
		return kIOReturnSuccess;

	case kAKSWrapKey: {
		uint8_t wrapped[8 + 64];
		size_t length = args->structureInputSize;

		if (args->structureInput == NULL || length == 0 || length > 64 || args->scalarInputCount < 2) {
			return kIOReturnBadArgument;
		}
		memcpy(wrapped, kWrapMark, sizeof(kWrapMark));
		wrapped[4] = (uint8_t)args->scalarInput[1];
		wrapped[5] = wrapped[6] = wrapped[7] = 0;
		memcpy(wrapped + 8, args->structureInput, length);
		wrapMix(wrapped + 8, length);
		if (args->scalarOutputCount >= 1) {
			out[0] = args->scalarInput[1];
			args->scalarOutputCount = 1;
		}
		return answer(args, wrapped, 8 + length);
	}

	case kAKSUnwrapKey: {
		uint8_t key[64];
		const uint8_t * wrapped = (const uint8_t *)args->structureInput;
		size_t length = args->structureInputSize;

		if (wrapped == NULL || length <= 8 || length > 8 + sizeof(key) || memcmp(wrapped, kWrapMark, sizeof(kWrapMark)) != 0) {
			return kIOReturnBadArgument;
		}
		memcpy(key, wrapped + 8, length - 8);
		wrapMix(key, length - 8);
		return answer(args, key, length - 8);
	}

	case kAKSNotifyStateIsSet:
		if (args->scalarOutputCount < 1) {
			return kIOReturnBadArgument;
		}
		out[0] = gAKSNotifyState;
		args->scalarOutputCount = 1;
		return kIOReturnSuccess;

	default:
		break;
	}

	if (selector < 256 && !(gAKSLogged[selector / 64] & (1ULL << (selector % 64)))) {
		char procname[32] = "?";

		gAKSLogged[selector / 64] |= 1ULL << (selector % 64);
		proc_selfname(procname, sizeof(procname));
		IOLog("MiniAppleKeyStore: %s[%d] selector 0x%x not implemented (scalars %u in, %u out; structure %u in, %u out)\n",
		    procname, proc_selfpid(), selector, args->scalarInputCount, args->scalarOutputCount, args->structureInputSize,
		    args->structureOutputSize);
	}
	return kIOReturnUnsupported;
}

/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

void
MiniAppleKeyStoreStart(void)
{
	gPCLock = IOLockAlloc();
	if (!gPCLock) { IOLog("MiniAppleKeyStore: cannot allocate software passcode lock\n"); return; }
	/* user space looks for it by class, and by the path IOService:/IOResources/AppleKeyStore */
	IOService * resources = IOService::getResourceService();
	AppleKeyStore * store = OSTypeAlloc(AppleKeyStore);

	if (resources == NULL || store == NULL || !store->init() || !store->attach(resources)) {
		OSSafeReleaseNULL(store);
		IOLog("MiniAppleKeyStore: cannot create the service\n");
		return;
	}
	if (!store->start(resources)) {
		store->detach(resources);
	} else {
		gAKSService = store;
		store->retain();
	}
	store->release();
}
