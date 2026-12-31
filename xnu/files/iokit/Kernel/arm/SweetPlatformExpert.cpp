/*
 * Minimal device-tree platform expert for Redmi Note 10 Pro (sweet).
 * Uses XNU's normal platform, power-domain and nub initialization. Hardware
 * interrupt and power-management services are supplied by separate drivers.
 */
#include <pexpert/arm64/board_config.h>

#if defined(SWEET)
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>

class SweetPlatformExpert : public IODTPlatformExpert {
	OSDeclareDefaultStructors(SweetPlatformExpert);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void processTopLevel(IORegistryEntry *root) APPLE_KEXT_OVERRIDE;
	const char *deleteList(void) APPLE_KEXT_OVERRIDE;
	const char *excludeList(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(SweetPlatformExpert, IODTPlatformExpert);

bool
SweetPlatformExpert::start(IOService *provider)
{
#if defined(A5XELTE)
	IOLog("A5XELTE: starting device-tree platform expert\n");
#else
	IOLog("SWEET: starting device-tree platform expert\n");
#endif
	if (!IODTPlatformExpert::start(provider)) {
		return false;
	}
	registerService();
#if defined(A5XELTE)
	IOLog("A5XELTE: platform expert registered\n");
#else
	IOLog("SWEET: platform expert registered\n");
#endif
	return true;
}

const char *
SweetPlatformExpert::deleteList(void)
{
	return "()";
}

const char *
SweetPlatformExpert::excludeList(void)
{
	return "('chosen', 'defaults', 'cpus', 'options')";
}

void
SweetPlatformExpert::processTopLevel(IORegistryEntry *root)
{
	/*
	 * The stock implementation requires an Apple NVRAM /options node.
	 * SWEET has no NVRAM controller; publish real CPU/device nodes without
	 * inventing one. createNubs adds the topology's logical CPU/cluster IDs.
	 */
	IORegistryEntry *cpus = root->childFromPath("cpus", gIODTPlane);
	if (cpus != NULL) {
		createNubs(this, IODTFindMatchingEntries(cpus, kIODTExclusive, NULL));
		cpus->release();
	}
	createNubs(this, IODTFindMatchingEntries(root, kIODTExclusive, excludeList()));

#if defined(DREAMQLTE)
	/*
	 * HackiOS UEFI's minimal ADT has no security-status properties in
	 * /chosen.  MobileGestalt reads IORegistry IODeviceTree:/chosen and
	 * chooses mobileactivationd's native Hactivation branch only for the
	 * (certificate-production-status, effective-production-status-ap,
	 * certificate-security-mode, effective-security-mode-sep) = (0,0,1,1)
	 * dev-fused tuple.  Publish them on the chosen registry node.
	 */
	{
		IORegistryEntry *chosen = root->childFromPath("chosen", gIODTPlane);
		if (chosen != NULL) {
			uint32_t zero = 0, one = 1;
			OSData *z = OSData::withBytes(&zero, sizeof(zero));
			OSData *o = OSData::withBytes(&one, sizeof(one));
			if (z) {
				chosen->setProperty("certificate-production-status", z);
				chosen->setProperty("effective-production-status-ap", z);
			}
			if (o) {
				chosen->setProperty("certificate-security-mode", o);
				chosen->setProperty("effective-security-mode-sep", o);
			}
			IOLog("SWEET DT: /chosen security status set (0,0,1,1)\n");
			if (z) z->release();
			if (o) o->release();
			chosen->release();
		} else {
			IOLog("SWEET DT: /chosen node NOT FOUND in registry\n");
		}
	}
#endif

	/*
	 * No AppleARMIO driver publishes the /arm-io children: do it here so
	 * built-in drivers (the display, AppleCLCD) can match them. The GIC is
	 * driven by the platform code and gets no nub. The nubs hang off this
	 * platform expert: IOPlatformDevice::compareName asks its provider.
	 */
	IORegistryEntry *armio = root->childFromPath("arm-io", gIODTPlane);
	if (armio != NULL) {
#if defined(DREAMQLTE)
		/* HackiOS UEFI has no display node. Publish the display-subsystem
		 * node that IOMobileFramebuffer.framework enumerates and AppleCLCD
		 * matches, backed by boot_args.Video (the UEFI GOP framebuffer). */
		if (armio->childFromPath("disp0", gIODTPlane) == NULL) {
			IOService *disp = new IOService;
			if (disp && disp->init()) {
				uint32_t w = 1125;      /* iPhone X logical panel, see SweetFramebuffer.cpp */
				uint32_t h = 2436;
				OSData *wd = OSData::withBytes(&w, sizeof(w));
				OSData *hd = OSData::withBytes(&h, sizeof(h));
				/* Device-tree strings are NUL-terminated OSData, not OSSymbol. */
				OSData *name = OSData::withBytes("disp0", 6);
				OSData *type = OSData::withBytes("display-subsystem", 18);
				OSData *compat = OSData::withBytes("dreamqlte-display", 18);
				disp->setName("disp0");
				if (name) {
					disp->setProperty("name", name);
					name->release();
				}
				if (type) {
					disp->setProperty("device_type", type);
					type->release();
				}
				if (compat) {
					disp->setProperty("compatible", compat);
					compat->release();
				}
				if (wd) {
					disp->setProperty("canvas-width", wd);
					wd->release();
				}
				if (hd) {
					disp->setProperty("canvas-height", hd);
					hd->release();
				}
				disp->attachToParent(armio, gIODTPlane);
			}
			if (disp) {
				disp->release();
			}
		}
#endif
		createNubs(this, IODTFindMatchingEntries(armio, kIODTExclusive, "('gic')"));
		armio->release();
	}
}

/*
 * hw.target / hw.product come from IODTPlatformExpert: the first root
 * "compatible" string and "model" (D22AP / iPhone10,3 in the ADT), which
 * is what the iPhone userland (MobileGestalt) expects.
 */
#endif /* SWEET */
