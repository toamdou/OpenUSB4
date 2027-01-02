#include <kern/clock.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include "router.hpp"
#include "edge.hpp"
#include "idle.hpp"
#include "OpenUSB4.hpp"
#include "Phoenix.hpp"
#include "TBNetwork.hpp"
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/OSByteOrder.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(OpenUSB4, IOService)

#define LOG(fmt, ...) IOLog("OpenUSB4: " fmt "\n", ##__VA_ARGS__)

static IOPMPowerState gPowerStates[2] = {
    { kIOPMPowerStateVersion1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    { kIOPMPowerStateVersion1, kIOPMPowerOn | kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0 }
};

static inline void memoryBarrier() {
    __asm__ volatile("mfence" ::: "memory");
}

// Alpine Ridge (NUC8) Thunderbolt tunnel: IOPCIFamily tags the RP05 tunnel
// root (IOPCIHPType=33) and its PXSX/TBL1/NHI0 descendants (IOPCIHPType=32)
// with IOPCIEjectable=Yes. On unplug, IOPCIDevice::setProperties(IOPCIOnline=false)
// walks up the provider chain to the topmost IOPCIEjectable node and calls
// requestProbe(kIOPCIProbeOptionEject | kIOPCIProbeOptionDone), which tears
// down the whole PCI subtree before OpenUSB4::stop() is entered, and also
// creates the menu-bar "Eject Card" entries. Alpine Ridge's NHI is a permanent
// PCI function whose link/cable state is reported by ICM events, so drop those
// ejectable tags on the AR path only; the Tiger Lake / ICL path is untouched.
static uint32_t clearArPciEjectableChain(IOService *fromNode) {
    uint32_t cleared = 0;
    for (IOService *node = fromNode; node != NULL; node = node->getProvider()) {
        // IOPCIDevice::setProperties() tests IOPCIEjectable by presence only.
        if (node->getProperty("IOPCIEjectable")) {
            node->removeProperty("IOPCIEjectable");
            ++cleared;
            LOG("AR PCI ejectable: removed IOPCIEjectable from %s",
                node->getName() ? node->getName() : "(unknown)");
        }
        static const char *kBooleanEjectKeys[] = { "Ejectable", "Removable" };
        for (unsigned i = 0; i < 2; ++i) {
            OSBoolean *flag = OSDynamicCast(OSBoolean, node->getProperty(kBooleanEjectKeys[i]));
            if (flag && flag->isTrue()) {
                node->removeProperty(kBooleanEjectKeys[i]);
                ++cleared;
                LOG("AR PCI ejectable: removed %s from %s",
                    kBooleanEjectKeys[i], node->getName() ? node->getName() : "(unknown)");
            }
        }
    }
    return cleared;
}

// Alpine Ridge NUC8: IOPCIFamily derives IOPCIEjectable from the PCIe Slot
// Capabilities register, not from ACPI _RMV or _DSM "PCIHotplugCapable".
// Even with _RMV=Zero and PCIHotplugCapable=0, TBL3.TBTU (8086:15db,
// AppleUSBXHCIAR provider) is still tagged IOPCIEjectable=Yes and produces
// the "Eject USB controller" menu entry. Strip that property across the
// whole RP05 subtree on AR only.
static uint32_t stripArEjectableNode(IOService *node) {
    uint32_t cleared = 0;
    if (node->getProperty("IOPCIEjectable")) {
        node->removeProperty("IOPCIEjectable");
        ++cleared;
    }
    static const char *kBooleanEjectKeys[] = { "Ejectable", "Removable" };
    for (unsigned i = 0; i < 2; ++i) {
        OSBoolean *flag = OSDynamicCast(OSBoolean, node->getProperty(kBooleanEjectKeys[i]));
        if (flag && flag->isTrue()) {
            node->removeProperty(kBooleanEjectKeys[i]);
            ++cleared;
        }
    }
    return cleared;
}

static const char *arFindSubstr(const char *hay, const char *needle) {
    if (!hay || !needle) {
        return NULL;
    }
    unsigned n = 0;
    while (needle[n]) {
        ++n;
    }
    if (!n) {
        return hay;
    }
    for (const char *p = hay; *p; ++p) {
        unsigned i = 0;
        while (i < n && p[i] == needle[i]) {
            ++i;
        }
        if (i == n) {
            return p;
        }
    }
    return NULL;
}

static uint16_t readArPciPropU16(IOPCIDevice *pci, const char *key, UInt8 cfgOff) {
    if (!pci) {
        return 0xffffU;
    }
    if (OSObject *prop = pci->copyProperty(key)) {
        OSData *data = OSDynamicCast(OSData, prop);
        if (data && data->getLength() >= 2) {
            uint16_t val = OSReadLittleInt16(data->getBytesNoCopy(), 0);
            prop->release();
            return val;
        }
        prop->release();
    }
    return pci->configRead16(cfgOff);
}

static uint32_t clearArPciEjectableTree(IOService *fromNode) {
    IOService *root = fromNode;
    IOService *topArBridge = nullptr;
    IOService *parentRootPort = nullptr;

    // Generic Alpine Ridge C subtree discovery: walk up from NHI (0x15d9/0x15d2)
    // through its DSB/UPSB switch bridges (8086:15da / 8086:15d3) and pick the
    // immediately enclosing PCIe Root Port (e.g. RP05 on NUC8, or any PCIe root
    // port on other Alpine Ridge C boards). Falls back to the topmost AR bridge,
    // or NUC8's acpi-path /RP05@ match.
    for (IOService *node = fromNode; node != NULL; node = node->getProvider()) {
        IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, node);
        if (!pci) {
            continue;
        }
        uint16_t vid = readArPciPropU16(pci, "vendor-id", kIOPCIConfigVendorID);
        uint16_t did = readArPciPropU16(pci, "device-id", kIOPCIConfigDeviceID);
        bool isArBridge = (vid == USB4_PCI_VENDOR_INTEL &&
                           (did == 0x15d3U || did == 0x15daU));
        if (isArBridge) {
            topArBridge = node;
        } else if (topArBridge != nullptr) {
            parentRootPort = node;
            break;
        }
    }

    if (parentRootPort) {
        root = parentRootPort;
    } else if (topArBridge) {
        root = topArBridge;
    } else {
        for (IOService *node = fromNode; node != NULL; node = node->getProvider()) {
            if (!OSDynamicCast(IOPCIDevice, node)) {
                continue;
            }
            OSObject *prop = node->copyProperty("acpi-path");
            OSString *path = OSDynamicCast(OSString, prop);
            const char *cstr = path ? path->getCStringNoCopy() : NULL;
            const char *rp = arFindSubstr(cstr, "/RP05@");
            bool isRP05Root = (rp != NULL);
            if (rp) {
                for (const char *p = rp + 6; *p; ++p) {
                    if (*p == '/') {
                        isRP05Root = false;
                        break;
                    }
                }
            }
            OSSafeReleaseNULL(prop);
            if (isRP05Root) {
                root = node;
                break;
            }
        }
    }

    uint32_t cleared = 0;
    if (root && OSDynamicCast(IOPCIDevice, root)) {
        cleared += stripArEjectableNode(root);
    }
    IORegistryIterator *it = root ? IORegistryIterator::iterateOver(
        root, gIOServicePlane, kIORegistryIterateRecursively) : NULL;
    if (it) {
        IOService *svc;
        while ((svc = OSDynamicCast(IOService, it->getNextObject())) != NULL) {
            if (OSDynamicCast(IOPCIDevice, svc)) {
                cleared += stripArEjectableNode(svc);
            }
        }
        it->release();
    }
    return cleared;
}

bool OpenUSB4::init(OSDictionary *dict) {
    if (!super::init(dict)) {
        return false;
    }
    fPCIDevice = nullptr;
    fBar0Map = nullptr;
    fBar0Base = nullptr;
    fBar0Len = 0;
    fPCIOpened = false;
    fHopCount = 0;
    fForcePowerAsserted = false;
    fArEjectableSweepLeft = 0;
    fPmCapOffset = 0;

    fTxRingDescMem = nullptr;
    fRxRingDescMem = nullptr;
    fTxBufMem = nullptr;
    fRxBufMem = nullptr;
    fTxRing = nullptr;
    fRxRing = nullptr;
    fTxRingPhys = 0;
    fRxRingPhys = 0;
    fTxBufVirt = nullptr;
    fRxBufVirt = nullptr;
    fTxBufPhys = 0;
    fRxBufPhys = 0;
    fTxHead = 0;
    fRxCons = 0;
    fRxNext = 0;
    fCfgSeq = 0;
    fRingsStarted = false;
    fUseZeroSof = true; // Match Windows Usb4HostRouter.sys (SOF=0, EOF=PDF)
    fIsDiscrete = false;
    fIcmMode = false;
    fIcmOps = kUSB4IcmOpsIcl;
    fNativeUsb4Granted = false;
    fNetEnabled = true;
    fTbipE2eEnabled = true;
    fIcmMsiVector = 0;
    fPlatOscSupport = 0;
    fIcmProtoVersion = 0;
    fIcmSecurityLevel = 0;

    bzero(fPorts, sizeof(fPorts));
    fPortCount = 0;
    fHostVer = 0;
    fHostUpPort = 0;
    bzero(fSwCmLocalUuid, sizeof(fSwCmLocalUuid));
    fSleeping = false;
    fWakeCount = 0;

    fTbController = nullptr;
    fTbLocalNode = nullptr;
    fTbRootSwitch = nullptr;
    fTbGeneration = 0;
    fDomainUuid[0] = '\0';

    fWorkLoop = nullptr;
    fInterruptSource = nullptr;
    fHotPlugTimer = nullptr;
    fPollTimer = nullptr;
    fTbipRxIrqCount = 0;
    fTbipTxIrqCount = 0;
    fTbipRxOverflowCount = 0;
    fTbipServiceCalls = 0;
    fTbipLastNotify0 = 0;
    fTbipLastNotify1 = 0;
    fLastOutUptime = 0;
    fLastOutToRxUs = 0;
    fIrqCount = 0;
    fEventCount = 0;
    fPollRxCount = 0;
    fXDomainReqCount = 0;
    fXDomainRespCount = 0;
    bzero(fDeferredIcmQueue, sizeof(fDeferredIcmQueue));
    bzero(fDeferredIcmQueueLen, sizeof(fDeferredIcmQueueLen));
    fDeferredIcmHead = 0;
    fDeferredIcmTail = 0;
    fIcmRescanPending = false;
    fIcmEventsBlocked = false;
    fIcmPhyPortResetDone = false;

    fTxTail = 0;
    fXdUp = false;
    fXdRoute = 0;
    bzero(fXdLocalUuid, sizeof(fXdLocalUuid));
    bzero(fXdRemoteUuid, sizeof(fXdRemoteUuid));
    bzero(fXdRootUuid, sizeof(fXdRootUuid));
    fXdLinkInfo = 0;
    fLocalMaxHop = 15;
    bzero(fXdLocalMac, sizeof(fXdLocalMac));
    bzero(fXdPropBlock, sizeof(fXdPropBlock));
    fXdPropBlockLen = 0;
    fXdPropGen = 0;
    fTbipLoginSent = false;
    fTbipLoginReceived = false;
    fColdBootPretrainedLink = false;
    fColdBootLoginKicks = 0;
    fColdBootKickTicks = 0;
    fTbipStartLoginPending = false;
    fTbipPathTeardownFailed = false;
    fTbipTxStallTicks = 0;
    fTbipTxStallRebuilds = 0;
    fTbipTxWatchCons = 0;
    fTbipLocalTxPath = 0;
    fTbipRemoteTxPath = 0;
    fTbipCmdId = 0;
    fTbipLoginRetries = 0;
    fTbipLoginTicks = 0;
    fTbipAcceptLogin = false;
    fTbipLoginWorkArmed = false;
    fTbipTearDownPending = false;
    fTbipTearDownRearm = false;
    fTbipTearDownSendLogout = false;
    fNetFrameId = 0;
    fTbipReasmActive = false;
    fTbipReasmFrameCount = 0;
    fTbipReasmFrameId = 0;
    fTbipReasmNextIndex = 0;
    fTbipRxCrcErr = 0;
    fTbipRxOverErr = 0;
    fTbipRxLenErr = 0;
    fTbipRxMissedErr = 0;
    fNetPollTimer = nullptr;
    bzero(fTbipPeerMac, sizeof(fTbipPeerMac));
    fTbipPeerMacLen = 0;
    fXdTimer = nullptr;
    fNetController = nullptr;
    fNetLock = IOLockAlloc();
    fNetRingStarted = false;
    fNetTxRingDescMem = nullptr;
    fNetRxRingDescMem = nullptr;
    fNetTxBufMem = nullptr;
    fNetRxBufMem = nullptr;
    fNetTxRing = nullptr;
    fNetRxRing = nullptr;
    fNetTxBufVirt = nullptr;
    fNetRxBufVirt = nullptr;
    fNetTxRingPhys = 0;
    fNetRxRingPhys = 0;
    fNetTxBufPhys = 0;
    fNetRxBufPhys = 0;
    fNetTxProd = 0;
    fNetTxCons = 0;
    fNetRxHead = 0;
    fNetRxNext = 0;
    fTbipTxCount = 0;
    fTbipRxCount = 0;
    fTbipRxDrop = 0;
    fXdUuidRespSent = 0;
    fXdPropsRespSent = 0;
    fXdErrRespSent = 0;
    fXdLastReqType = 0;
    fXdLastReqOffset = 0;
    fXdLastRespType = 0;
    fXdLastRespErr = 0;
    fXdLastRespLen = 0;
    fTbipConnectCooldown = 0;
    fXdTxCount = 0;
    fXdTxDropCount = 0;
    fTbipLoginReqSent = 0;
    fTbipLoginRespSent = 0;
    fTbipReasmLen = 0;
    fTbipReasmFrameId = 0;
    fTbipReasmFrameCount = 0;
    fTbipReasmNextIndex = 0;
    fLinkDiagDirty = false;
    fLinkDiagValid = false;
    fLinkDiagTicks = 0;
    fLinkDiagLast[0] = '\0';
    fXdState = 0;
    fXdBondingPossible = false;
    fXdTargetLinkWidth = 0;
    fXdPendLinkReq = 0;
    fXdPendLinkSeq = 0;
    fXdPendLinkTlw = 0;
    fXdPendLinkTls = 0;
    fXdPendLinkRoute = 0;
    fXdPendLinkLen = 0;
    fTbipPathsActive = false;
    fTbipLoginDelayTicks = 0;
    fTbipLoginPending = false;
    fTbipDisconnectPending = false;
    fInAsyncPacket = false;
    fPendingProbeMask = 0;
    fBootSettling = true;
    fBootSettleTicks = 0;
    fWatchdogTicks = 0;
    fLastCfgDiag[0] = '\0';
    return true;
}

IOService *OpenUSB4::probe(IOService *provider, SInt32 *score) {
    int disabled = 0;
    if (PE_parse_boot_argn("-openusb4_off", &disabled, sizeof(disabled)) ||
        PE_parse_boot_argn("-lnlusb4_off", &disabled, sizeof(disabled))) {
        LOG("probe: disabled via boot-arg (-openusb4_off / -lnlusb4_off)");
        return nullptr;
    }

    IOService *res = super::probe(provider, score);
    if (!res) {
        return nullptr;
    }

    IOPCIDevice *pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci) {
        return nullptr;
    }

    uint16_t vid = pci->configRead16(kIOPCIConfigVendorID);
    uint16_t did = pci->configRead16(kIOPCIConfigDeviceID);
    uint32_t classRev = pci->configRead32(kIOPCIConfigRevisionID);
    uint32_t classCode = classRev >> 8;

    LOG("probe: vid=0x%04x did=0x%04x class=0x%06x rev=0x%02x",
        vid, did, classCode, classRev & 0xff);

    const USB4PlatformEntry *plat = usb4FindPlatformByNhi(vid, did);
    if (!plat) {
        return nullptr;
    }
    if (vid == USB4_PCI_VENDOR_AMD) {
        int enabled=0;
        if (!PE_parse_boot_argn("-xyusb4cm",&enabled,sizeof(enabled)) ||
            !phoenix::match(pci->configRead32(0),classCode,
                            pci->getDeviceNumber(),pci->getFunctionNumber())) return nullptr;
        fPhoenix=true;
    }

    fIcmOps = plat->icmOps;
    LOG("probe: matched %s (0x%04x:0x%04x) icmOps=%u",
        plat->modelName, vid, did, fIcmOps);

    return res;
}

uint32_t OpenUSB4::readMMIO32(uint32_t offset) const {
    if (!fBar0Base || offset + 4 > fBar0Len) {
        return 0xffffffffU;
    }
    return OSReadLittleInt32(fBar0Base, offset);
}

void OpenUSB4::writeMMIO32(uint32_t offset, uint32_t val) const {
    if (!fBar0Base || offset + 4 > fBar0Len) {
        return;
    }
    OSWriteLittleInt32(fBar0Base, offset, val);
}

void OpenUSB4::publishHexProp(const char *key, uint64_t val, unsigned int bits) {
    char buf[32];
    if (bits == 64) {
        snprintf(buf, sizeof(buf), "0x%016llx", (unsigned long long)val);
    } else if (bits == 16) {
        snprintf(buf, sizeof(buf), "0x%04x", (unsigned int)(val & 0xffff));
    } else {
        snprintf(buf, sizeof(buf), "0x%08x", (unsigned int)(val & 0xffffffffU));
    }
    setProperty(key, buf);
}

void OpenUSB4::probePCIConfig() {
    uint16_t vid = fPCIDevice->configRead16(kIOPCIConfigVendorID);
    uint16_t did = fPCIDevice->configRead16(kIOPCIConfigDeviceID);
    uint16_t cmd = fPCIDevice->configRead16(kIOPCIConfigCommand);
    uint16_t sts = fPCIDevice->configRead16(kIOPCIConfigStatus);
    uint32_t bar0Lo = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0);
    uint32_t bar0Hi = fPCIDevice->configRead32(kIOPCIConfigBaseAddress1);
    uint64_t bar0 = ((uint64_t)bar0Hi << 32) | (bar0Lo & ~0xfULL);

    UInt8 pmCapOffset = 0;
    uint32_t pmCsr = 0xffffffffU;
    if (fPCIDevice->findPCICapability(kIOPCIPowerManagementCapability, &pmCapOffset)) {
        fPmCapOffset = pmCapOffset;
        pmCsr = fPCIDevice->configRead32(static_cast<UInt8>(pmCapOffset + 4));
    }

    LOG("PCI: VID=0x%04x DID=0x%04x CMD=0x%04x STS=0x%04x BAR0=0x%016llx PMCSR=0x%08x",
        vid, did, cmd, sts, (unsigned long long)bar0, pmCsr);

    publishHexProp("Probe_PCI_CMD", cmd, 16);
    publishHexProp("Probe_PCI_PMCSR", pmCsr, 32);

    // Discrete controllers (e.g. Maple Ridge) do not implement integrated ICL VS_CAP_* registers.
    if (!fIsDiscrete) {
        uint32_t vsCap9  = fPCIDevice->configRead32(NHI_CFG_VS_CAP_9);
        uint32_t vsCap10 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_10);
        uint32_t vsCap11 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_11);
        uint32_t vsCap18 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_18);
        uint32_t vsCap19 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_19);
        uint32_t vsCap22 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_22);

        LOG("PCI: VS_CAP_9=0x%08x (FW_READY=%u) VS_CAP_22=0x%08x (FP=%u DELAY=0x%02x)",
            vsCap9, (vsCap9 & VS_CAP_9_FW_READY) ? 1 : 0,
            vsCap22, (vsCap22 & VS_CAP_22_FORCE_POWER) ? 1 : 0,
            (vsCap22 & VS_CAP_22_DMA_DELAY_MASK) >> VS_CAP_22_DMA_DELAY_SHIFT);

        publishHexProp("Probe_VS_CAP_9", vsCap9, 32);
        publishHexProp("Probe_VS_CAP_10", vsCap10, 32);
        publishHexProp("Probe_VS_CAP_11", vsCap11, 32);
        publishHexProp("Probe_VS_CAP_18", vsCap18, 32);
        publishHexProp("Probe_VS_CAP_19", vsCap19, 32);
        publishHexProp("Probe_VS_CAP_22", vsCap22, 32);
    }
}

void OpenUSB4::probeMMIO() {
    fPCIDevice->setMemoryEnable(true);
    fPCIDevice->setBusMasterEnable(true);

    fBar0Map = fPCIDevice->mapDeviceMemoryWithIndex(0);
    if (!fBar0Map) {
        LOG("MMIO: mapDeviceMemoryWithIndex(0) FAILED");
        setProperty("Probe_MMIO_Status", "map_failed");
        return;
    }

    fBar0Base = reinterpret_cast<volatile uint8_t *>(fBar0Map->getVirtualAddress());
    fBar0Len = static_cast<uint32_t>(fBar0Map->getLength());
    publishHexProp("Probe_BAR0_Len", fBar0Len, 32);

    if (fBar0Len < NHI_BAR0_MIN_LEN) {
        setProperty("Probe_MMIO_Status", "too_small");
        return;
    }

    uint32_t hopReg     = readMMIO32(NHI_REG_HOP_COUNT);
    uint32_t dmaMisc    = readMMIO32(NHI_REG_DMA_MISC);
    uint32_t fwSts      = readMMIO32(NHI_REG_FW_STS);
    uint32_t outMail    = readMMIO32(NHI_REG_OUTMAIL_CMD);
    uint32_t ringNotify = readMMIO32(NHI_REG_RING_NOTIFY_BASE);
    uint32_t ringIntMsk = readMMIO32(NHI_REG_RING_INTERRUPT_BASE);

    fHopCount = hopReg & NHI_REG_HOP_COUNT_MASK;

    LOG("MMIO: REG_CAPS=0x%08x hops=%u DMA_MISC=0x%08x FW_STS=0x%08x OUTMAIL=0x%08x NOTIFY0=0x%08x INT_MASK0=0x%08x",
        hopReg, fHopCount, dmaMisc, fwSts, outMail, ringNotify, ringIntMsk);

    setProperty("Probe_MMIO_Status", (hopReg == 0xffffffffU) ? "all_ones" : "ok");
    publishHexProp("Probe_REG_CAPS", hopReg, 32);
    setProperty("Probe_Hop_Count", (uint64_t)fHopCount, 32);
    publishHexProp("Probe_REG_DMA_MISC", dmaMisc, 32);
    publishHexProp("Probe_REG_RESET", readMMIO32(NHI_REG_RESET), 32);
    publishHexProp("Probe_REG_FW_STS", fwSts, 32);
    publishHexProp("Probe_REG_OUTMAIL", outMail, 32);
    publishHexProp("Probe_RING_NOTIFY0", ringNotify, 32);
    publishHexProp("Probe_RING_INT_MASK0", ringIntMsk, 32);
}

void OpenUSB4::probeACPI() {
    // 1. Inspect TDM0 _DSD (read-only)
    OSObject *acpiProp = fPCIDevice->copyProperty("acpi-device");
    IOACPIPlatformDevice *tdmAcpi = OSDynamicCast(IOACPIPlatformDevice, acpiProp);
    if (tdmAcpi && tdmAcpi->validateObject("_DSD") == kIOReturnSuccess) {
        OSObject *dsdRes = nullptr;
        if (tdmAcpi->evaluateObject("_DSD", &dsdRes) == kIOReturnSuccess && dsdRes) {
            setProperty("Probe_ACPI_TDM0_DSD", dsdRes);
        }
        OSSafeReleaseNULL(dsdRes);
    }
    OSSafeReleaseNULL(acpiProp);

    // 2. Check Platform-Wide _SB._OSC (UUID 0811B06E-4A27-44F9-8D60-3CBBC22E7B48, Query=1)
    IORegistryEntry *sbEntry = IORegistryEntry::fromPath("IOACPIPlane:/_SB");
    IOACPIPlatformDevice *sbAcpi = OSDynamicCast(IOACPIPlatformDevice, sbEntry);
    if (sbAcpi && sbAcpi->validateObject("_OSC") == kIOReturnSuccess) {
        static const uint8_t platUuid[16] = {
            0x6e, 0xb0, 0x11, 0x08,
            0x27, 0x4a,
            0xf9, 0x44,
            0x8d, 0x60,
            0x3c, 0xbb, 0xc2, 0x2e, 0x7b, 0x48
        };
        // Query=1, Support: BIT(18) = Native USB4 Support
        uint32_t caps[2] = { 0x00000001U, (1U << 18) };
        OSData *uuidData = OSData::withBytes(platUuid, sizeof(platUuid));
        OSNumber *revNum = OSNumber::withNumber(1ULL, 32);
        OSNumber *cntNum = OSNumber::withNumber(2ULL, 32);
        OSData *capData  = OSData::withBytes(caps, sizeof(caps));
        if (uuidData && revNum && cntNum && capData) {
            OSObject *params[4] = { uuidData, revNum, cntNum, capData };
            OSObject *result = nullptr;
            if (sbAcpi->evaluateObject("_OSC", &result, params, 4) == kIOReturnSuccess && result) {
                OSData *outData = OSDynamicCast(OSData, result);
                if (outData && outData->getLength() >= 8) {
                    const uint32_t *out = reinterpret_cast<const uint32_t *>(outData->getBytesNoCopy());
                    LOG("ACPI(_SB._OSC Platform Query): status=0x%08x support=0x%08x (USB4_BIT18=%u)",
                        out[0], out[1], (out[1] & (1U << 18)) ? 1 : 0);
                    fPlatOscSupport = out[1];
                    publishHexProp("Probe_PlatOSC_Status", out[0], 32);
                    publishHexProp("Probe_PlatOSC_Support", out[1], 32);
                }
            }
            OSSafeReleaseNULL(result);
        }
        OSSafeReleaseNULL(uuidData);
        OSSafeReleaseNULL(revNum);
        OSSafeReleaseNULL(cntNum);
        OSSafeReleaseNULL(capData);
    }
    OSSafeReleaseNULL(sbEntry);
}

bool OpenUSB4::arOsupHandshake() {
    // Mirror OEM DSDT \_GPE.OSUP(MMTB(), 0) as an idempotent re-handshake
    // after BAR0 is mapped: DP2T (BAR0+0x54C) = 0x0D, poll DT2P (BAR0+0x548)
    // bit0 up to 100 x 50ms, bail out if DT2P == 0xFFFFFFFF (the default
    // cloaked value after TBFP force power, before OSUP exposes VID/DID),
    // then clear DP2T.
    if (!fBar0Base || fBar0Len < (NHI_AR_REG_DP2T + sizeof(uint32_t))) {
        setProperty("Stage2_AR_OSUP", "no_bar0");
        return false;
    }

    uint32_t dt2p = readMMIO32(NHI_AR_REG_DT2P);
    publishHexProp("Stage2_AR_DT2P_Before", dt2p, 32);
    writeMMIO32(NHI_AR_REG_DP2T, NHI_AR_DP2T_OSUP);

    bool acked = false;
    uint32_t polls = 0;
    for (uint32_t i = 0; i < NHI_AR_OSUP_POLLS; i++) {
        IOSleep(NHI_AR_OSUP_DELAY_MS);
        polls = i + 1;
        dt2p = readMMIO32(NHI_AR_REG_DT2P);
        if (dt2p == NHI_AR_DT2P_CLOAKED) {
            setProperty("Stage2_AR_OSUP", "dev_cloaked");
            publishHexProp("Stage2_AR_DT2P_Final", dt2p, 32);
            publishHexProp("Stage2_AR_OSUP_Polls", polls, 32);
            writeMMIO32(NHI_AR_REG_DP2T, NHI_AR_DP2T_CLEAR);
            LOG("AR OSUP: device cloaked after %u polls (DT2P=0x%08x)", polls, dt2p);
            return false;
        }
        if (dt2p & NHI_AR_DT2P_ACK) {
            acked = true;
            break;
        }
    }

    writeMMIO32(NHI_AR_REG_DP2T, NHI_AR_DP2T_CLEAR);
    publishHexProp("Stage2_AR_DT2P_Final", dt2p, 32);
    publishHexProp("Stage2_AR_DP2T_Final", readMMIO32(NHI_AR_REG_DP2T), 32);
    publishHexProp("Stage2_AR_OSUP_Polls", polls, 32);
    setProperty("Stage2_AR_OSUP", acked ? "ack" : "timeout");
    LOG("AR OSUP: %s after %u polls (DT2P=0x%08x)", acked ? "ack" : "timeout", polls, dt2p);
    return acked;
}

bool OpenUSB4::assertForcePower(bool enable) {
    // Alpine Ridge (NUC8) has no ICL VSEC ForcePower register; its NHI is
    // powered by OEM \_SB.TBFP(One, One) from the force-power SSDT. Touching
    // PCI config 0xfc on AR would hit unrelated capabilities — leave it alone.
    if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
        // informational tag only: AR power-on is performed by OEM \_SB.TBFP
        // in the SSDT _INI path, not by this driver.
        setProperty("Stage2_ForcePower", "oem_tbfp_acpi");
        fForcePowerAsserted = false;
        if (enable) {
            (void)arOsupHandshake();
        }
        return true;
    }
    if (fIsDiscrete) {
        return true;
    }
    uint32_t val = fPCIDevice->configRead32(NHI_CFG_VS_CAP_22);
    if (enable) {
        val |= VS_CAP_22_FORCE_POWER;
        val &= ~VS_CAP_22_DMA_DELAY_MASK;
        val |= (0x22U << VS_CAP_22_DMA_DELAY_SHIFT);
    } else {
        val &= ~VS_CAP_22_FORCE_POWER;
    }
    fPCIDevice->configWrite32(NHI_CFG_VS_CAP_22, val);
    fForcePowerAsserted = enable;
    publishHexProp("Stage2_VS_CAP_22_After", fPCIDevice->configRead32(NHI_CFG_VS_CAP_22), 32);

    if (!enable) {
        return true;
    }

    // Match Linux icl_nhi_force_power(): 350 x 3ms (~1.05s recommended timeout)
    // instead of 500ms, which can be too short on Tiger Lake NHI firmware load.
    for (int i = 0; i < 350; i++) {
        uint32_t cap9 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_9);
        if (cap9 & VS_CAP_9_FW_READY) {
            LOG("ForcePower: FW_READY asserted after %dms (cap9=0x%08x)", i * 3, cap9);
            publishHexProp("Stage2_VS_CAP_9_After", cap9, 32);
            publishHexProp("Stage2_REG_FW_STS_After", readMMIO32(NHI_REG_FW_STS), 32);
            publishHexProp("Stage2_REG_OUTMAIL_After", readMMIO32(NHI_REG_OUTMAIL_CMD), 32);
            return true;
        }
        IOSleep(3);
    }
    uint32_t cap9 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_9);
    publishHexProp("Stage2_VS_CAP_9_After", cap9, 32);
    publishHexProp("Stage2_REG_FW_STS_After", readMMIO32(NHI_REG_FW_STS), 32);
    publishHexProp("Stage2_REG_OUTMAIL_After", readMMIO32(NHI_REG_OUTMAIL_CMD), 32);
    LOG("ForcePower: timeout waiting for FW_READY (cap9=0x%08x fw_sts=0x%08x outmail=0x%08x)",
        cap9, readMMIO32(NHI_REG_FW_STS), readMMIO32(NHI_REG_OUTMAIL_CMD));
    return false;
}

void OpenUSB4::configureLTR() {
    // ICL VSEC LTR registers (VS_CAP_15/16) do not exist on discrete controllers.
    if (fIsDiscrete) {
        return;
    }
    // Matches Linux icl_nhi_set_ltr()
    uint32_t maxLtr = fPCIDevice->configRead32(NHI_CFG_VS_CAP_16) & 0xffffU;
    uint32_t ltr = (maxLtr << 16) | maxLtr;
    fPCIDevice->configWrite32(NHI_CFG_VS_CAP_15, ltr);
    publishHexProp("Stage2_VS_CAP_16", maxLtr, 32);
    publishHexProp("Stage2_VS_CAP_15_After", fPCIDevice->configRead32(NHI_CFG_VS_CAP_15), 32);
}

void OpenUSB4::evalTDM0PS0() {
    OSObject *acpiProp = fPCIDevice->copyProperty("acpi-device");
    IOACPIPlatformDevice *tdmAcpi = OSDynamicCast(IOACPIPlatformDevice, acpiProp);
    if (tdmAcpi && tdmAcpi->validateObject("_PS0") == kIOReturnSuccess) {
        IOReturn ret = tdmAcpi->evaluateObject("_PS0");
        setProperty("Stage2_TDM0_PS0", (ret == kIOReturnSuccess) ? "ok" : "err");
    } else {
        setProperty("Stage2_TDM0_PS0", "missing");
    }
    OSSafeReleaseNULL(acpiProp);
}

void OpenUSB4::evalTDM0PS3() {
    OSObject *acpiProp = fPCIDevice->copyProperty("acpi-device");
    IOACPIPlatformDevice *tdmAcpi = OSDynamicCast(IOACPIPlatformDevice, acpiProp);
    if (tdmAcpi && tdmAcpi->validateObject("_PS3") == kIOReturnSuccess) {
        IOReturn ret = tdmAcpi->evaluateObject("_PS3");
        setProperty("Stage5_TDM0_PS3", (ret == kIOReturnSuccess) ? "ok" : "err");
    } else {
        setProperty("Stage5_TDM0_PS3", "missing");
    }
    OSSafeReleaseNULL(acpiProp);
}

uint16_t OpenUSB4::setPCIPowerStateD3(bool toD3) {
    if (!fPCIDevice) {
        return 0xffffU;
    }
    if (fPmCapOffset == 0) {
        UInt8 off = 0;
        if (fPCIDevice->findPCICapability(kIOPCIPowerManagementCapability, &off)) {
            fPmCapOffset = off;
        }
    }
    if (fPmCapOffset == 0) {
        return 0xffffU;
    }

    UInt8 pmcsrOff = static_cast<UInt8>(fPmCapOffset + 4);
    uint16_t pmcsr = fPCIDevice->configRead16(pmcsrOff);
    if (pmcsr == 0xffffU) {
        return pmcsr;
    }

    uint16_t targetState = toD3 ? static_cast<uint16_t>(kPCIPMCSPowerStateD3)
                                : static_cast<uint16_t>(kPCIPMCSPowerStateD0);
    if ((pmcsr & kPCIPMCSPowerStateMask) != targetState) {
        // Clear bits [1:0] and set target D-state; do not write 1 to RW1C PME_Status (bit 15)
        uint16_t newPmcsr = static_cast<uint16_t>((pmcsr & ~(kPCIPMCSPowerStateMask | 0x8000U)) | targetState);
        fPCIDevice->configWrite16(pmcsrOff, newPmcsr);
        IOSleep(10); // PCI PM spec D0<->D3hot transition delay
        pmcsr = fPCIDevice->configRead16(pmcsrOff);
    }
    return pmcsr;
}

void OpenUSB4::negotiateUSB4OSC() {
    IORegistryEntry *sbEntry = IORegistryEntry::fromPath("IOACPIPlane:/_SB");
    IOACPIPlatformDevice *sbAcpi = OSDynamicCast(IOACPIPlatformDevice, sbEntry);
    if (!sbAcpi || sbAcpi->validateObject("_OSC") != kIOReturnSuccess) {
        setProperty("Stage3_OSC_State", "no_sb_osc");
        OSSafeReleaseNULL(sbEntry);
        return;
    }

    // 1. Platform-Wide _OSC (0811B06E-4A27-44F9-8D60-3CBBC22E7B48): Query=1 then Query=0
    // Keep common platform support bits (PR3=BIT(2), HotplugOST=BIT(1), NativeUSB4=BIT(18))
    static const uint8_t platUuid[16] = {
        0x6e, 0xb0, 0x11, 0x08, 0x27, 0x4a, 0xf9, 0x44,
        0x8d, 0x60, 0x3c, 0xbb, 0xc2, 0x2e, 0x7b, 0x48
    };
    uint32_t platCaps[2] = { 0x00000001U, (1U << 1) | (1U << 2) | (1U << 18) };
    {
        OSData *u = OSData::withBytes(platUuid, 16);
        OSNumber *r = OSNumber::withNumber(1ULL, 32);
        OSNumber *c = OSNumber::withNumber(2ULL, 32);
        OSData *b = OSData::withBytes(platCaps, sizeof(platCaps));
        if (u && r && c && b) {
            OSObject *p[4] = { u, r, c, b };
            OSObject *res = nullptr;
            if (sbAcpi->evaluateObject("_OSC", &res, p, 4) == kIOReturnSuccess && res) {
                OSData *od = OSDynamicCast(OSData, res);
                if (od && od->getLength() >= 8) {
                    const uint32_t *o = reinterpret_cast<const uint32_t *>(od->getBytesNoCopy());
                    platCaps[1] &= o[1];
                }
            }
            OSSafeReleaseNULL(res);
        }
        OSSafeReleaseNULL(u); OSSafeReleaseNULL(r); OSSafeReleaseNULL(c); OSSafeReleaseNULL(b);
    }

    if (platCaps[1] & (1U << 18)) {
        platCaps[0] = 0x00000000U; // Query=0 (commit)
        OSData *u = OSData::withBytes(platUuid, 16);
        OSNumber *r = OSNumber::withNumber(1ULL, 32);
        OSNumber *c = OSNumber::withNumber(2ULL, 32);
        OSData *b = OSData::withBytes(platCaps, sizeof(platCaps));
        if (u && r && c && b) {
            OSObject *p[4] = { u, r, c, b };
            OSObject *res = nullptr;
            if (sbAcpi->evaluateObject("_OSC", &res, p, 4) == kIOReturnSuccess && res) {
                OSData *od = OSDynamicCast(OSData, res);
                if (od && od->getLength() >= 8) {
                    const uint32_t *o = reinterpret_cast<const uint32_t *>(od->getBytesNoCopy());
                    publishHexProp("Stage3_PlatOSC_Q0_Sts", o[0], 32);
                    publishHexProp("Stage3_PlatOSC_Q0_Sup", o[1], 32);
                }
            }
            OSSafeReleaseNULL(res);
        }
        OSSafeReleaseNULL(u); OSSafeReleaseNULL(r); OSSafeReleaseNULL(c); OSSafeReleaseNULL(b);
    }

    // 2. USB4 _OSC (23A0D13A-26AB-486C-9C5F-0FFA525A575A): Query=1 then Query=0
    static const uint8_t usb4Uuid[16] = {
        0x3a, 0xd1, 0xa0, 0x23, 0xab, 0x26, 0x6c, 0x48,
        0x9c, 0x5f, 0x0f, 0xfa, 0x52, 0x5a, 0x57, 0x5a
    };
    uint32_t usbCaps[3] = { 0x00000001U, 0x00000000U, 0x0000000fU };
    bool usb4Ok = false;
    {
        OSData *u = OSData::withBytes(usb4Uuid, 16);
        OSNumber *r = OSNumber::withNumber(1ULL, 32);
        OSNumber *c = OSNumber::withNumber(3ULL, 32);
        OSData *b = OSData::withBytes(usbCaps, sizeof(usbCaps));
        if (u && r && c && b) {
            OSObject *p[4] = { u, r, c, b };
            OSObject *res = nullptr;
            if (sbAcpi->evaluateObject("_OSC", &res, p, 4) == kIOReturnSuccess && res) {
                OSData *od = OSDynamicCast(OSData, res);
                if (od && od->getLength() >= 12) {
                    const uint32_t *o = reinterpret_cast<const uint32_t *>(od->getBytesNoCopy());
                    publishHexProp("Stage3_USB4OSC_Q1_Sts", o[0], 32);
                    publishHexProp("Stage3_USB4OSC_Q1_Ctrl", o[2], 32);
                    if ((o[0] & ~0x1U) == 0 && (o[2] & 0x0fU) != 0) {
                        usbCaps[2] &= o[2];
                        usb4Ok = true;
                    }
                }
            }
            OSSafeReleaseNULL(res);
        }
        OSSafeReleaseNULL(u); OSSafeReleaseNULL(r); OSSafeReleaseNULL(c); OSSafeReleaseNULL(b);
    }

    if (usb4Ok) {
        usbCaps[0] = 0x00000000U; // Query=0 (grant USB4 native control!)
        OSData *u = OSData::withBytes(usb4Uuid, 16);
        OSNumber *r = OSNumber::withNumber(1ULL, 32);
        OSNumber *c = OSNumber::withNumber(3ULL, 32);
        OSData *b = OSData::withBytes(usbCaps, sizeof(usbCaps));
        if (u && r && c && b) {
            OSObject *p[4] = { u, r, c, b };
            OSObject *res = nullptr;
            if (sbAcpi->evaluateObject("_OSC", &res, p, 4) == kIOReturnSuccess && res) {
                OSData *od = OSDynamicCast(OSData, res);
                if (od && od->getLength() >= 12) {
                    const uint32_t *o = reinterpret_cast<const uint32_t *>(od->getBytesNoCopy());
                    publishHexProp("Stage3_USB4OSC_Q0_Sts", o[0], 32);
                    publishHexProp("Stage3_USB4OSC_Q0_Ctrl", o[2], 32);
                    if ((o[0] & ~0x1U) == 0 && (o[2] & 0x0fU) != 0) {
                        fNativeUsb4Granted = true;
                    }
                }
            }
            OSSafeReleaseNULL(res);
        }
        OSSafeReleaseNULL(u); OSSafeReleaseNULL(r); OSSafeReleaseNULL(c); OSSafeReleaseNULL(b);
    }

    OSSafeReleaseNULL(sbEntry);
}

IOBufferMemoryDescriptor *OpenUSB4::allocDMABuffer(size_t bytes, uint64_t *outPhys, void **outVirt) {
    // Prefer 32-bit addressable physically contiguous page-aligned DMA buffer; fallback to 64-bit
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task,
        kIODirectionInOut | kIOMemoryPhysicallyContiguous,
        bytes,
        0x00000000fffff000ULL);
    if (!mem) {
        mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task,
            kIODirectionInOut | kIOMemoryPhysicallyContiguous,
            bytes,
            0xfffffffffffff000ULL);
    }
    if (!mem) {
        // v0.9.60 diagnostic: record which contiguous-DMA allocation failed,
        // so a reconnect failure can be distinguished from a BAR0/hopCount fault.
        char d[128];
        snprintf(d, sizeof(d), "alloc_null bytes=%zu (32bit+64bit physical contiguous)", bytes);
        setProperty("Stage7_DmaAllocFail", d);
        return nullptr;
    }
    if (mem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        mem->release();
        char d[128];
        snprintf(d, sizeof(d), "prepare_fail bytes=%zu", bytes);
        setProperty("Stage7_DmaAllocFail", d);
        return nullptr;
    }

    IOByteCount segLen = 0;
    IOPhysicalAddress phys = mem->getPhysicalSegment(0, &segLen);
    if (!phys || segLen < bytes) {
        mem->complete(kIODirectionInOut);
        mem->release();
        char d[128];
        snprintf(d, sizeof(d), "segment_fail bytes=%zu segLen=%llu",
                 bytes, (unsigned long long)segLen);
        setProperty("Stage7_DmaAllocFail", d);
        return nullptr;
    }

    void *virt = mem->getBytesNoCopy();
    bzero(virt, bytes);
    *outPhys = phys;
    *outVirt = virt;
    return mem;
}

bool OpenUSB4::initControlRings() {
    if (fPhoenix && (fControlHeld || ringHeld70 || fRingsStarted || !fPhoenixOwned)) return false;
    if (!fBar0Base || fHopCount == 0 || fHopCount > 64) {
        LOG("initControlRings: invalid hop count %u", fHopCount);
        return false;
    }

    void *txRingV = nullptr;
    void *rxRingV = nullptr;
    void *txBufV  = nullptr;
    void *rxBufV  = nullptr;

    fTxRingDescMem = allocDMABuffer(CTRL_TX_RING_SIZE * sizeof(NHIRingDesc), &fTxRingPhys, &txRingV);
    fRxRingDescMem = allocDMABuffer(CTRL_RX_RING_SIZE * sizeof(NHIRingDesc), &fRxRingPhys, &rxRingV);
    fTxBufMem      = allocDMABuffer(CTRL_TX_RING_SIZE * CTRL_FRAME_SIZE, &fTxBufPhys, &txBufV);
    fRxBufMem      = allocDMABuffer(CTRL_RX_RING_SIZE * CTRL_FRAME_SIZE, &fRxBufPhys, &rxBufV);

    if (!fTxRingDescMem || !fRxRingDescMem || !fTxBufMem || !fRxBufMem) {
        LOG("initControlRings: DMA buffer allocation failed");
        stopControlRings();
        return false;
    }

    fTxRing = reinterpret_cast<volatile NHIRingDesc *>(txRingV);
    fRxRing = reinterpret_cast<volatile NHIRingDesc *>(rxRingV);
    fTxBufVirt = reinterpret_cast<uint8_t *>(txBufV);
    fRxBufVirt = reinterpret_cast<uint8_t *>(rxBufV);

    if (fPhoenix) {
        IOBufferMemoryDescriptor *mem[]={fTxRingDescMem,fRxRingDescMem,fTxBufMem,fRxBufMem};
        uint64_t *addr[]={&fTxRingPhys,&fRxRingPhys,&fTxBufPhys,&fRxBufPhys};
        for(unsigned i=0;i<4;i++) {
            auto cmd=IODMACommand::withSpecification(kIODMACommandOutputHost64,64,0,IODMACommand::kMapped,0,16);
            if (!cmd || cmd->setMemoryDescriptor(mem[i])!=kIOReturnSuccess) {
                OSSafeReleaseNULL(cmd);stopControlRings();return false;
            }
            fPhoenixMaps[i]=cmd;
            UInt64 offset=0;UInt32 count=1;IODMACommand::Segment64 seg={};
            if (cmd->gen64IOVMSegments(&offset,&seg,&count)!=kIOReturnSuccess || count!=1 ||
                seg.fLength!=mem[i]->getLength() || !seg.fIOVMAddr || (seg.fIOVMAddr&15)) {
                stopControlRings();return false;
            }
            *addr[i]=seg.fIOVMAddr;
        }
    }

    if (reprogramControlRings()) return true;
    stopControlRings();
    return false;
}

// Exact match for Linux nhi_disable_interrupts() (drivers/thunderbolt/nhi.c):
// mask all ring interrupt bits, then read/clear ALL notify registers.
void OpenUSB4::nhiDisableInterruptsHardware() {
    if (fPhoenix) { phoenixMask(); phoenixClear(); return; }
    if (!fBar0Base || fHopCount == 0 || fHopCount > 64) {
        return;
    }
    uint32_t intRegs = NHI_RING_INTERRUPT_REG_COUNT(fHopCount);
    for (uint32_t r = 0; r < intRegs; r++) {
        writeMMIO32(NHI_REG_RING_INTERRUPT_BASE + r * 4U, 0);
    }
    uint32_t notifyRegs = NHI_RING_NOTIFY_REG_COUNT(fHopCount);
    for (uint32_t r = 0; r < notifyRegs; r++) {
        (void)readMMIO32(NHI_REG_RING_NOTIFY_BASE + r * 4U);
    }
    (void)readMMIO32(NHI_REG_RING_INTERRUPT_BASE); // flush posted MMIO writes
}

bool OpenUSB4::reprogramControlRings() {
    if (!fBar0Base || !fTxRing || !fRxRing) {
        return false;
    }

    // Linux nhi_probe(): stop rings, then nhi_disable_interrupts()
    writeMMIO32(NHI_REG_TX_OPTIONS_BASE, 0);
    writeMMIO32(NHI_REG_RX_OPTIONS_BASE, 0);
    (void)readMMIO32(NHI_REG_TX_OPTIONS_BASE);
    nhiDisableInterruptsHardware();

    // Linux nhi_probe(): nhi_disable_interrupts() -> init_interrupts() before
    // any ring is started. Program throttling, DMA_MISC auto-clear, and all
    // ring INT_VEC_ALLOC entries (single-MSI fallback uses vector 0 for every
    // ring) before starting TX0/RX0, matching Linux ring_interrupt_active().
    if (!programRing0InterruptVector() && fPhoenix) return false;

    // Linux tb_ctl_start(): start TX first (used to ack hotplug packets), then RX,
    // then submit posted RX descriptors (tb_ctl_rx_submit -> tb_ring_rx).
    bzero(const_cast<NHIRingDesc *>(fTxRing), CTRL_TX_RING_SIZE * sizeof(NHIRingDesc));
    bzero(const_cast<NHIRingDesc *>(fRxRing), CTRL_RX_RING_SIZE * sizeof(NHIRingDesc));
    fTxHead = 0;
    fTxTail = 0;
    fRxNext = 0; // ring->tail: first descriptor not consumed by host
    fRxCons = 0; // ring->head: first NOT posted descriptor

    // --- tb_ring_start(ctl->tx) ---
    writeMMIO32(NHI_REG_TX_RING_BASE + 0, static_cast<uint32_t>(fTxRingPhys & 0xffffffffULL));
    writeMMIO32(NHI_REG_TX_RING_BASE + 4, static_cast<uint32_t>(fTxRingPhys >> 32));
    writeMMIO32(NHI_REG_TX_RING_BASE + 8, 0); // cons=0, prod=0
    writeMMIO32(NHI_REG_TX_RING_BASE + 12, CTRL_TX_RING_SIZE);
    writeMMIO32(NHI_REG_TX_OPTIONS_BASE + 4, 0);
    writeMMIO32(NHI_REG_TX_OPTIONS_BASE + 0, NHI_RING_FLAG_ENABLE | NHI_RING_FLAG_RAW);

    // Keep TX0 interrupt masked (ensureControlTxSlot polls COMPLETED in RAM;
    // unmasking TX0 causes spurious MSIs on every control packet).
    programRingInterruptVector(0);

    // --- tb_ring_start(ctl->rx) ---
    writeMMIO32(NHI_REG_RX_RING_BASE + 0, static_cast<uint32_t>(fRxRingPhys & 0xffffffffULL));
    writeMMIO32(NHI_REG_RX_RING_BASE + 4, static_cast<uint32_t>(fRxRingPhys >> 32));
    writeMMIO32(NHI_REG_RX_RING_BASE + 8, 0);
    writeMMIO32(NHI_REG_RX_RING_BASE + 12, (CTRL_FRAME_SIZE << 16) | CTRL_RX_RING_SIZE);
    // Linux tb_ctl_alloc(): sof_mask=0xffff, eof_mask=0xffff -> 0xffffffff
    writeMMIO32(NHI_REG_RX_OPTIONS_BASE + 4, 0xffffffffU);
    writeMMIO32(NHI_REG_RX_OPTIONS_BASE + 0, NHI_RING_FLAG_ENABLE | NHI_RING_FLAG_RAW);

    // Program RX0 interrupt vector, but keep hardware ring interrupts MASKED
    // until enableInterruptsHardware() runs after synchronous enumeration/icmInit.
    // Unmasking RX0 here causes wake-time MSIs to steal cfgRead() responses!
    uint32_t rxBit = fHopCount;
    programRingInterruptVector(rxBit);
    publishHexProp("Stage2_RING_INT_MASK0_Init", readMMIO32(NHI_REG_RING_INTERRUPT_BASE), 32);

    // --- tb_ctl_rx_submit(): post RX descriptors and ring_iowrite_cons(head) ---
    // Linux ring_full(): ((head + 1) % size) == tail, so at most size - 1
    // descriptors may be posted at once. ring_write_descriptors() writes the
    // descriptor at head, advances head, then calls ring_iowrite_cons(ring, head).
    for (uint16_t i = 0; i < CTRL_RX_RING_SIZE - 1; i++) {
        fRxRing[fRxCons].phys = fRxBufPhys + static_cast<uint64_t>(fRxCons) * CTRL_FRAME_SIZE;
        fRxRing[fRxCons].meta = nhiMakeDescMeta(0, 0, 0, NHI_DESC_FLAG_POSTED | NHI_DESC_FLAG_INTERRUPT);
        fRxRing[fRxCons].time = 0;
        fRxCons = (fRxCons + 1) % CTRL_RX_RING_SIZE;
    }
    memoryBarrier();
    writeMMIO32(NHI_REG_RX_RING_BASE + 8, static_cast<uint32_t>(fRxCons));

    uint32_t txOptRead = readMMIO32(NHI_REG_TX_OPTIONS_BASE);
    uint32_t rxOptRead = readMMIO32(NHI_REG_RX_OPTIONS_BASE);
    const unsigned required=NHI_RING_FLAG_ENABLE|NHI_RING_FLAG_RAW;
    if (fPhoenix && (txOptRead==~0u || rxOptRead==~0u || (txOptRead&required)!=required || (rxOptRead&required)!=required)) {
        fControlHeld=true;
        return false;
    }
    stale70=0;fReplyPort[0]=fReplyPort[1]=fReplyPort[2]=0;fReplyRoute2=0;fRingsStarted = true;
    uint32_t rxOpt4    = readMMIO32(NHI_REG_RX_OPTIONS_BASE + 4);
    uint32_t rxCpRead  = readMMIO32(NHI_REG_RX_RING_BASE + 8);
    LOG("initControlRings: started! TX0_OPT=0x%08x RX0_OPT=0x%08x RX0_OPT4=0x%08x RX_CP=0x%08x",
        txOptRead, rxOptRead, rxOpt4, rxCpRead);
    publishHexProp("Stage2_TX0_OPT", txOptRead, 32);
    publishHexProp("Stage2_RX0_OPT", rxOptRead, 32);
    publishHexProp("Stage2_RX0_OPT4", rxOpt4, 32);
    publishHexProp("Stage2_RX_CP_Init", rxCpRead, 32);
    publishHexProp("Stage2_TxRingPhys", fTxRingPhys, 64);
    publishHexProp("Stage2_RxRingPhys", fRxRingPhys, 64);
    publishHexProp("Stage2_TxBufPhys", fTxBufPhys, 64);
    publishHexProp("Stage2_RxBufPhys", fRxBufPhys, 64);
    return true;
}

// Linux nhi_enable_int_throttling() + ring_interrupt_active()
// (drivers/thunderbolt/nhi.c). REG_INT_VEC_ALLOC_BASE holds 4 bits per ring
// interrupt index: TX interrupt_index = hop (0..hop_count-1), RX
// interrupt_index = hop + hop_count (hop_count..2*hop_count-1).
//
// In the single-MSI fallback Linux still has ring->irq > 0 (a valid Linux IRQ
// number) and ring->vector == 0, so ring_interrupt_active() runs for EVERY
// ring: it sets REG_DMA_MISC_INT_AUTO_CLEAR, clears/assigns that ring's
// INT_VEC_ALLOC field to vector 0, and writes REG_INT_THROTTLING_RATE[0] = 500.
//
// The previous version only programmed INT_VEC_ALLOC for control TX0/RX0 and
// never for TBIP TX1/RX1. On a cold boot the BIOS/firmware can leave stale
// non-zero vectors in those fields; then TBIP ring completions raise an MSI
// for the wrong vector and the handler only drains RX on some unrelated
// interrupt (~1s ping latency). Clearing all ring vector fields up front
// matches Linux and removes the cold-boot dependence on reset register state.
bool OpenUSB4::programRing0InterruptVector() {
    if (fPhoenix) {
        if (!fPhoenixOwned || !fHopCount || fHopCount>21) return false;
        uint32_t misc=readMMIO32(NHI_REG_DMA_MISC);
        if (misc==~0u) return false;
        writeMMIO32(NHI_REG_DMA_MISC,phoenix::dmaMode(misc));
        programRingInterruptVector(0);
        programRingInterruptVector(fHopCount);
        return (readMMIO32(NHI_REG_DMA_MISC) & ((1u<<17)|4u))==(1u<<17);
    }
    if (!fBar0Base || fHopCount == 0 || fHopCount > 64) {
        return false;
    }

    // Linux nhi_enable_int_throttling(): 128us / 256ns = 500 for all 16 vectors.
    for (uint32_t v = 0; v < 16; v++) {
        writeMMIO32(NHI_REG_INT_THROTTLING_RATE + v * 4U,
                    500U & NHI_REG_INT_THROTTLING_RATE_INTERVAL_MASK);
    }

    // Intel NHI has QUIRK_AUTO_CLEAR_INT: REG_DMA_MISC bit2 must be set so
    // reading REG_RING_NOTIFY_BASE actually clears the status bits. Linux does
    // this for every ring with an IRQ assigned, including single-MSI vector 0.
    uint32_t dmaMisc = readMMIO32(NHI_REG_DMA_MISC);
    if (!(dmaMisc & NHI_REG_DMA_MISC_INT_AUTO_CLEAR)) {
        writeMMIO32(NHI_REG_DMA_MISC, dmaMisc | NHI_REG_DMA_MISC_INT_AUTO_CLEAR);
    }

    // One INT_VEC_ALLOC dword holds 8 four-bit interrupt indices, so BAR0
    // covers 8 * 8 = 64 interrupt indices (2 * hop_count for hop_count <= 32).
    uint32_t indexCount = 2U * fHopCount;
    if (indexCount > 64U) {
        indexCount = 64U;
    }
    for (uint32_t interruptIndex = 0; interruptIndex < indexCount; interruptIndex++) {
        programRingInterruptVector(interruptIndex);
    }
    (void)readMMIO32(NHI_REG_RING_INTERRUPT_BASE); // flush posted MMIO writes

    publishHexProp("Stage2_DMA_MISC_After", readMMIO32(NHI_REG_DMA_MISC), 32);
    publishHexProp("Stage2_INT_VEC0", readMMIO32(NHI_REG_INT_VEC_ALLOC_BASE), 32);
    publishHexProp("Stage2_INT_VEC1", readMMIO32(NHI_REG_INT_VEC_ALLOC_BASE + 4), 32);
    publishHexProp("Stage2_INT_VEC_Throttle", readMMIO32(NHI_REG_INT_THROTTLING_RATE), 32);
    return true;
}

// Exact equivalent of Linux ring_interrupt_active(ring, true) when ring->irq > 0
// (nhi.c:104-143), called for each ring as it is started (control rings and
// TBIP data rings). Keeps auto-clear, the ring's MSI vector assignment, and
// its vector's interrupt throttling consistent with Linux for every ring.
void OpenUSB4::programRingInterruptVector(uint32_t interruptIndex) {
    if (!fBar0Base || interruptIndex >= 64U) {
        return;
    }
    uint32_t dmaMisc = readMMIO32(NHI_REG_DMA_MISC);
    if (!fPhoenix && !(dmaMisc & NHI_REG_DMA_MISC_INT_AUTO_CLEAR)) {
        writeMMIO32(NHI_REG_DMA_MISC, dmaMisc | NHI_REG_DMA_MISC_INT_AUTO_CLEAR);
    }

    uint32_t off = NHI_REG_INT_VEC_ALLOC_BASE +
                   (interruptIndex / NHI_REG_INT_VEC_ALLOC_REGS) * 4U;
    uint32_t shift = (interruptIndex % NHI_REG_INT_VEC_ALLOC_REGS) * NHI_REG_INT_VEC_ALLOC_BITS;
    uint32_t val = readMMIO32(off);
    val &= ~(NHI_REG_INT_VEC_ALLOC_MASK << shift);
    val |= ((static_cast<uint32_t>(fIcmMsiVector) & NHI_REG_INT_VEC_ALLOC_MASK) << shift);
    writeMMIO32(off, val);

    // Linux indexes throttling by ring->vector (0 for the single-MSI case).
    writeMMIO32(NHI_REG_INT_THROTTLING_RATE +
                static_cast<uint32_t>(fIcmMsiVector) * 4U,
                500U & NHI_REG_INT_THROTTLING_RATE_INTERVAL_MASK);
}

// Linux nhi_mailbox_cmd(): write INMAIL_DATA then set OP_REQUEST|cmd in INMAIL_CMD,
// poll until firmware clears OP_REQUEST (500 ms timeout). Required by ICM firmware
// in NHI_FW_CM_MODE (OPMODE=3) before it will answer control ring packets.
bool OpenUSB4::nhiMailboxCmd(uint8_t cmd, uint32_t data) {
    if (!fBar0Base) {
        return false;
    }

    writeMMIO32(NHI_REG_INMAIL_DATA, data);
    uint32_t val = readMMIO32(NHI_REG_INMAIL_CMD);
    val &= ~(NHI_REG_INMAIL_CMD_MASK | NHI_REG_INMAIL_ERROR);
    val |= NHI_REG_INMAIL_OP_REQUEST | cmd;
    writeMMIO32(NHI_REG_INMAIL_CMD, val);

    for (uint32_t i = 0; i < 50; i++) {
        val = readMMIO32(NHI_REG_INMAIL_CMD);
        if (!(val & NHI_REG_INMAIL_OP_REQUEST)) {
            publishHexProp("Stage2_Inmail_Cmd_After", val, 32);
            LOG("Mailbox: cmd=0x%02x data=0x%08x done (inmail=0x%08x)", cmd, data, val);
            return (val & NHI_REG_INMAIL_ERROR) == 0;
        }
        IOSleep(10);
    }
    publishHexProp("Stage2_Inmail_Cmd_After", val, 32);
    LOG("Mailbox: cmd=0x%02x timeout (inmail=0x%08x)", cmd, val);
    return false;
}

// Linux pci.c:icl_nhi_lc_mailbox_cmd() + icl_nhi_lc_mailbox_cmd_complete().
// The Ice Lake+/Tiger Lake LC (LifeCycle) controller has a separate mailbox in
// PCI config space: write (cmd << 1) | VALID to VS_CAP_19, wait for DONE in
// VS_CAP_18, then clear VALID. On S3 suspend Linux sends ICL_LC_GO2SX so the
// firmware preserves its state across the sleep transition; without it, the
// firmware can lose the XDomain context and no re-plug can recover the control
// channel until a full reboot.
bool OpenUSB4::iclNhiLcMailboxCmd(uint8_t cmd) {
    if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
        setProperty("Stage5_LC_Mailbox", "not_applicable_alpine_ridge");
        return true;
    }
    if (fIsDiscrete || !fPCIDevice) {
        return false;
    }
    uint32_t out = (static_cast<uint32_t>(cmd) << VS_CAP_19_CMD_SHIFT) & VS_CAP_19_CMD_MASK;
    fPCIDevice->configWrite32(NHI_CFG_VS_CAP_19, out | VS_CAP_19_VALID);

    for (uint32_t i = 0; i < ICL_LC_MAILBOX_TIMEOUT_MS / 10U; i++) {
        uint32_t sts = fPCIDevice->configRead32(NHI_CFG_VS_CAP_18);
        if (sts & VS_CAP_18_DONE) {
            fPCIDevice->configWrite32(NHI_CFG_VS_CAP_19, 0); // clear VALID
            publishHexProp("Stage5_LC_Mailbox_18", sts, 32);
            LOG("LC Mailbox: cmd=0x%02x done (VS_CAP_18=0x%08x)", cmd, sts);
            return true;
        }
        IOSleep(10);
    }
    fPCIDevice->configWrite32(NHI_CFG_VS_CAP_19, 0);
    publishHexProp("Stage5_LC_Mailbox_18", fPCIDevice->configRead32(NHI_CFG_VS_CAP_18), 32);
    LOG("LC Mailbox: cmd=0x%02x timeout", cmd);
    return false;
}

// Linux icm.c:icm_complete() + icm_rescan_work(): re-send ICM_DRIVER_READY so
// firmware re-reports the current switch/XDomain topology. Firmware emits
// ICM_EVENT_XDOMAIN_CONNECTED only once when a link is established, so a cold
// boot with the cable already attached (or a resume) can silently miss that
// event; this one-shot rescan reconciles driver state with the firmware.
void OpenUSB4::icmRescan() {
    if (!fRingsStarted || !fBar0Base || fSleeping) {
        return;
    }
    uint32_t fwSts = readMMIO32(NHI_REG_FW_STS);
    if (!(fwSts & NHI_REG_FW_STS_ICM_EN) && !fIsDiscrete) {
        return; // SW CM platform, no ICM firmware handshake
    }
    // A second ICM_DRIVER_READY makes firmware re-emit XDOMAIN_CONNECTED.
    // Once we have either started the TBIP data rings OR already dispatched an
    // XDOMAIN_CONNECTED event (fXdUp), re-sending it would only re-trigger the
    // XDomain event and disturb the in-flight two-way TBIP_LOGIN handshake
    // (Linux icm_rescan_work() only reconciles stale devices, it never
    // re-emits an already-established XDomain). Only rescan when we have
    // neither an active data path nor a dispatched XDomain event, i.e. the
    // cold-boot notification was genuinely missed.
    if (fNetRingStarted || fXdUp) {
        setProperty("Stage2_ICM_Rescan", "skipped_link_up");
        return;
    }
    (void)drainRxRing();
    if (icmDriverReady()) {
        fIcmMode = true;
        setProperty("Stage2_ICM_Rescan", "driver_ready_ok");
        // Process DEVICE_CONNECTED / XDOMAIN_CONNECTED re-emitted by firmware.
        (void)drainRxRing();
    } else {
        setProperty("Stage2_ICM_Rescan", "driver_ready_timeout");
    }
}

// Targeted Stage 2 diagnostics: verify DMA/BusMaster, interrupt unmask/notify,
// ring producer/consumer and first RX descriptor after TX packets have been sent.
void OpenUSB4::publishStage2Diag(const char *tag) {
    if (fPhoenix) return;
    if (!fPCIDevice || !fBar0Base) {
        return;
    }
    char key[64];
    auto pub = [&](const char *suffix, uint64_t val, unsigned int bits) {
        snprintf(key, sizeof(key), "Stage2_%s_%s", tag, suffix);
        publishHexProp(key, val, bits);
    };

    pub("PCI_CMD", fPCIDevice->configRead16(kIOPCIConfigCommand), 16);
    pub("DMA_MISC", readMMIO32(NHI_REG_DMA_MISC), 32);
    pub("INT_MASK0", readMMIO32(NHI_REG_RING_INTERRUPT_BASE), 32);
    pub("INT_VEC0", readMMIO32(NHI_REG_INT_VEC_ALLOC_BASE), 32);
    pub("RING_NOTIFY0", readMMIO32(NHI_REG_RING_NOTIFY_BASE), 32);
    pub("RING_NOTIFY1", readMMIO32(NHI_REG_RING_NOTIFY_BASE + 4), 32);
    pub("TX_CP", readMMIO32(NHI_REG_TX_RING_BASE + 8), 32);
    pub("RX_CP", readMMIO32(NHI_REG_RX_RING_BASE + 8), 32);
    pub("INMAIL_CMD", readMMIO32(NHI_REG_INMAIL_CMD), 32);
    pub("OUTMAIL_CMD", readMMIO32(NHI_REG_OUTMAIL_CMD), 32);
    pub("FW_STS", readMMIO32(NHI_REG_FW_STS), 32);
    pub("IRQ_Count", static_cast<uint64_t>(fIrqCount), 32);
    pub("RX_Head", fRxCons, 16);
    pub("RX_Tail", fRxNext, 16);
    pub("TX_Head", fTxHead, 16);
    if (fRxRing) {
        pub("RX0_Desc_Meta", fRxRing[0].meta, 32);
    }
}

void OpenUSB4::stopControlRings() {
    const bool active=fRingsStarted || (fPhoenix && fControlHeld);
    if (fPhoenix && active) {
        fControlHeld=true;fRingsStarted=false;fXY42Idle=false;
        if (fInterruptSource) fInterruptSource->disable();
    }
    if (fPhoenix && active && (!fBar0Base || !fPCIDevice || fPCIDevice->isInactive())) {
        fControlHeld=true;fXY42Idle=false;return;
    }
    if (fBar0Base && active) {
        if (fPhoenix) phoenixMask();
        writeMMIO32(NHI_REG_TX_OPTIONS_BASE, 0);
        writeMMIO32(NHI_REG_RX_OPTIONS_BASE, 0);
        (void)readMMIO32(NHI_REG_TX_OPTIONS_BASE);
        IOSleep(10);
    }
    if (fPhoenix && active) {
        fControlHeld=true;
        if (!fBar0Base || !fPCIDevice || fPCIDevice->isInactive()) return;
        const auto tx=readMMIO32(NHI_REG_TX_OPTIONS_BASE);
        const auto rx=readMMIO32(NHI_REG_RX_OPTIONS_BASE);
        fXY42Idle=tx!=~0u && rx!=~0u && phoenix::ringsIdle(tx,rx);
        if (!fXY42Idle) {setProperty("AMDDMAState","control-held");return;}
        fControlHeld=false;
    }
    fRingsStarted = false;

    for(auto &cmd:fPhoenixMaps) {
        if(cmd) {cmd->clearMemoryDescriptor();OSSafeReleaseNULL(cmd);}
    }
    if (fTxRingDescMem) { fTxRingDescMem->complete(kIODirectionInOut); OSSafeReleaseNULL(fTxRingDescMem); }
    if (fRxRingDescMem) { fRxRingDescMem->complete(kIODirectionInOut); OSSafeReleaseNULL(fRxRingDescMem); }
    if (fTxBufMem)      { fTxBufMem->complete(kIODirectionInOut);      OSSafeReleaseNULL(fTxBufMem); }
    if (fRxBufMem)      { fRxBufMem->complete(kIODirectionInOut);      OSSafeReleaseNULL(fRxBufMem); }

    fTxRing = nullptr;
    fRxRing = nullptr;
    fTxBufVirt = nullptr;
    fRxBufVirt = nullptr;
}

bool OpenUSB4::ensureControlTxSlot() {
    if (ringBlocked() || !fTxRing) {
        return false;
    }
    for (int tries = 0; tries < 50; tries++) {
        while (fTxTail != fTxHead) {
            uint32_t meta = fTxRing[fTxTail].meta;
            if (nhiDescFlags(meta) & NHI_DESC_FLAG_COMPLETED) {
                fTxTail = (fTxTail + 1) % CTRL_TX_RING_SIZE;
            } else {
                break;
            }
        }
        if (((fTxHead + 1) % CTRL_TX_RING_SIZE) != fTxTail) {
            return true;
        }
        IOSleep(1);
    }
    return false;
}

bool OpenUSB4::txControlPacket(uint8_t pdf, const uint32_t *beWords, uint32_t wordCount) {
    if (ringBlocked()) return false;
    if (!fRingsStarted || !beWords || wordCount == 0 || (wordCount + 1) * 4 > CTRL_FRAME_SIZE) {
        return false;
    }
    if (!ensureControlTxSlot()) {
        LOG("txControlPacket: TX ring full (pdf=%u)", pdf);
        return false;
    }

    uint16_t slot = fTxHead;
    uint8_t *buf = fTxBufVirt + static_cast<size_t>(slot) * CTRL_FRAME_SIZE;
    uint32_t payloadBytes = wordCount * 4;

    memcpy(buf, beWords, payloadBytes);
    uint32_t crc = usb4Crc32c(buf, payloadBytes);
    uint32_t crcBe = OSSwapHostToBigInt32(crc);
    memcpy(buf + payloadBytes, &crcBe, 4);

    uint32_t totalBytes = payloadBytes + 4;
    uint8_t sofVal = fUseZeroSof ? 0 : pdf;

    if (slot == 0 && payloadBytes == 12) {
        char pktHex[64];
        snprintf(pktHex, sizeof(pktHex), "%02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x %02x%02x%02x%02x",
                 buf[0], buf[1], buf[2], buf[3], buf[4], buf[5], buf[6], buf[7],
                 buf[8], buf[9], buf[10], buf[11], buf[12], buf[13], buf[14], buf[15]);
        setProperty("Stage2_TxPkt0", pktHex);
    }

    fTxRing[slot].phys = fTxBufPhys + static_cast<uint64_t>(slot) * CTRL_FRAME_SIZE;
    fTxRing[slot].time = 0;
    // Omit NHI_DESC_FLAG_INTERRUPT on control TX0 to avoid spurious MSIs (TX
    // completion is reclaimed by polling COMPLETED in ensureControlTxSlot()).
    fTxRing[slot].meta = nhiMakeDescMeta(totalBytes, pdf, sofVal,
                                         NHI_DESC_FLAG_POSTED);
    memoryBarrier();

    fTxHead = (fTxHead + 1) % CTRL_TX_RING_SIZE;
    // 32-bit aligned MMIO write: upper 16 bits = TX producer index (matching Linux ring_iowrite_prod)
    writeMMIO32(NHI_REG_TX_RING_BASE + 8, static_cast<uint32_t>(fTxHead) << 16);
    return true;
}

// Linux icm_request() + tb_ctl_tx(): send TB_CFG_PKG_ICM_CMD (PDF=11) with CRC32C
// and collect TB_CFG_PKG_ICM_RESP (PDF=12) packets matching hdr.code.
bool OpenUSB4::icmRequest(const uint8_t *reqBytes, uint32_t reqLen,
                          uint8_t *respBuf, uint32_t respBufCap,
                          uint32_t *outRespLen, uint8_t expectedCode,
                          uint32_t timeoutMs, uint32_t maxAttempts) {
    if (!fRingsStarted || !fTxRing || !fRxRing || !reqBytes ||
        reqLen == 0 || (reqLen % 4) != 0 || (reqLen + 4) > CTRL_FRAME_SIZE) {
        return false;
    }
    if (respBuf && respBufCap == 0) {
        return false;
    }
    if (maxAttempts == 0) {
        maxAttempts = 1;
    }

    uint8_t lastPdf = 0;
    uint8_t lastCode = 0;
    uint32_t lastLen = 0;

    // Wire encode exactly like Linux tb_ctl_tx(): host-order struct bytes are
    // byte-swapped per 32-bit word (e.g. ICM_DRIVER_READY {0x03,0,0,0} becomes
    // 00 00 00 03 on the wire), then CRC32C is computed over the swapped bytes.
    uint8_t wireReq[CTRL_FRAME_SIZE];
    memcpy(wireReq, reqBytes, reqLen);
    usb4SwapDwords(wireReq, reqLen);
    uint32_t wireCrcBe = OSSwapHostToBigInt32(usb4Crc32c(wireReq, reqLen));

    {
        char wireHex[32];
        snprintf(wireHex, sizeof(wireHex), "%02x%02x%02x%02x%02x%02x%02x%02x",
                 wireReq[0], wireReq[1], wireReq[2], wireReq[3],
                 reqLen > 4 ? wireReq[4] : 0, reqLen > 5 ? wireReq[5] : 0,
                 reqLen > 6 ? wireReq[6] : 0, reqLen > 7 ? wireReq[7] : 0);
        setProperty("Stage2_ICM_TxWire", wireHex);
    }

    for (uint32_t attempt = 0; attempt < maxAttempts; attempt++) {
        if (!ensureControlTxSlot()) {
            LOG("ICM: TX ring full");
            break;
        }
        uint16_t slot = fTxHead;
        uint8_t *buf = fTxBufVirt + static_cast<size_t>(slot) * CTRL_FRAME_SIZE;
        memcpy(buf, wireReq, reqLen);
        memcpy(buf + reqLen, &wireCrcBe, 4);

        fTxRing[slot].phys = fTxBufPhys + static_cast<uint64_t>(slot) * CTRL_FRAME_SIZE;
        fTxRing[slot].time = 0;
        // Linux tb_ring_tx(): SOF = EOF = PDF, flags = POSTED | INTERRUPT
        fTxRing[slot].meta = nhiMakeDescMeta(reqLen + 4, kUSB4PkgIcmCmd, kUSB4PkgIcmCmd,
                                             NHI_DESC_FLAG_POSTED | NHI_DESC_FLAG_INTERRUPT);
        memoryBarrier();

        fTxHead = (fTxHead + 1) % CTRL_TX_RING_SIZE;
        writeMMIO32(NHI_REG_TX_RING_BASE + 8, static_cast<uint32_t>(fTxHead) << 16);
        LOG("ICM: CMD code=0x%02x len=%u attempt=%u/%u",
            reqBytes[0], reqLen, attempt + 1, maxAttempts);

        uint32_t gotPackets = 0;
        uint32_t totalPackets = 1;
        uint32_t elapsed = 0;
        for (; elapsed < timeoutMs; elapsed++) {
            memoryBarrier();
            uint32_t meta = fRxRing[fRxNext].meta;
            if (!(nhiDescFlags(meta) & NHI_DESC_FLAG_COMPLETED)) {
                IOSleep(1);
                continue;
            }
            uint16_t idx = fRxNext;
            fRxNext = (fRxNext + 1) % CTRL_RX_RING_SIZE;
            uint32_t len = nhiDescLength(meta);
            uint8_t pdf = nhiDescEOF(meta);
            const uint8_t *rxBuf = fRxBufVirt + static_cast<size_t>(idx) * CTRL_FRAME_SIZE;
            lastPdf = pdf;
            lastLen = len;

            // Linux tb_ctl_rx_callback(): subtract the 4-byte checksum, then
            // be32_to_cpu_array() the whole frame before parsing struct fields.
            // Note Linux deliberately does NOT verify the checksum for
            // TB_CFG_PKG_ICM_EVENT / TB_CFG_PKG_ICM_RESP (switch default), so do
            // not reject ICM frames on CRC mismatch.
            bool validShape = (len >= 8 && (len % 4) == 0 && len <= CTRL_FRAME_SIZE);
            bool crcOk = false;
            if (validShape) {
                uint32_t calcCrc = usb4Crc32c(rxBuf, len - 4);
                uint32_t pktCrc = 0;
                memcpy(&pktCrc, rxBuf + len - 4, 4);
                pktCrc = OSSwapBigToHostInt32(pktCrc);
                crcOk = (calcCrc == pktCrc);
            }
            uint8_t hostPkt[CTRL_FRAME_SIZE];
            uint32_t payloadLen = validShape ? (len - 4) : 0;
            if (validShape) {
                memcpy(hostPkt, rxBuf, payloadLen);
                usb4SwapDwords(hostPkt, payloadLen);
                lastCode = hostPkt[0];
            } else {
                lastCode = 0;
            }
            {
                char crcDiag[64];
                snprintf(crcDiag, sizeof(crcDiag), "pdf=%u len=%u crcMatch=%u code=0x%02x",
                         pdf, len, crcOk ? 1 : 0, lastCode);
                setProperty("Stage2_ICM_RxDiag", crcDiag);
            }

            if (validShape && pdf == kUSB4PkgIcmResp &&
                hostPkt[0] == expectedCode) {
                uint8_t packetId = hostPkt[2];
                uint8_t pktTotal = hostPkt[3] ? hostPkt[3] : 1;
                if (pktTotal > 16) {
                    pktTotal = 16;
                }
                if (gotPackets == 0) {
                    totalPackets = pktTotal;
                }
                if (respBuf && packetId < 16 && respBufCap >= 256 &&
                    (static_cast<uint32_t>(packetId) + 1) * respBufCap <= 16 * 256) {
                    // Multi-packet response buffer: indexed by packet_id (Linux icm_copy)
                    uint32_t copyLen = payloadLen < respBufCap ? payloadLen : respBufCap;
                    memcpy(respBuf + static_cast<size_t>(packetId) * respBufCap,
                           hostPkt, copyLen);
                } else if (respBuf && packetId == 0) {
                    uint32_t copyLen = payloadLen < respBufCap ? payloadLen : respBufCap;
                    memcpy(respBuf, hostPkt, copyLen);
                }
                if (outRespLen && packetId + 1 == totalPackets) {
                    *outRespLen = totalPackets;
                }
                gotPackets++;
                repostRxSlot(idx);
                if (gotPackets >= totalPackets) {
                    char val[64];
                    snprintf(val, sizeof(val), "ok code=0x%02x flags=0x%02x pkts=%u len=%u",
                             hostPkt[0], hostPkt[1], gotPackets, len);
                    setProperty("Stage2_ICM_LastResp", val);
                    LOG("ICM: RESP %s", val);
                    return true;
                }
                continue;
            }
            // Asynchronous ICM event or unrelated packet: record it here but do
            // not dispatch while icmRequest() owns the control ring (the event
            // handler may issue its own ICM_CMD request and re-enter us).
            if (validShape && pdf == kUSB4PkgIcmEvent) {
                char evt[64];
                snprintf(evt, sizeof(evt), "code=0x%02x words=%u", hostPkt[0], payloadLen / 4);
                setProperty("Stage2_LastICMEvent", evt);
                LOG("ICM: deferred event %s", evt);
                enqueueIcmEvent(hostPkt, payloadLen);
            } else if (validShape && crcOk &&
                       (pdf == kUSB4PkgEvent || pdf == kUSB4PkgError)) {
                // Standard USB4 hot-plug/error packets can arrive while an ICM
                // command owns the control RX ring; acknowledge and mark dirty.
                const uint32_t *beWords = reinterpret_cast<const uint32_t *>(rxBuf);
                handleAsyncPacket(pdf, beWords, payloadLen / 4);
            } else {
                LOG("ICM: async rx pdf=%u len=%u crc=%u code=0x%02x",
                    pdf, len, crcOk ? 1 : 0, lastCode);
            }
            repostRxSlot(idx);
        }
        char attemptStr[32];
        snprintf(attemptStr, sizeof(attemptStr), "attempt %u/%u", attempt + 1, maxAttempts);
        setProperty("Stage2_ICM_Attempts", attemptStr);
    }

    publishHexProp("Stage2_ICM_TX_CP", readMMIO32(NHI_REG_TX_RING_BASE + 8), 32);
    publishHexProp("Stage2_ICM_RX_CP", readMMIO32(NHI_REG_RX_RING_BASE + 8), 32);
    char diag[96];
    snprintf(diag, sizeof(diag), "timeout last_rx pdf=%u len=%u code=0x%02x",
             lastPdf, lastLen, lastCode);
    setProperty("Stage2_ICM_LastResp", diag);
    LOG("ICM: request code=0x%02x timeout (%s)", expectedCode, diag);
    return false;
}

// Linux icm_ar_get_mode() / icm_tgl_is_supported(): wait until REG_FW_STS
// reports NVM_AUTH_DONE (up to maxWaitMs, polling every pollIntervalMs).
bool OpenUSB4::waitIcmNvmAuth(uint32_t maxWaitMs, uint32_t pollIntervalMs, uint32_t *outFwSts) {
    if (!fBar0Base) {
        if (outFwSts) *outFwSts = 0xffffffffU;
        return false;
    }
    if (pollIntervalMs == 0) {
        pollIntervalMs = 1;
    }
    uint32_t fwSts = readMMIO32(NHI_REG_FW_STS);
    uint32_t steps = maxWaitMs / pollIntervalMs;
    for (uint32_t i = 0; i < steps && !(fwSts & NHI_REG_FW_STS_NVM_AUTH); i++) {
        IOSleep(pollIntervalMs);
        fwSts = readMMIO32(NHI_REG_FW_STS);
    }
    if (outFwSts) {
        *outFwSts = fwSts;
    }
    publishHexProp("Stage2_ICM_FW_STS", fwSts, 32);
    setProperty("Stage2_ICM_NVM_Auth",
                (fwSts & NHI_REG_FW_STS_NVM_AUTH) ? "done" : "pending");
    return (fwSts & NHI_REG_FW_STS_NVM_AUTH) != 0;
}

// Linux icm_ar_driver_ready() (Alpine Ridge) / icm_tr_driver_ready() (Maple Ridge) /
// icm_icl_driver_ready() (ICL/TGL): all send struct icm_pkg_driver_ready (4 bytes).
// Maple Ridge uses shorter per-attempt timeout with more retries (matching icm_tr_driver_ready).
bool OpenUSB4::icmDriverReady() {
    uint8_t req[4] = { USB4_ICM_DRIVER_READY, 0, 0, 0 };
    uint8_t resp[16] = {0};
    uint32_t respLen = 0;

    bool isMapleRidge = (fIsDiscrete && fIcmOps == kUSB4IcmOpsIcl);
    uint32_t timeoutMs   = isMapleRidge ? 500U : 6500U;
    uint32_t maxAttempts = isMapleRidge ? 10U  : 3U;

    if (!icmRequest(req, sizeof(req), resp, sizeof(resp), &respLen,
                    USB4_ICM_DRIVER_READY, timeoutMs, maxAttempts)) {
        setProperty("Stage2_ICM_DriverReady", "timeout");
        publishStage2Diag("ICM_Fail");
        return false;
    }
    if (resp[1] & USB4_ICM_FLAGS_ERROR) {
        setProperty("Stage2_ICM_DriverReady", "fw_error");
        return false;
    }

    // struct icm_ar_pkg_driver_ready_response: hdr[4], romver[1], ramver[1], info[2]
    // struct icm_tr_pkg_driver_ready_response: hdr[4], reserved1[2], info[2],
    //     nvm_version[4], device_id[2], reserved2[2]
    uint16_t info = static_cast<uint16_t>(static_cast<uint16_t>(resp[6]) |
                                          (static_cast<uint16_t>(resp[7]) << 8));
    char val[128];
    if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
        fIcmSecurityLevel = static_cast<uint16_t>(info & USB4_ICM_AR_INFO_SLEVEL_MASK);
        fIcmProtoVersion  = 0;
        snprintf(val, sizeof(val),
                 "ok ar flags=0x%02x slevel=%u rom=0x%02x ram=0x%02x bootacl=%u",
                 resp[1], fIcmSecurityLevel, resp[4], resp[5],
                 (info & USB4_ICM_AR_INFO_BOOT_ACL_SUPPORTED) ? 1 : 0);
    } else {
        uint16_t devId = static_cast<uint16_t>(static_cast<uint16_t>(resp[12]) |
                                               (static_cast<uint16_t>(resp[13]) << 8));
        uint16_t bootAcl = static_cast<uint16_t>((info & USB4_ICM_TR_INFO_BOOT_ACL_MASK)
                                                 >> USB4_ICM_TR_INFO_BOOT_ACL_SHIFT);
        bool rtd3 = (resp[1] & USB4_ICM_TR_FLAGS_RTD3) != 0;
        fIcmSecurityLevel = static_cast<uint16_t>(info & USB4_ICM_TR_INFO_SLEVEL_MASK);
        fIcmProtoVersion  = static_cast<uint8_t>((info & USB4_ICM_TR_INFO_PROTO_VERSION_MASK)
                                               >> USB4_ICM_TR_INFO_PROTO_VERSION_SHIFT);
        snprintf(val, sizeof(val),
                 "ok flags=0x%02x slevel=%u proto=%u rtd3=%u acl=%u nvm=0x%02x%02x%02x%02x did=0x%04x",
                 resp[1], fIcmSecurityLevel, fIcmProtoVersion, rtd3 ? 1 : 0, bootAcl,
                 resp[8], resp[9], resp[10], resp[11], devId);
    }
    setProperty("Stage2_ICM_DriverReady", val);
    LOG("ICM: driver ready accepted (%s)", val);
    return true;
}

// Queue an ICM event (host-order bytes, same layout as icmRequest()'s hostPkt)
// for dispatch once the host router / control ring ownership is established.
void OpenUSB4::enqueueIcmEvent(const uint8_t *hostPkt, uint32_t payloadLen) {
    if (!hostPkt || payloadLen == 0 || payloadLen > sizeof(fDeferredIcmQueue[0])) {
        return;
    }
    uint8_t next = static_cast<uint8_t>((fDeferredIcmHead + 1) % kDeferredIcmQueueSize);
    if (next != fDeferredIcmTail) {
        memcpy(fDeferredIcmQueue[fDeferredIcmHead], hostPkt, payloadLen);
        fDeferredIcmQueueLen[fDeferredIcmHead] = payloadLen;
        fDeferredIcmHead = next;
    } else {
        LOG("ICM: deferred event queue full, dropping code=0x%02x", hostPkt[0]);
    }
}

// Linux drivers/thunderbolt/icm.c:icm_reset_phy_port() (lines 1889-1955),
// called by icm_firmware_init() before __icm_driver_ready(). Linux reaches
// PHY_PORT_CS1 through the upstream PCIe port's PCIe2CIO mailbox; on Tiger
// Lake icm->upstream_port is NULL so Linux skips it, but the underlying
// TB_CFG_PORT registers (null port pairs 1/2 and 3/4) are identical and can
// be accessed over our live control ring with cfgRead()/cfgWrite().
//
// On a cold boot with the cable already attached, BIOS/ICM firmware has
// already trained the link and created its XDomain before our RX ring has
// descriptors posted, so it has no fresh XDOMAIN_CONNECTED event to report.
// Toggling PHY_PORT_CS1_LINK_DISABLE forces the same physical link retrain as
// a manual cable replug, so the firmware re-emits DEVICE_CONNECTED and
// XDOMAIN_CONNECTED once we are ready to receive them.
bool OpenUSB4::icmResetPhyPort(uint8_t phyPort) {
    uint8_t port0 = phyPort ? 3 : 1;
    uint8_t port1 = phyPort ? 4 : 2;
    uint32_t val0 = 0, val1 = 0;
    char key[48], diag[128];
    snprintf(key, sizeof(key), "Stage2_ICM_PhyPort%uReset", phyPort);

    // Read link status of both null ports belonging to a single physical port.
    if (!cfgRead(0, kUSB4SpacePort, port0, PHY_PORT_CS1, 1, &val0, 120) ||
        !cfgRead(0, kUSB4SpacePort, port1, PHY_PORT_CS1, 1, &val1, 120)) {
        snprintf(diag, sizeof(diag), "read_fail p%u/p%u", port0, port1);
        setProperty(key, diag);
        return false;
    }
    uint32_t state0 = (val0 & PHY_PORT_CS1_LINK_STATE_MASK) >> PHY_PORT_CS1_LINK_STATE_SHIFT;
    uint32_t state1 = (val1 & PHY_PORT_CS1_LINK_STATE_MASK) >> PHY_PORT_CS1_LINK_STATE_SHIFT;
    snprintf(diag, sizeof(diag), "p%u=%u p%u=%u cs1=0x%08x/0x%08x",
             port0, state0, port1, state1, val0, val1);
    setProperty(key, diag);
    LOG("ICM: phyPort%u pre-reset %s", phyPort, diag);

    // Only both-UP links need a retrain (cable attached before driver loaded).
    if (state0 != TB_PORT_UP || state1 != TB_PORT_UP) {
        return true;
    }

    val0 |= PHY_PORT_CS1_LINK_DISABLE;
    if (!cfgWrite(0, kUSB4SpacePort, port0, PHY_PORT_CS1, 1, &val0, 120)) {
        setProperty(key, "disable_p0_fail");
        return false;
    }
    val1 |= PHY_PORT_CS1_LINK_DISABLE;
    if (!cfgWrite(0, kUSB4SpacePort, port1, PHY_PORT_CS1, 1, &val1, 120)) {
        setProperty(key, "disable_p1_fail");
        return false;
    }

    // Linux usleep_range(10, 100): let the physical link go down first.
    IOSleep(1);

    // Linux re-reads both registers before clearing LINK_DISABLE.
    if (!cfgRead(0, kUSB4SpacePort, port0, PHY_PORT_CS1, 1, &val0, 120) ||
        !cfgRead(0, kUSB4SpacePort, port1, PHY_PORT_CS1, 1, &val1, 120)) {
        setProperty(key, "reread_fail");
        return false;
    }
    val0 &= ~PHY_PORT_CS1_LINK_DISABLE;
    if (!cfgWrite(0, kUSB4SpacePort, port0, PHY_PORT_CS1, 1, &val0, 120)) {
        setProperty(key, "enable_p0_fail");
        return false;
    }
    val1 &= ~PHY_PORT_CS1_LINK_DISABLE;
    if (!cfgWrite(0, kUSB4SpacePort, port1, PHY_PORT_CS1, 1, &val1, 120)) {
        setProperty(key, "enable_p1_fail");
        return false;
    }
    // A link that was already UP when the driver loaded means BIOS/ICM firmware
    // pre-built the XDomain before we were ready to receive its notifications.
    // Flag this so xdomainOnConnect() can send a single TBIP_LOGOUT to reset
    // the peer's login state (Linux tbnet_shutdown() equivalent).
    fColdBootPretrainedLink = true;
    setProperty("Stage2_ICM_ColdBootPretrained", "yes");
    setProperty(key, "retrained");
    LOG("ICM: phyPort%u link retrained", phyPort);
    return true;
}

// Linux icm_firmware_init(): reset port0 (1,2) then port1 (3,4); failures are
// only warnings there, and we likewise continue with the handshake.
void OpenUSB4::icmResetConnectedPhyPorts() {
    (void)icmResetPhyPort(0);
    (void)icmResetPhyPort(1);
}

// Linux __icm_driver_ready(): after ICM_DRIVER_READY succeeds, poll the root
// switch config space until the firmware opens it to TB_CFG_PKG_READ.
bool OpenUSB4::icmInit() {
    if (!fRingsStarted || !fBar0Base) {
        return false;
    }
    // Linux icm_tgl_is_supported() / icm_ar_get_mode() / icm_firmware_start():
    // wait for REG_FW_STS_NVM_AUTH_DONE before expecting ICM_DRIVER_READY to work.
    bool ar = (fIcmOps == kUSB4IcmOpsAlpineRidge);
    uint32_t fwSts = 0;
    (void)waitIcmNvmAuth(fIsDiscrete ? 3000U : 100U, fIsDiscrete ? 50U : 1U, &fwSts);
    if (!(fwSts & NHI_REG_FW_STS_ICM_EN)) {
        if (!fIsDiscrete || ar) {
            setProperty("Stage2_ICM_Mode", "sw_cm");
            return false;
        }
        // Linux icm_tgl_is_supported() only requires NVM_AUTH_DONE on Maple Ridge;
        // still attempt ICM_DRIVER_READY even if ICM_EN is clear.
        setProperty("Stage2_ICM_EN_Clear", "attempting_handshake");
        LOG("ICM: discrete controller FW_STS=0x%08x has ICM_EN clear; attempting DRIVER_READY", fwSts);
    }
    fIcmMode = false;
    setProperty("Stage2_ICM_Mode", ar ? "firmware_icm_alpine_ridge" : "firmware_icm");
    // Linux tb_domain_add() holds tb->lock from tb_ctl_start() through
    // icm_start() (root switch + ports enumerated); ICM event work is queued
    // but not dispatched until that lock is released. Mirror that ordering so
    // a boot-time XDOMAIN_CONNECTED cannot be handled before the host router
    // exists in our driver state.
    fIcmEventsBlocked = true;

    // Alpine Ridge only (Linux icm_firmware_init() -> icm_ar_get_mode()):
    // send NHI_MAILBOX_ALLOW_ALL_DEVS after NVM_AUTH_DONE (both on cold boot
    // and on S3 wake) so firmware authorizes all devices without userspace CM.
    if (ar) {
        uint32_t opMode = (readMMIO32(NHI_REG_OUTMAIL_CMD) >> 8) & 0xfU;
        setProperty("Stage2_OPMODE", (uint64_t)opMode, 32);
        if (opMode == NHI_FW_CM_MODE) {
            bool mbOk = nhiMailboxCmd(NHI_MAILBOX_ALLOW_ALL_DEVS, 0);
            uint32_t inmail = readMMIO32(NHI_REG_INMAIL_CMD);
            setProperty("Stage2_Mailbox_AllowAll",
                        mbOk ? "ok" : ((inmail & NHI_REG_INMAIL_ERROR) ? "fw_err" : "timeout"));
        } else {
            setProperty("Stage2_Mailbox_AllowAll", "safe_mode");
        }
    }

    // Three-way physical port reset handling (Linux icm_firmware_init()):
    // - Integrated Tiger Lake ICM (!fIsDiscrete): reset already-UP links once
    //   before ICM_DRIVER_READY so cold-boot pre-trained links re-emit XDOMAIN_CONNECTED.
    // - Discrete Maple Ridge (fIsDiscrete && !ar): NEVER reset phy ports so we
    //   do not bounce cold-booted external NVMe enclosures.
    // - Discrete Alpine Ridge (ar): defer reset until after ICM_DRIVER_READY
    //   confirms the root switch config space is readable (runs on both cold
    //   boot and S3 wake so an already-UP cable retrains and reconnects bridge0).
    if (!fIsDiscrete && !fIcmPhyPortResetDone) {
        fIcmPhyPortResetDone = true;
        icmResetConnectedPhyPorts();
    } else if (ar && !fIcmPhyPortResetDone) {
        fIcmPhyPortResetDone = true;
        setProperty("Stage2_ICM_PhyPortReset", "deferred_ar");
    }
    if (!icmDriverReady()) {
        // Even if this attempt failed, let the one-shot rescan retry once the
        // firmware finishes coming up.
        fIcmRescanPending = true;
        return false;
    }
    fIcmMode = true;
    // Dispatch of queued ICM events is deferred until enumerateHostRouterICM()
    // has completed (the Linux tb->lock release point).

    fUseZeroSof = false; // Linux tb_ctl_tx() uses SOF = PDF
    uint32_t tmp = 0;
    for (int i = 0; i < 50; i++) {
        if (cfgRead(0, kUSB4SpaceSwitch, 0, 0, 1, &tmp, 100)) {
            setProperty("Stage2_ICM_RootSwitch", "readable");
            LOG("ICM: root switch config space accessible (sw0=0x%08x)", tmp);
            // Linux icm_firmware_init() -> icm_reset_phy_port() on Alpine
            // Ridge: on both cold boot and S3 wake with a cable attached,
            // firmware has already trained the link and holds pre-existing
            // XDomain state before our RX ring is live. Toggle
            // PHY_PORT_CS1_LINK_DISABLE whenever a physical port is already UP
            // to force a clean DEVICE_CONNECTED -> XDOMAIN_CONNECTED cycle,
            // drop stale queued events, and re-handshake. No-cable boot/wake
            // (ports not UP), Maple Ridge, and Tiger Lake are untouched.
            if (ar) {
                fColdBootPretrainedLink = false;
                icmResetConnectedPhyPorts();
                if (fColdBootPretrainedLink) {
                    fDeferredIcmTail = fDeferredIcmHead;
                    bzero(fDeferredIcmQueueLen, sizeof(fDeferredIcmQueueLen));
                    (void)drainRxRing();
                    bool reReady = icmDriverReady();
                    setProperty("Stage2_ICM_AR_RetrainReady",
                                reReady ? "ok" : "timeout");
                } else {
                    setProperty("Stage2_AR_Reset", "no_pretrained_link");
                }
            }
            // Linux icm_rescan_work(): one-shot re-handshake on the first boot
            // settle tick so a boot-time XDOMAIN event emitted before our RX
            // ring was live is re-reported by the firmware.
            fIcmRescanPending = true;
            return true;
        }
        IOSleep(50);
    }
    setProperty("Stage2_ICM_RootSwitch", "timeout");
    fIcmRescanPending = true;
    return false;
}

// Process all ICM events that arrived while icmRequest() owned the control
// ring, in FIFO order. Advance the tail before dispatch because icmHandleEvent()
// may issue its own icmRequest() and enqueue further events.
void OpenUSB4::dispatchDeferredIcmEvent() {
    bool dispatched = false;
    while (fDeferredIcmTail != fDeferredIcmHead) {
        uint8_t idx = fDeferredIcmTail;
        uint32_t len = fDeferredIcmQueueLen[idx];
        fDeferredIcmTail = static_cast<uint8_t>((fDeferredIcmTail + 1) % kDeferredIcmQueueSize);
        fDeferredIcmQueueLen[idx] = 0;
        if (len < 8 || (len % 4) != 0) {
            continue;
        }
        uint32_t words[CTRL_FRAME_SIZE / 4];
        uint32_t n = len / 4;
        if (n > CTRL_FRAME_SIZE / 4) {
            n = CTRL_FRAME_SIZE / 4;
        }
        memcpy(words, fDeferredIcmQueue[idx], n * 4);
        icmHandleEvent(words, n);
        dispatched = true;
    }
    if (dispatched) {
        fLinkDiagDirty = true;
        if (fHotPlugTimer) {
            fHotPlugTimer->setTimeoutMS(80);
        }
    }
}

// Linux icm_fr_approve_switch() / icm_tr_approve_switch(): ICM_APPROVE_DEVICE (code=0x04).
// Alpine Ridge uses struct icm_fr_pkg_approve_device (24 bytes: uuid + connection_key/id);
// Tiger Lake+ uses struct icm_tr_pkg_approve_device (32 bytes: uuid + route_hi/lo + id).
// Fields are host-order here; icmRequest() performs the wire dword swap like Linux tb_ctl_tx().
bool OpenUSB4::icmApproveDevice(const uint8_t *hostUuid, uint32_t routeHi,
                                uint32_t routeLo, uint8_t connectionId,
                                uint8_t connectionKey) {
    uint8_t req[32] = {0};
    uint32_t reqLen = 32;
    req[0] = USB4_ICM_APPROVE_DEVICE;
    if (hostUuid) {
        memcpy(req + 4, hostUuid, 16);
    }
    if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
        req[20] = connectionKey;
        req[21] = connectionId;
        reqLen = 24;
    } else {
        memcpy(req + 20, &routeHi, 4);
        memcpy(req + 24, &routeLo, 4);
        req[28] = connectionId;
    }

    uint8_t resp[32] = {0};
    uint32_t respLen = 0;
    if (!icmRequest(req, reqLen, resp, sizeof(resp), &respLen,
                    USB4_ICM_APPROVE_DEVICE, 10000)) {
        return false;
    }
    if (resp[1] & USB4_ICM_FLAGS_ERROR) {
        LOG("ICM: approve device rejected (flags=0x%02x)", resp[1]);
        return false;
    }
    setProperty("Stage2_ICM_ApproveDevice", "ok");
    return true;
}

struct IcmEpNameInfo {
    char     vendorName[64];
    char     modelName[64];
    uint16_t vssVendor;
    uint16_t vssModel;
    bool     hasVss;
};

// Parse DROM generic TLV entries carried in icm_tr_event_device_connected.ep_name[]
// (host byte order after be32_to_cpu_array / usb4SwapDwords):
//   entry = { u8 len, u8 type, u8 data[len - 2] }
//   type 0x01 = Vendor Name ASCII, 0x02 = Model Name ASCII, 0x10 = Intel VSS
static void parseIcmEpName(const uint8_t *epName, size_t epNameLen, IcmEpNameInfo *out) {
    if (!out) {
        return;
    }
    bzero(out, sizeof(*out));
    if (!epName || epNameLen < 2) {
        return;
    }
    auto copySanitized = [](char *dst, size_t dstCap, const uint8_t *src, size_t srcLen) {
        if (!dst || dstCap == 0 || !src || srcLen == 0) {
            return;
        }
        while (srcLen > 0 && (src[srcLen - 1] == 0 || src[srcLen - 1] == ' ')) {
            srcLen--;
        }
        if (srcLen == 0) {
            return;
        }
        size_t n = (srcLen < dstCap - 1) ? srcLen : (dstCap - 1);
        for (size_t i = 0; i < n; i++) {
            if (src[i] < 0x20 || src[i] > 0x7e) {
                return;
            }
        }
        memcpy(dst, src, n);
        dst[n] = '\0';
    };

    size_t pos = 0;
    while (pos + 2 <= epNameLen) {
        uint8_t entryLen  = epName[pos];
        uint8_t entryType = epName[pos + 1];
        if (entryLen < 2 || pos + entryLen > epNameLen) {
            break;
        }
        const uint8_t *data = epName + pos + 2;
        size_t dataLen = static_cast<size_t>(entryLen - 2);
        if (entryType == USB4_EP_NAME_VENDOR && out->vendorName[0] == '\0') {
            copySanitized(out->vendorName, sizeof(out->vendorName), data, dataLen);
        } else if (entryType == USB4_EP_NAME_MODEL && out->modelName[0] == '\0') {
            copySanitized(out->modelName, sizeof(out->modelName), data, dataLen);
        } else if (entryType == USB4_EP_NAME_INTEL_VSS && dataLen >= 4) {
            out->vssVendor = static_cast<uint16_t>(data[0] | (static_cast<uint16_t>(data[1]) << 8));
            out->vssModel  = static_cast<uint16_t>(data[2] | (static_cast<uint16_t>(data[3]) << 8));
            out->hasVss = true;
        }
        pos += entryLen;
    }
}

// Linux icm_handle_notification(): dispatch ICM_EVENT packets (PDF=10).
// hostWords are already host-order (dword-swapped from the wire), matching
// pkg->buffer after Linux be32_to_cpu_array().
void OpenUSB4::icmHandleEvent(const uint32_t *hostWords, uint32_t wordCount) {
    if (!hostWords || wordCount < 2) {
        return;
    }
    uint8_t code = static_cast<uint8_t>(hostWords[0] & 0xffU);
    uint8_t flags = static_cast<uint8_t>((hostWords[0] >> 8) & 0xffU);
    uint8_t packetId = static_cast<uint8_t>((hostWords[0] >> 16) & 0xffU);
    char info[96];
    snprintf(info, sizeof(info), "code=0x%02x flags=0x%02x pkt=%u words=%u",
             code, flags, packetId, wordCount);
    setProperty("Stage2_LastICMEvent", info);
    LOG("ICM EVENT: %s", info);

    bool ar = (fIcmOps == kUSB4IcmOpsAlpineRidge);
    if (code == USB4_ICM_EVENT_DEVICE_CONNECTED && wordCount >= (ar ? 6U : 8U)) {
        // Linux __icm_tr_device_connected(): ignore QoS continuation packets (packet_id != 0).
        if (packetId != 0) {
            return;
        }
        // struct icm_fr_event_device_connected (host byte order, Alpine Ridge):
        //   hdr[4], ep_uuid[16], connection_key[1], connection_id[1], link_info[2], ep_name[220]
        // struct icm_tr_event_device_connected (Tiger Lake+ / Maple Ridge):
        //   hdr[4], ep_uuid[16], route_hi[4], route_lo[4], connection_id[1],
        //   reserved[1], link_info[2], ep_name[220]
        const uint32_t *w = hostWords;
        const uint8_t *uuid = reinterpret_cast<const uint8_t *>(&w[1]);
        uint32_t routeHi = 0, routeLo = 0;
        uint64_t route = 0;
        uint8_t connectionId = 0, connectionKey = 0;
        uint16_t linkInfo = 0;
        uint32_t epNameWordOff = 8U;
        if (ar) {
            connectionKey = static_cast<uint8_t>(w[5] & 0xffU);
            connectionId  = static_cast<uint8_t>((w[5] >> 8) & 0xffU);
            linkInfo      = static_cast<uint16_t>((w[5] >> 16) & 0xffffU);
            epNameWordOff = 6U;
            // FR/AR encodes direct-attached link & depth inside link_info:
            // link = link_info[2:0] (lane 0 port 1 or 3), depth = link_info[7:4].
            uint8_t arLink  = static_cast<uint8_t>(linkInfo & 0x7U);
            uint8_t arDepth = static_cast<uint8_t>((linkInfo >> 4) & 0xfU);
            if (arDepth == 1U && arLink != 0) {
                route = arLink;
            }
        } else {
            routeHi = w[5];
            routeLo = w[6];
            route = (static_cast<uint64_t>(routeHi) << 32) | routeLo;
            connectionId = static_cast<uint8_t>(w[7] & 0xffU);
            linkInfo     = static_cast<uint16_t>((w[7] >> 16) & 0xffffU);
        }
        bool dualLane = (flags & USB4_ICM_FLAGS_DUAL_LANE) != 0;
        bool gen3     = (flags & USB4_ICM_FLAGS_SPEED_GEN3) != 0;

        IcmEpNameInfo epInfo;
        size_t epNameBytes = (wordCount > epNameWordOff)
                           ? static_cast<size_t>((wordCount - epNameWordOff) * 4) : 0;
        if (epNameBytes > 220) {
            epNameBytes = 220;
        }
        parseIcmEpName(reinterpret_cast<const uint8_t *>(&w[epNameWordOff]), epNameBytes, &epInfo);

        char ev[224];
        snprintf(ev, sizeof(ev),
                 "connect route=0x%08x%08x conn=%u key=%u link=0x%04x approved=%u dual=%u gen3=%u v=\"%s\" m=\"%s\"",
                 routeHi, routeLo, connectionId, connectionKey, linkInfo,
                 (linkInfo & USB4_ICM_LINK_INFO_APPROVED) ? 1 : 0,
                 dualLane ? 1 : 0, gen3 ? 1 : 0,
                 epInfo.vendorName, epInfo.modelName);
        setProperty("Stage2_ICM_LastConnect", ev);
        LOG("ICM: %s", ev);

        if (linkInfo & USB4_ICM_LINK_INFO_REJECTED) {
            LOG("ICM: device at route=0x%llx rejected by firmware", (unsigned long long)route);
            return;
        }

        if (!(linkInfo & USB4_ICM_LINK_INFO_APPROVED)) {
            (void)icmApproveDevice(uuid, routeHi, routeLo, connectionId, connectionKey);
        }

        // Read-only System Information reporting for Depth 1 direct-attached devices.
        // Never write downstream registers; immediately publish from event payload and
        // schedule a deferred read-only cfgRead enrichment on non-AR controllers.
        if (route != 0 && (route >> 8) == 0) {
            USB4PortSlot *slot = findSlotByLanePort(static_cast<uint8_t>(route & 0x3fULL));
            if (slot) {
                bool isNewDev = (!slot->icmDsConnected || slot->icmDsRoute != route);
                if (isNewDev) {
                    slot->icmDsHasEventIds = false;
                    slot->icmDsVid = 0;
                    slot->icmDsDid = 0;
                    slot->icmDsRev = 0;
                    slot->icmDsVer = (!ar && usb4VersionIsUsb4(fHostVer)) ? 0x20U : 0x03U;
                    slot->icmDsUpPort = 1;
                    slot->icmDsUid = 0;
                    slot->icmDsVendorName[0] = '\0';
                    slot->icmDsModelName[0] = '\0';
                }
                slot->icmDsConnected = true;
                slot->icmDsRoute = route;
                slot->icmDsCurSpeed = (!ar && gen3) ? 0x04U : 0x08U; // 0x04 = 20 Gb/s/lane, 0x08 = 10 Gb/s/lane
                slot->icmDsCurWidth = dualLane ? 0x02U : 0x01U;      // 0x02 = x2 dual-lane, 0x01 = x1
                if (epInfo.hasVss) {
                    slot->icmDsHasEventIds = true;
                    slot->icmDsVid = epInfo.vssVendor;
                    slot->icmDsDid = epInfo.vssModel;
                }
                if (epInfo.vendorName[0] != '\0') {
                    snprintf(slot->icmDsVendorName, sizeof(slot->icmDsVendorName), "%s", epInfo.vendorName);
                }
                if (epInfo.modelName[0] != '\0') {
                    snprintf(slot->icmDsModelName, sizeof(slot->icmDsModelName), "%s", epInfo.modelName);
                }
                if (slot->icmDsUid == 0) {
                    // ICM forms ep_uuid[0..1] from router 64-bit UID (low 8 bytes).
                    uint64_t evUid = (static_cast<uint64_t>(w[2]) << 32) | w[1];
                    if (evUid != 0 && evUid != 0xffffffffffffffffULL) {
                        slot->icmDsUid = evUid;
                    } else {
                        slot->icmDsUid = (static_cast<uint64_t>(slot->icmDsVid) << 48)
                                       | (static_cast<uint64_t>(slot->icmDsDid) << 32)
                                       | 0x00010000ULL
                                       | (route & 0xffffULL);
                    }
                }
                publishIcmDownstreamTbNode(slot);
                if (!ar) {
                    slot->icmDsProbePending = true;
                    if (fHotPlugTimer) {
                        fHotPlugTimer->setTimeoutMS(120);
                    }
                }
            }
        }
        // ICM firmware owns link/tunnel setup; SW CM probe path is not used here.
    } else if (code == USB4_ICM_EVENT_DEVICE_DISCONNECTED && wordCount >= (ar ? 2U : 3U)) {
        uint64_t route = 0;
        char ev[96];
        if (ar) {
            // struct icm_fr_event_device_disconnected: hdr[4], reserved[2], link_info[2]
            uint16_t linkInfo = static_cast<uint16_t>((hostWords[1] >> 16) & 0xffffU);
            uint8_t arLink  = static_cast<uint8_t>(linkInfo & 0x7U);
            uint8_t arDepth = static_cast<uint8_t>((linkInfo >> 4) & 0xfU);
            if (arDepth == 1U && arLink != 0) {
                route = arLink;
            }
            snprintf(ev, sizeof(ev), "disconnect ar link=0x%04x", linkInfo);
            // PCI reconfiguration during hotplug may re-add IOPCIEjectable;
            // clear it again before the next unplug triggers a tunnel eject.
            (void)clearArPciEjectableChain(fPCIDevice);
        } else {
            uint32_t routeHi = hostWords[1];
            uint32_t routeLo = hostWords[2];
            route = (static_cast<uint64_t>(routeHi) << 32) | routeLo;
            snprintf(ev, sizeof(ev), "disconnect route=0x%08x%08x", routeHi, routeLo);
        }
        setProperty("Stage2_ICM_LastDisconnect", ev);
        LOG("ICM: %s", ev);

        if (route != 0 && (route >> 8) == 0) {
            USB4PortSlot *slot = findSlotByLanePort(static_cast<uint8_t>(route & 0x3fULL));
            if (slot && (!slot->icmDsConnected || slot->icmDsRoute == route)) {
                slot->icmDsConnected = false;
                slot->icmDsProbePending = false;
                slot->icmDsHasEventIds = false;
                slot->icmDsRoute = 0;
                slot->icmDsUid = 0;
                slot->icmDsVid = 0;
                slot->icmDsDid = 0;
                slot->icmDsVendorName[0] = '\0';
                slot->icmDsModelName[0] = '\0';
                removeDownstreamTbNode(slot);
            }
        }
    } else if (code == USB4_ICM_EVENT_RTD3_VETO && wordCount >= 2) {
        char ev[64];
        snprintf(ev, sizeof(ev), "rtd3_veto reason=0x%08x", hostWords[1]);
        LOG("ICM: %s", ev);
    } else if (code == USB4_ICM_EVENT_XDOMAIN_CONNECTED && wordCount >= 14) {
        // struct icm_tr_event_xdomain_connected (host byte order):
        // hdr[4], reserved[2], link_info[2], remote_uuid[16], local_uuid[16],
        // local_route_hi[4], local_route_lo[4], remote_route_hi[4], remote_route_lo[4]
        uint16_t linkInfo = static_cast<uint16_t>((hostWords[1] >> 16) & 0xffffU);
        const uint8_t *remoteUuid = reinterpret_cast<const uint8_t *>(&hostWords[2]);
        const uint8_t *localUuid  = reinterpret_cast<const uint8_t *>(&hostWords[6]);
        uint32_t localRouteHi  = hostWords[10];
        uint32_t localRouteLo  = hostWords[11];
        uint32_t remoteRouteHi = hostWords[12];
        uint32_t remoteRouteLo = hostWords[13];
        char ev[192];
        snprintf(ev, sizeof(ev),
                 "xdomain_connect link=0x%04x localRoute=0x%08x%08x remoteRoute=0x%08x%08x "
                 "remoteUuid=%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 linkInfo, localRouteHi, localRouteLo, remoteRouteHi, remoteRouteLo,
                 remoteUuid[0], remoteUuid[1], remoteUuid[2], remoteUuid[3],
                 remoteUuid[4], remoteUuid[5], remoteUuid[6], remoteUuid[7],
                 remoteUuid[8], remoteUuid[9], remoteUuid[10], remoteUuid[11],
                 remoteUuid[12], remoteUuid[13], remoteUuid[14], remoteUuid[15]);
        setProperty("Stage2_ICM_LastXDomainConnect", ev);
        LOG("ICM: %s", ev);
        fXdLinkInfo = linkInfo;
        // On a cold boot with the cable already attached, Alpine Ridge firmware
        // has already authorized the XDomain before our driver loaded and
        // re-emits XDOMAIN_CONNECTED with APPROVED/REJECTED set (link=0x0301)
        // after ICM_DRIVER_READY. The peer still holds its pre-boot TBIP login
        // state and ignores our LOGIN_REQUESTs, so arm the existing TBIP_LOGOUT
        // + login-kick recovery. ICL/TGL reaches this through
        // icmResetConnectedPhyPorts(); AR skips that (no upstream PCIe2CIO
        // mailbox), so detect the pre-trained link from link_info instead.
        if (fIcmOps == kUSB4IcmOpsAlpineRidge &&
            (linkInfo & (USB4_ICM_LINK_INFO_APPROVED | USB4_ICM_LINK_INFO_REJECTED))) {
            fColdBootPretrainedLink = true;
            setProperty("Stage2_ICM_ColdBootPretrained", "yes_ar_xdomain");
        }
        uint64_t route = (static_cast<uint64_t>(localRouteHi) << 32) | localRouteLo;
        xdomainOnConnect(localUuid, remoteUuid, route);
        // Linux icm_tr_xdomain_connected(): remote_uuid is provided, so
        // tb_xdomain_alloc() skips tb_xdomain_link_init() and never enters
        // the XDomain lane bonding states (bonding_possible = false).
        fXdBondingPossible = false;
        fXdState = 0;
        fXdTargetLinkWidth = 0;
    } else if (code == USB4_ICM_EVENT_XDOMAIN_DISCONNECTED && wordCount >= 3) {
        uint32_t routeHi = hostWords[1];
        uint32_t routeLo = hostWords[2];
        char ev[96];
        snprintf(ev, sizeof(ev), "xdomain_disconnect route=0x%08x%08x", routeHi, routeLo);
        setProperty("Stage2_ICM_LastXDomainDisconnect", ev);
        LOG("ICM: %s", ev);
        xdomainOnDisconnect();
    }
}

void OpenUSB4::sendNotifyAck(uint64_t route) {
    uint32_t words[2];
    words[0] = OSSwapHostToBigInt32(static_cast<uint32_t>((route >> 32) & 0x3fffffU));
    words[1] = OSSwapHostToBigInt32(static_cast<uint32_t>(route & 0xffffffffULL));
    txControlPacket(kUSB4PkgNotifyAck, words, 2);
}

void OpenUSB4::sendPlugEventAck(uint64_t route, uint8_t port, bool unplug) {
    // Matches Linux tb_cfg_ack_plug(): PDF=TB_CFG_PKG_ERROR (3), error=7, port, pg=2(plug)/3(unplug)
    uint32_t pg = unplug ? 3U : 2U;
    uint32_t dw2 = 7U | ((static_cast<uint32_t>(port) & 0x3fU) << 8) | (pg << 30);
    uint32_t words[3];
    words[0] = OSSwapHostToBigInt32(static_cast<uint32_t>((route >> 32) & 0x3fffffU));
    words[1] = OSSwapHostToBigInt32(static_cast<uint32_t>(route & 0xffffffffULL));
    words[2] = OSSwapHostToBigInt32(dw2);
    txControlPacket(kUSB4PkgError, words, 3);
}

void OpenUSB4::repostRxSlot(uint16_t idx) {
    (void)idx;
    // Linux ring_write_descriptors() / tb_ctl_rx_submit(): repost one descriptor
    // at ring->head (the first NOT posted slot), advance head by one, then call
    // ring_iowrite_cons(ring, ring->head). The slot is deliberately NOT idx:
    // posting at idx+1 makes head move backwards in the hardware's ring model.
    if (fRxCons == fRxNext) {
        return; // ring_empty(): no free slot to post
    }
    uint16_t slot = fRxCons;
    fRxRing[slot].phys = fRxBufPhys + static_cast<uint64_t>(slot) * CTRL_FRAME_SIZE;
    fRxRing[slot].time = 0;
    fRxRing[slot].meta = nhiMakeDescMeta(0, 0, 0, NHI_DESC_FLAG_POSTED | NHI_DESC_FLAG_INTERRUPT);
    memoryBarrier();
    fRxCons = (fRxCons + 1) % CTRL_RX_RING_SIZE;
    // 32-bit aligned MMIO write: lower 16 bits = RX head (ring_iowrite_cons)
    writeMMIO32(NHI_REG_RX_RING_BASE + 8, static_cast<uint32_t>(fRxCons));
}

void OpenUSB4::beginTopology() {
    uint64_t now=0;clock_get_uptime(&now);
    fTransactionDeadline=now+3000000000ULL;
    recordStage("probe");
}

void OpenUSB4::endTopology() {
    fTransactionDeadline=0;
    if (!fPortCount || fSleeping) return;
    auto &slot=fPorts[0];
    recordStage(slot.pciReady?"pci-ready":slot.tunnelActive?"programmed":slot.xdomainActive?"peer":"probe-end");
    if (fDeparted && fHotPlugTimer && slot.hotPlugRetries<6) {
        fPendingProbeMask|=1;fHotPlugTimer->setTimeoutMS(150);
    }
    if (slot.lastLaneState==7 && inspectBridge(&slot).state==ChildState::empty && !pendingCleanup()) {
        fAwaitRemoval=false;
        if (!slot.xdomainActive && !fDmaPath.used && !fOwnPid) fDeparted=false;
    }
    if (fWakeReconcile && !fPendingProbeMask && !fDeparted && !fNetHeld && !fControlHeld &&
        !fAwaitRemoval && !fDmaPath.used && !fOwnPid && !fTbipPathTeardownFailed &&
        ((slot.lastLaneState==7 && !slot.tunnelActive && !pendingCleanup() && inspectBridge(&slot).state==ChildState::empty) ||
         (slot.pciReady && slot.tunnelActive) || (slot.tunnelActive && !fPath.written && !slot.adoptedTunnel))) {
        auto v78=inspectBridge(&slot);
        bool empty78=!occupied78 && slot.lastLaneState==7 && v78.state==ChildState::empty && v78.link!=0xffff && !(v78.link&0x2000);
        bool live78=sleepEntry78 && v78.entry==sleepEntry78 && v78.state==ChildState::live && v78.bound &&
            v78.link!=0xffff && (v78.link&0x2000) && slot.pciReady && slot.tunnelActive && routerIdentity(&slot,false);
        setProperty("XY78WakeLink",unsigned(v78.link),32);
        setProperty("XY78WakeEntry",v78.entry,64);
        if((!empty78 && !live78) || fSleeping || fPendingProbeMask || __atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE)){
            auto first=OSDynamicCast(OSNumber,getProperty("XY78FirstFailure"));
            if(!first || !first->unsigned32BitValue())setProperty("XY78FirstFailure",v78.link==0xffff?1u:2u,32);
            recordStage("wake-unverified");return;
        }
        if(!wake79.advance(xy79::topology,xy79::publishing))return;
        auto rd=getPMRootDomain();
        if(!rd || !setProperty("XY67RouterRestored",kOSBooleanTrue) ||
           !rd->setProperty(fPCIDevice->getFunctionNumber()==5?"XY70Nhi0Busy":"XY70Nhi1Busy",kOSBooleanFalse) ||
           !wake79.advance(xy79::publishing,xy79::verified)){
            setProperty("XY67RouterRestored",kOSBooleanFalse);
            if(rd)rd->setProperty(fPCIDevice->getFunctionNumber()==5?"XY70Nhi0Busy":"XY70Nhi1Busy",kOSBooleanTrue);
            wake79.advance(xy79::publishing,xy79::isolated);
            return;
        }
        fWakeReconcile=false;
        recordStage("wake-reconciled");
    }
}

void OpenUSB4::recordStage(const char *stage,int result) {
    uint64_t now=0;clock_get_uptime(&now);
    char name[32],value[192];
    unsigned index=__atomic_fetch_add(&fStageIndex,1u,__ATOMIC_RELAXED);
    snprintf(name,sizeof(name),"AMDHistory%02u",index%32);
    snprintf(value,sizeof(value),"n=%u ms=%llu fn=%u gen=%u stage=%s rc=%d pending=%u",
             index,(unsigned long long)(now/1000000ULL),unsigned(fPCIDevice?fPCIDevice->getFunctionNumber():255),
             fPortGeneration,stage,result,unsigned(pendingCleanup() || fDmaPath.used || fOwnPid));
    setProperty(name,value);
}

bool OpenUSB4::cfgBudget(bool sleep,uint64_t begin,uint32_t timeout) const {
    if (!fPhoenix) return true;
    uint64_t now=0;clock_get_uptime(&now);
    auto end=sleep?fSleepDeadline:fTransactionDeadline;
    return sleep==fSleeping && (!end || now<end) && now-begin<uint64_t(timeout)*1000000ULL;
}

void OpenUSB4::trackRequest(uint64_t route,uint32_t addr,uint8_t pdf,uint8_t words) {
    const unsigned seq=(addr>>27)&3;
    const uint8_t sender=!route?fReplyPort[0]:route<=63?fReplyPort[1]:route==fReplyRoute2?fReplyPort[2]:uint8_t(0);
    fRequests[seq]={route,addr,pdf,words,sender};
    clock_get_uptime(&fSentAt[seq]);++fSubmitted;
    stale70|=1u<<seq;
}

// Called only for CRC-checked packets under the Ring 0 owner. Do not recycle
// a timed-out sequence on the strength of a timer or an unrelated error.
bool OpenUSB4::acceptReply(uint8_t pdf,const uint32_t *packet,unsigned words,unsigned current) {
    if (ringBlocked()) return false;
    if (words<3 || (pdf!=kUSB4PkgRead && pdf!=kUSB4PkgWrite)) return false;
    uint64_t route=(uint64_t(OSSwapBigToHostInt32(packet[0])&0x3fffffU)<<32)|OSSwapBigToHostInt32(packet[1]);
    uint32_t addr=OSSwapBigToHostInt32(packet[2]);
    unsigned seq=(addr>>27)&3,port=(addr>>19)&63;
    for (unsigned i=0;i<2;i++) {
        const auto &old=fRetired[i][seq];
        if ((fRetiredMask[i]&(1u<<seq)) && old.route==route && old.pdf==pdf && old.words==words &&
            !((old.address^addr)&~(63u<<19))) {
            setProperty("AMDAmbiguousReplies",++fReplyRejects,32);return false;
        }
    }
    const auto &tag=fRequests[seq];
    const bool discovery=pdf==kUSB4PkgRead && !(tag.address&0x1fff) && ((tag.address>>25)&3)==kUSB4SpaceSwitch;
    const bool portOK=port==((tag.address>>19)&63) || (tag.sender && port==tag.sender) ||
                      (discovery && port!=0 && (route || !tag.sender));
    if (!(stale70&(1u<<seq)) || tag.route!=route || tag.pdf!=pdf || tag.words!=words ||
        !portOK || ((tag.address^addr)&~(63u<<19))) {
        setProperty("AMDRejectedReplies",++fReplyRejects,32);return false;
    }
    stale70&=~(1u<<seq);
    if (seq!=current) {setProperty("AMDLateReplies",++fLateReplies,32);return false;}
    if (discovery && port && route<=63) fReplyPort[route?1:0]=uint8_t(port);
    if (discovery && port && route>63) {fReplyRoute2=route;fReplyPort[2]=uint8_t(port);}
    return !(route && fDeparted);
}

void OpenUSB4::notePortEvent(bool unplug) {
    ++fPortGeneration;
    fPeerRequests=fPeerSequences=fIdleChecks=fPciRetries=0;
    fReplyPort[1]=fReplyPort[2]=0;fReplyRoute2=0;
    if (unplug) {fDeparted=true;fRebuilt=false;}
    recordStage(unplug?"unplug":"plug");
}

void OpenUSB4::handleAsyncPacket(uint8_t pdf, const uint32_t *beWords, uint32_t wordCount) {
    if (ringBlocked()) return;
    if (fPhoenix && pdf==kUSB4PkgError && wordCount>=3 && (OSSwapBigToHostInt32(beWords[2])&255)>=32) {
        auto code=OSSwapBigToHostInt32(beWords[2])&255;
        auto route=(uint64_t(OSSwapBigToHostInt32(beWords[0])&0x3fffffU)<<32)|OSSwapBigToHostInt32(beWords[1]);
        sendNotifyAck(route);
        if (!fSleeping && fHotPlugTimer && (code==32 || code==36 || code==37)) {
            fPendingProbeMask|=1;fHotPlugTimer->setTimeoutMS(5);
        }
        return;
    }
    if (fPhoenix && (pdf==kUSB4PkgRead || pdf==kUSB4PkgWrite)) {
        acceptReply(pdf,beWords,wordCount,4);return;
    }
    if (fPhoenix && pdf!=kUSB4PkgEvent && !(fNetEnabled && fNetController && !fSleeping &&
        !pendingCleanup() &&
        (pdf==kUSB4PkgXDomainReq || pdf==kUSB4PkgXDomainResp))) return;
    if(fPhoenix && pdf==kUSB4PkgEvent)__atomic_add_fetch(&topology69,1u,__ATOMIC_RELEASE);
    bool prevInAsync = fInAsyncPacket;
    fInAsyncPacket = true;
    if (pdf == kUSB4PkgEvent && wordCount >= 3) {
        uint32_t dw0 = OSSwapBigToHostInt32(beWords[0]);
        uint32_t dw1 = OSSwapBigToHostInt32(beWords[1]);
        uint32_t dw2 = OSSwapBigToHostInt32(beWords[2]);
        uint64_t route = (static_cast<uint64_t>(dw0 & 0x3fffffU) << 32) | dw1;
        uint8_t port = static_cast<uint8_t>(dw2 & 0x3fU);
        bool unplug = (dw2 & (1U << 31)) != 0;
        if (fPhoenix && route && route==fBranchParent && port==(fBranchRoute>>8) && unplug) {
            fBranchGone=true;fReplyRoute2=0;
        }

        fEventCount++;
        LOG("HOTPLUG EVENT #%u: route=0x%llx port=%u unplug=%u",
            fEventCount, (unsigned long long)route, port, unplug ? 1 : 0);

        char info[96];
        snprintf(info, sizeof(info), "count=%u route=0x%llx port=%u unplug=%u",
                 fEventCount, (unsigned long long)route, port, unplug ? 1 : 0);
        setProperty("Stage2_LastHotPlugEvent", info);
        setProperty("Stage2_EventCount", (uint64_t)fEventCount, 32);

        sendPlugEventAck(route, port, unplug);
        if (route != 0) {
            // Downstream routers (e.g. Intel Titan Ridge 8086:15ef) also require USB4 NOTIFY_ACK
            // (PDF=4) to stop 4 Hz HotPlug retransmission storms.
            sendNotifyAck(route);
        }
        fLinkDiagDirty = true;
        if (fHotPlugTimer) {
            fHotPlugTimer->setTimeoutMS(80);
        }
        if (route == 0 && port > 0) {
            for (uint8_t i = 0; i < fPortCount; i++) {
                USB4PortSlot *slot = &fPorts[i];
                if (slot->lane0Port != port && slot->lane1Port != port) {
                    continue;
                }
                if (fPhoenix && port==slot->lane0Port && (unplug || !slot->xdomainActive)) notePortEvent(unplug);
                if (fHotPlugTimer) {
                    if (fPhoenix && unplug && port==slot->lane0Port) {
                        slot->hotPlugRetries=0;
                        fPendingProbeMask |= 1U<<i;
                        fHotPlugTimer->setTimeoutMS(100);
                    } else if (!unplug && ((fPhoenix && port==slot->lane0Port) || (!slot->tunnelActive && !slot->xdomainActive))) {
                        fPendingProbeMask |= (1U << i);
                        slot->hotPlugRetries = 0;
                        fHotPlugTimer->setTimeoutMS(250);
                    } else if (unplug && (slot->tunnelActive || slot->xdomainActive || slot->xdomainProbed)) {
                        // Match either lane0 or lane1 unplug event to cleanly tear down PCIe or XDomain
                        fPendingProbeMask |= (1U << i);
                        fHotPlugTimer->setTimeoutMS(100);
                    }
                }
                break;
            }
        }
    } else if (pdf == kUSB4PkgError && wordCount >= 3) {
        uint32_t dw0 = OSSwapBigToHostInt32(beWords[0]);
        uint32_t dw1 = OSSwapBigToHostInt32(beWords[1]);
        uint32_t dw2 = OSSwapBigToHostInt32(beWords[2]);
        uint64_t route = (static_cast<uint64_t>(dw0 & 0x3fffffU) << 32) | dw1;
        LOG("NOTIFY/ERR: route=0x%llx dw2=0x%08x", (unsigned long long)route, dw2);
        sendNotifyAck(route);
    } else if (pdf == kUSB4PkgIcmEvent && wordCount >= 1) {
        // Linux ctl.c be32_to_cpu_array(): ICM EVENT packets are big-endian dwords.
        // Hold up to 64 dwords (256 bytes) so full 252-byte DEVICE_CONNECTED
        // packets (including all 220 bytes of ep_name) are never truncated.
        static constexpr uint32_t kMaxIcmWords = CTRL_FRAME_SIZE / 4;
        uint32_t hostWords[kMaxIcmWords];
        uint32_t n = wordCount > kMaxIcmWords ? kMaxIcmWords : wordCount;
        for (uint32_t i = 0; i < n; i++) {
            hostWords[i] = OSSwapBigToHostInt32(beWords[i]);
        }
        // Linux tb_domain_add() keeps tb->lock until icm_start() (root switch
        // enumeration) completes, so boot-time events are queued, not handled.
        if (fIcmEventsBlocked) {
            uint8_t hostPkt[sizeof(fDeferredIcmQueue[0])];
            if (n * 4 <= sizeof(hostPkt)) {
                for (uint32_t i = 0; i < n; i++) {
                    hostPkt[4 * i + 0] = static_cast<uint8_t>(hostWords[i] & 0xffU);
                    hostPkt[4 * i + 1] = static_cast<uint8_t>((hostWords[i] >> 8) & 0xffU);
                    hostPkt[4 * i + 2] = static_cast<uint8_t>((hostWords[i] >> 16) & 0xffU);
                    hostPkt[4 * i + 3] = static_cast<uint8_t>((hostWords[i] >> 24) & 0xffU);
                }
                enqueueIcmEvent(hostPkt, n * 4);
            }
        } else {
            icmHandleEvent(hostWords, n);
        }
        fLinkDiagDirty = true;
        if (fHotPlugTimer) {
            fHotPlugTimer->setTimeoutMS(80);
        }
    } else if (pdf == kUSB4PkgXDomainReq || pdf == kUSB4PkgXDomainResp) {
        bool isReq = (pdf == kUSB4PkgXDomainReq);
        if (isReq) fXDomainReqCount++; else fXDomainRespCount++;
        setProperty(isReq ? "Stage2_XDomainReqCount" : "Stage2_XDomainRespCount",
                    (uint64_t)(isReq ? fXDomainReqCount : fXDomainRespCount), 32);
        xdomainHandlePacket(pdf, beWords, wordCount);
    } else {
        LOG("ASYNC RX: pdf=%u words=%u", pdf, wordCount);
    }
    fInAsyncPacket = prevInAsync;
}

bool OpenUSB4::recoverSequences() {
    if (!fPhoenix || stale70!=15 || fSleeping || !fPhoenixOwned || !fRingsStarted || fControlHeld || ringHeld70) return false;
    uint64_t now=0,age=0;clock_get_uptime(&now);
    unsigned writes=0;
    for (unsigned i=0;i<4;i++) {
        if (now-fSentAt[i]>age) age=now-fSentAt[i];
        if (fRequests[i].pdf==kUSB4PkgWrite) writes|=1u<<i;
    }
    uint64_t ns=0;absolutetime_to_nanoseconds(age,&ns);
    setProperty("AMDSequenceAgeMS",ns/1000000,64);
    setProperty("AMDSubmittedRequests",fSubmitted,32);
    recordStage("sequence-full",int(stale70));
    const unsigned generation=fPortGeneration;
    drainOwned();
    if (generation!=fPortGeneration || fSleeping || fDeparted) return false;
    if (stale70!=15) return true;
    if (writes==15 || fRingRestarts>=2 || fXdUp || fDmaPath.used || fNetHeld || fNetRingStarted || fSleeping || fDeparted) return false;
    fRetiredMask[fRingRestarts]=stale70&~writes;
    for(unsigned i=0;i<4;i++) fRetired[fRingRestarts][i]=fRequests[i];
    ++fRingRestarts;
    stopControlRings();
    if (fControlHeld || fRingsStarted || !fXY42Idle || fSleeping) return false;
    if (!initControlRings()) {
        fRestartPending=!fControlHeld && fRingRestarts<2;
        fRestartWrites=writes;
        return false;
    }
    // Ring reset cannot prove whether a posted configuration write took effect.
    stale70=writes;
    recordStage("control-restarted",int(fRingRestarts));
    return true;
}

bool OpenUSB4::cfgRead(uint64_t route, uint8_t space, uint8_t port, uint16_t offset,
                      uint8_t dwordCount, uint32_t *outHostDwords, uint32_t timeoutMs,
                      uint8_t *outRespPort,bool sleep69) {
    Owner69 owner69(fPhoenix?&ringOwner69:nullptr);
    if(fPhoenix && (!owner69.slot || (fSleeping!=sleep69) || (route && fDeparted)))return false;
    uint64_t begin69=0;clock_get_uptime(&begin69);
    auto inTime69=[&](){return cfgBudget(sleep69,begin69,timeoutMs);};
    if (!inTime69()) return false;
    if (ringBlocked() || !fRingsStarted || dwordCount == 0 || dwordCount > 60 || !outHostDwords) {
        return false;
    }

    uint8_t seq=0;
    if(!next70(seq) && (!recoverSequences() || !next70(seq) || !inTime69() || fSleeping || (route && fDeparted)))return false;
    uint32_t routeHi = static_cast<uint32_t>((route >> 32) & 0x3fffffU);
    uint32_t routeLo = static_cast<uint32_t>(route & 0xffffffffULL);
    uint32_t addrWord = (static_cast<uint32_t>(offset) & 0x1fffU)
                      | ((static_cast<uint32_t>(dwordCount) & 0x3fU) << 13)
                      | ((static_cast<uint32_t>(port) & 0x3fU) << 19)
                      | ((static_cast<uint32_t>(space) & 0x3U) << 25)
                      | ((static_cast<uint32_t>(seq) & 0x3U) << 27);
    const uint32_t addrMaskNoPort = ~(0x3fU << 19);

    // A ring restart cannot distinguish an old response with the same wire tag.
    // Pick a different sequence, or a longer read within the router header.
    const uint8_t requested=dwordCount;
    unsigned skip=0;
    if (fPhoenix && fRingRestarts) {
        auto conflict=[&](){
            for(unsigned i=0;i<2;i++) {
                const auto &old=fRetired[i][seq];
                if ((fRetiredMask[i]&(1u<<seq)) && old.route==route && !((old.address^addrWord)&~(63u<<19))) return true;
            }
            return false;
        };
        for(unsigned j=0;j<3 && conflict();j++) {
            if (!next70(seq)) return false;
            addrWord=(addrWord&~(3u<<27))|(uint32_t(seq)<<27);
        }
        while(conflict()) {
            // Only widen inside defined header words, never into arbitrary capabilities.
            if (space==kUSB4SpacePort && offset && offset+requested<=5 && skip<offset) ++skip;
            else if (space!=kUSB4SpaceSwitch || offset || dwordCount>=5) {
                setProperty("AMDReadBlockedTag",addrWord,32);return false;
            }
            ++dwordCount;
            addrWord=(addrWord&~0x7ffffu)|(uint32_t(dwordCount)<<13)|(offset-skip);
        }
    }
    uint32_t reqBe[3];
    reqBe[0] = OSSwapHostToBigInt32(routeHi);
    reqBe[1] = OSSwapHostToBigInt32(routeLo);
    reqBe[2] = OSSwapHostToBigInt32(addrWord);

    if (!txControlPacket(kUSB4PkgRead, reqBe, 3)) {
        snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "tx_fail");
        return false;
    }
    snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "timeout");

    if(fPhoenix)trackRequest(route,addrWord,kUSB4PkgRead,uint8_t(3+dwordCount));
    for (uint32_t elapsed = 0; elapsed < timeoutMs && inTime69(); elapsed++) {
        memoryBarrier();
        uint32_t meta = fRxRing[fRxNext].meta;
        if (nhiDescFlags(meta) & NHI_DESC_FLAG_COMPLETED) {
            uint16_t idx = fRxNext;
            fRxNext = (fRxNext + 1) % CTRL_RX_RING_SIZE;

            uint32_t len = nhiDescLength(meta);
            uint8_t pdf = nhiDescEOF(meta);
            const uint8_t *rxBuf = fRxBufVirt + static_cast<size_t>(idx) * CTRL_FRAME_SIZE;

            bool matched = false;
            if (len >= 12 && (len % 4) == 0 && len <= CTRL_FRAME_SIZE) {
                const uint32_t *beWords = reinterpret_cast<const uint32_t *>(rxBuf);
                uint32_t wordsNoCrc = (len / 4) - 1;

                if (pdf == kUSB4PkgIcmEvent) {
                    // ICM firmware events (PDF=10) do not carry a USB4 CRC-32C;
                    // forward before CRC validation (matches Linux ctl.c & drainRxRing).
                    handleAsyncPacket(pdf, beWords, wordsNoCrc);
                } else if (len >= 16) {
                    uint32_t calcCrc = usb4Crc32c(rxBuf, len - 4);
                    uint32_t pktCrc = 0;
                    memcpy(&pktCrc, rxBuf + len - 4, 4);
                    pktCrc = OSSwapBigToHostInt32(pktCrc);

                    if (calcCrc != pktCrc) {
                        snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "crc pdf=%u len=%u", pdf, len);
                        LOG("cfgRead: CRC mismatch pdf=%u len=%u calc=0x%08x pkt=0x%08x",
                            pdf, len, calcCrc, pktCrc);
                    } else if (fPhoenix && (pdf==kUSB4PkgRead || pdf==kUSB4PkgWrite) &&
                               !acceptReply(pdf,beWords,wordsNoCrc,seq)) {
                        // A delayed reply may have retired another request.
                    } else if (pdf == kUSB4PkgRead && wordsNoCrc == static_cast<uint32_t>(3 + dwordCount)) {
                        uint32_t rDw0 = OSSwapBigToHostInt32(beWords[0]);
                        uint32_t rDw1 = OSSwapBigToHostInt32(beWords[1]);
                        uint32_t rAddr = OSSwapBigToHostInt32(beWords[2]);
                        // Hardware sets rAddr.port [24:19] to sender's upstream port, so mask port bits
                        if ((rDw0 & 0x3fffffU) == routeHi && rDw1 == routeLo &&
                            (rAddr & addrMaskNoPort) == (addrWord & addrMaskNoPort)) {
                            if (outRespPort) {
                                *outRespPort = static_cast<uint8_t>((rAddr >> 19) & 0x3fU);
                            }
                            for (uint8_t i = 0; i < requested; i++) {
                                outHostDwords[i] = OSSwapBigToHostInt32(beWords[3 + skip + i]);
                            }
                            matched = true;
                            snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "ok");
                        } else {
                            snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "mismatch r=%08x:%08x a=%08x e=%08x",
                                     rDw0, rDw1, rAddr, addrWord);
                            LOG("cfgRead: read resp mismatch rAddr=0x%08x exp=0x%08x", rAddr, addrWord);
                        }
                    } else if (pdf == kUSB4PkgError && wordsNoCrc >= 3) {
                        uint32_t eDw0 = OSSwapBigToHostInt32(beWords[0]);
                        uint32_t eDw1 = OSSwapBigToHostInt32(beWords[1]);
                        uint32_t errDw2 = OSSwapBigToHostInt32(beWords[2]);
                        uint64_t eRoute = (static_cast<uint64_t>(eDw0 & 0x3fffffU) << 32) | eDw1;
                        uint8_t errPort = static_cast<uint8_t>((errDw2 >> 8) & 0x3fU);
                        bool forThisReq = (eRoute == route) ||
                                          (route != 0 && eRoute == 0 &&
                                           (errPort == static_cast<uint8_t>(route & 0x3fULL) || errPort == 0));
                        if (fPhoenix) forThisReq=(errDw2&255)<32 && eRoute==route && (!errPort || errPort==port || errPort==fRequests[seq].sender);
                        if (forThisReq) {
                            snprintf(fLastCfgDiag, sizeof(fLastCfgDiag), "err r=0x%llx dw2=0x%08x",
                                     (unsigned long long)eRoute, errDw2);
                            LOG("cfgRead: error packet route=0x%llx eRoute=0x%llx port=%u space=%u off=0x%x err=0x%08x",
                                (unsigned long long)route, (unsigned long long)eRoute, port, space, offset, errDw2);
                            repostRxSlot(idx);
                            return false;
                        }
                        handleAsyncPacket(pdf, beWords, wordsNoCrc);
                    } else {
                        handleAsyncPacket(pdf, beWords, wordsNoCrc);
                    }
                }
            }

            repostRxSlot(idx);
            if (matched) {
                return inTime69();
            }
            continue; // check if another RX packet is already waiting
        }
        IOSleep(1);
    }

    return false;
}

bool OpenUSB4::cfgWrite(uint64_t route, uint8_t space, uint8_t port, uint16_t offset,
                       uint8_t dwordCount, const uint32_t *hostDwords, uint32_t timeoutMs,bool sleep69,bool *submitted) {
    if (submitted) *submitted=false;
    Owner69 owner69(fPhoenix?&ringOwner69:nullptr);
    if(fPhoenix && (!owner69.slot || (fSleeping!=sleep69) || (route && fDeparted)))return false;
    uint64_t begin69=0;clock_get_uptime(&begin69);
    auto inTime69=[&](){return cfgBudget(sleep69,begin69,timeoutMs);};
    if (!inTime69()) return false;
    if (ringBlocked() || !fRingsStarted || dwordCount == 0 || dwordCount > 56 || !hostDwords) {
        return false;
    }

    uint8_t seq=0;
    if(!next70(seq) && (!recoverSequences() || !next70(seq) || !inTime69() || fSleeping || (route && fDeparted)))return false;
    uint32_t routeHi = static_cast<uint32_t>((route >> 32) & 0x3fffffU);
    uint32_t routeLo = static_cast<uint32_t>(route & 0xffffffffULL);
    uint32_t addrWord = (static_cast<uint32_t>(offset) & 0x1fffU)
                      | ((static_cast<uint32_t>(dwordCount) & 0x3fU) << 13)
                      | ((static_cast<uint32_t>(port) & 0x3fU) << 19)
                      | ((static_cast<uint32_t>(space) & 0x3U) << 25)
                      | ((static_cast<uint32_t>(seq) & 0x3U) << 27);
    const uint32_t addrMaskNoPort = ~(0x3fU << 19);

    uint32_t reqBe[60];
    reqBe[0] = OSSwapHostToBigInt32(routeHi);
    reqBe[1] = OSSwapHostToBigInt32(routeLo);
    reqBe[2] = OSSwapHostToBigInt32(addrWord);
    for (uint8_t i = 0; i < dwordCount; i++) {
        reqBe[3 + i] = OSSwapHostToBigInt32(hostDwords[i]);
    }

    if (!txControlPacket(kUSB4PkgWrite, reqBe, static_cast<uint32_t>(3 + dwordCount))) {
        return false;
    }

    if (submitted) *submitted=true;
    if(fPhoenix)trackRequest(route,addrWord,kUSB4PkgWrite,3);
    for (uint32_t elapsed = 0; elapsed < timeoutMs && inTime69(); elapsed++) {
        memoryBarrier();
        uint32_t meta = fRxRing[fRxNext].meta;
        if (nhiDescFlags(meta) & NHI_DESC_FLAG_COMPLETED) {
            uint16_t idx = fRxNext;
            fRxNext = (fRxNext + 1) % CTRL_RX_RING_SIZE;

            uint32_t len = nhiDescLength(meta);
            uint8_t pdf = nhiDescEOF(meta);
            const uint8_t *rxBuf = fRxBufVirt + static_cast<size_t>(idx) * CTRL_FRAME_SIZE;

            bool matched = false;
            if (len >= 12 && (len % 4) == 0 && len <= CTRL_FRAME_SIZE) {
                const uint32_t *beWords = reinterpret_cast<const uint32_t *>(rxBuf);
                uint32_t wordsNoCrc = (len / 4) - 1;

                if (pdf == kUSB4PkgIcmEvent) {
                    handleAsyncPacket(pdf, beWords, wordsNoCrc);
                } else if (len >= 16) {
                    uint32_t calcCrc = usb4Crc32c(rxBuf, len - 4);
                    uint32_t pktCrc = 0;
                    memcpy(&pktCrc, rxBuf + len - 4, 4);
                    pktCrc = OSSwapBigToHostInt32(pktCrc);

                    if (calcCrc != pktCrc) {
                        LOG("cfgWrite: CRC mismatch pdf=%u len=%u calc=0x%08x pkt=0x%08x",
                            pdf, len, calcCrc, pktCrc);
                    } else if (fPhoenix && (pdf==kUSB4PkgRead || pdf==kUSB4PkgWrite) &&
                               !acceptReply(pdf,beWords,wordsNoCrc,seq)) {
                        // Already accounted for above.
                    } else if (pdf == kUSB4PkgWrite && wordsNoCrc == 3) {
                        uint32_t rDw0 = OSSwapBigToHostInt32(beWords[0]);
                        uint32_t rDw1 = OSSwapBigToHostInt32(beWords[1]);
                        uint32_t rAddr = OSSwapBigToHostInt32(beWords[2]);
                        if ((rDw0 & 0x3fffffU) == routeHi && rDw1 == routeLo &&
                            (rAddr & addrMaskNoPort) == (addrWord & addrMaskNoPort)) {
                            matched = true;
                        } else {
                            LOG("cfgWrite: resp mismatch rAddr=0x%08x exp=0x%08x", rAddr, addrWord);
                        }
                    } else if (pdf == kUSB4PkgError && wordsNoCrc >= 3) {
                        const uint64_t errorRoute69=(uint64_t(OSSwapBigToHostInt32(beWords[0])&0x3fffffu)<<32)|OSSwapBigToHostInt32(beWords[1]);
                        uint32_t errDw2 = OSSwapBigToHostInt32(beWords[2]);
                        if (fPhoenix && (errDw2&255)>=32) {handleAsyncPacket(pdf,beWords,wordsNoCrc);repostRxSlot(idx);continue;}
                        if(fPhoenix && errorRoute69!=route){repostRxSlot(idx);continue;}
                        unsigned errPort=(errDw2>>8)&63;
                        if (fPhoenix && errPort && errPort!=port && errPort!=fRequests[seq].sender) {repostRxSlot(idx);continue;}
                        LOG("cfgWrite: error packet route=0x%llx port=%u space=%u off=0x%x err=0x%08x",
                            (unsigned long long)route, port, space, offset, errDw2);
                        repostRxSlot(idx);
                        return false;
                    } else {
                        handleAsyncPacket(pdf, beWords, wordsNoCrc);
                    }
                }
            }

            repostRxSlot(idx);
            if (matched) {
                return inTime69();
            }
            continue;
        }
        IOSleep(1);
    }

    return false;
}

void OpenUSB4::dumpCapList(uint64_t route, uint8_t space, uint8_t port, uint8_t firstCap,
                          char *outBuf, size_t outBufLen,
                          uint8_t *outLaneCapOff, uint8_t *outAdapCapOff,
                          uint8_t *outUsb4CapOff) {
    if (!outBuf || outBufLen == 0) {
        return;
    }
    outBuf[0] = '\0';
    if (outLaneCapOff) {
        *outLaneCapOff = 0;
    }
    if (outAdapCapOff) {
        *outAdapCapOff = 0;
    }
    if (outUsb4CapOff) {
        *outUsb4CapOff = 0;
    }

    uint8_t off = firstCap;
    size_t pos = 0;
    for (int step = 0; step < 16 && off != 0; step++) {
        uint32_t capDw = 0;
        if (!cfgRead(route, space, port, off, 1, &capDw, 120)) {
            break;
        }
        uint8_t nextOff = static_cast<uint8_t>(capDw & 0xffU);
        uint8_t capId   = static_cast<uint8_t>((capDw >> 8) & 0xffU);

        // TB_PORT_CAP_PHY (Lane Adapter Cap) = 0x01, TB_PORT_CAP_ADAP = 0x04, TB_PORT_CAP_USB4 = 0x06
        if (outLaneCapOff && *outLaneCapOff == 0 && capId == 0x01) {
            *outLaneCapOff = off;
        }
        if (outAdapCapOff && *outAdapCapOff == 0 && capId == 0x04) {
            *outAdapCapOff = off;
        }
        if (outUsb4CapOff && *outUsb4CapOff == 0 && capId == 0x06) {
            *outUsb4CapOff = off;
        }

        int n = snprintf(outBuf + pos, outBufLen - pos, "%s0x%02x@0x%02x",
                         (pos > 0) ? "," : "", capId, off);
        if (n > 0 && static_cast<size_t>(n) < outBufLen - pos) {
            pos += static_cast<size_t>(n);
        }
        if (nextOff == off) {
            break;
        }
        off = nextOff;
    }
}

USB4PortSlot *OpenUSB4::findSlotByLanePort(uint8_t port) {
    for (uint8_t i = 0; i < fPortCount; i++) {
        if (fPorts[i].lane0Port == port || fPorts[i].lane1Port == port) {
            return &fPorts[i];
        }
    }
    return nullptr;
}

bool OpenUSB4::unlockHostPort(uint8_t port) {
    // Matches Linux usb4_port_unlock(): clear ADP_CS_4_LCK (BIT(31))
    uint32_t val = 0;
    if (!cfgRead(0, kUSB4SpacePort, port, USB4_ADP_CS_4, 1, &val, 200)) {
        return false;
    }
    if (val & USB4_ADP_CS_4_LCK) {
        val &= ~USB4_ADP_CS_4_LCK;
        return cfgWrite(0, kUSB4SpacePort, port, USB4_ADP_CS_4, 1, &val, 200);
    }
    return true;
}

bool OpenUSB4::waitForRouterBit(uint64_t route, uint16_t regOff, uint32_t mask,
                               uint32_t expected, uint32_t timeoutMs) {
    uint32_t steps = (timeoutMs + 9) / 10;
    for (uint32_t i = 0; i < steps; i++) {
        uint32_t val = 0;
        if (cfgRead(route, kUSB4SpaceSwitch, 0, regOff, 1, &val, 150)) {
            if ((val & mask) == expected) {
                return true;
            }
        }
        IOSleep(10);
    }
    return false;
}

uint8_t OpenUSB4::calcLaneCredits(uint64_t route, uint8_t lanePort, bool bonded) {
    uint32_t desired = bonded ? 32U : 16U;
    uint32_t cs4 = 0;
    if (cfgRead(route, kUSB4SpacePort, lanePort, USB4_ADP_CS_4, 1, &cs4, 150)) {
        uint32_t total = (cs4 & USB4_ADP_CS_4_TOTAL_MASK) >> USB4_ADP_CS_4_TOTAL_SHIFT;
        uint32_t nfc   = cs4 & USB4_ADP_CS_4_NFC_MASK;
        if (total > nfc + 2) {
            uint32_t avail = total - nfc - 2;
            if (desired > avail) {
                desired = avail;
            }
        }
    }
    if (desired < USB4_MIN_PCIE_CREDITS) {
        desired = USB4_MIN_PCIE_CREDITS;
    }
    if (desired > 64U) {
        desired = 64U;
    }
    return static_cast<uint8_t>(desired);
}

// Strict port of Linux switch.c:
//   tb_switch_lane_bonding_enable() (lines 2970-3012)
//   tb_port_lane_bonding_enable()   (lines 1139-1188)
//   tb_port_width_supported()       (lines 1019-1040)
//   tb_wait_for_port()              (lines 504-560)
//   tb_port_wait_for_link_width()   (lines 1223-1249)
bool OpenUSB4::enableLaneBonding(USB4PortSlot *slot, uint64_t dsRoute,
                                uint8_t dsLane0, uint8_t dsLane0Cap,
                                uint8_t dsLane1, uint8_t dsLane1Cap) {
    if (!slot || slot->lane1Port == 0 || slot->lane1CapOff == 0 ||
        dsLane0Cap == 0 || dsLane1Cap == 0) {
        return false;
    }

    const unsigned generation=fPortGeneration;
    phoenix::BondJournal journal{};
    auto access=[&](bool write,uint64_t route,uint8_t port,uint8_t cap,uint32_t &value) {
        if (fPhoenix && (generation!=fPortGeneration || fSleeping || fDeparted || ringBlocked())) return false;
        return write ? cfgWrite(route,kUSB4SpacePort,port,cap+1,1,&value,150)
                     : cfgRead(route,kUSB4SpacePort,port,cap+1,1,&value,150) && value!=~0u;
    };
    auto rollback=[&](){
        if (!fPhoenix || !journal.count) return;
        // Never restore old settings onto a replacement router.
        fBondUncertain=true;
        if (generation==fPortGeneration && !fDeparted && routerIdentity(slot,false) && journal.restore(access)) {
            fBondUncertain=false;
        }
        setProperty("AMDBondRollback",fBondUncertain?"isolated":"verified");
    };
    auto getWidth = [&](uint64_t r, uint8_t p, uint8_t capOff) -> int {
        uint32_t val = 0;
        if (!p || !capOff || !access(false,r,p,capOff,val) || (fPhoenix && generation!=fPortGeneration)) {
            return -1;
        }
        return static_cast<int>((val & USB4_LANE_CS_1_CURRENT_WIDTH_MASK) >>
                                USB4_LANE_CS_1_CURRENT_WIDTH_SHIFT);
    };
    auto widthSupported = [this](uint64_t r, uint8_t p, uint8_t capOff,
                                 uint32_t width) -> bool {
        uint32_t phy = 0;
        if (!p || !capOff ||
            !cfgRead(r, kUSB4SpacePort, p, capOff + USB4_LANE_ADP_CS_0, 1, &phy, 150) || phy==~0u) {
            return false;
        }
        uint32_t widths = (phy & USB4_LANE_CS_0_SUP_WIDTH_MASK) >>
                          USB4_LANE_CS_0_SUP_WIDTH_SHIFT;
        return (widths & width) != 0;
    };
    auto setLinkWidth = [&](uint64_t r, uint8_t p, uint8_t capOff,
                               uint32_t width) -> bool {
        uint32_t val = 0;
        if (!p || !capOff || !access(false,r,p,capOff,val)) {
            return false;
        }
        const auto before=val;
        val &= ~USB4_LANE_CS_1_TARGET_WIDTH_MASK;
        if (width == TB_LINK_WIDTH_SINGLE) {
            val |= (USB4_LANE_TARGET_W_SINGLE << USB4_LANE_CS_1_TARGET_WIDTH_SHIFT);
        } else if (width == TB_LINK_WIDTH_DUAL) {
            val |= (USB4_LANE_TARGET_W_DUAL << USB4_LANE_CS_1_TARGET_WIDTH_SHIFT);
        } else {
            return false;
        }
        if (fPhoenix && !journal.save(r,p,capOff,before,val)) return false;
        return access(true,r,p,capOff,val);
    };
    auto setLaneBonding = [&](uint64_t r, uint8_t p, uint8_t capOff,
                                 bool bonding) -> bool {
        uint32_t val = 0;
        if (!p || !capOff || !access(false,r,p,capOff,val)) {
            return false;
        }
        const auto before=val;
        if (bonding) {
            val |= USB4_LANE_CS_1_LB;
        } else {
            val &= ~USB4_LANE_CS_1_LB;
        }
        if (fPhoenix && !journal.save(r,p,capOff,before,val)) return false;
        return access(true,r,p,capOff,val);
    };

    // Linux tb_switch_lane_bonding_enable(): width check on up (device) and
    // down (host) ports.
    if (!widthSupported(dsRoute, dsLane0, dsLane0Cap, TB_LINK_WIDTH_DUAL) ||
        !widthSupported(0, slot->lane0Port, slot->lane0CapOff, TB_LINK_WIDTH_DUAL)) {
        setProperty("Stage3_LaneBond", "width_dual_unsupported");
        return false;
    }

    // Linux tb_wait_for_port(down->dual_link_port, false): 10 retries x 100ms.
    // States: 0 disabled -> 0, 7 unplugged -> 0; 2 UP, 3 TX_CL0S, 4 RX_CL0S,
    // 5 CL1, 6 CL2 are "connected, link is up" -> 1; anything else retries.
    bool lane1Up = false;
    for (int retries = 0; retries < 10; retries++) {
        uint32_t h1[2] = {0, 0};
        if (!cfgRead(0, kUSB4SpacePort, slot->lane1Port, slot->lane1CapOff, 2, h1, 150)) {
            setProperty("Stage3_LaneBond", "lane1_read_fail");
            return false;
        }
        uint32_t state = (h1[1] >> 26) & 0xfU;
        if (state == 0U || state == 7U) {
            break;
        }
        if (state == 2U || state == 3U || state == 4U || state == 5U || state == 6U) {
            lane1Up = true;
            break;
        }
        IOSleep(100);
    }
    if (!lane1Up) {
        setProperty("Stage3_LaneBond", "lane1_not_up");
        return false;
    }

    // Linux tb_port_lane_bonding_enable(): per port (primary lane0 + dual lane1).
    auto portLaneBondingEnable = [&](uint64_t r, uint8_t p, uint8_t capOff,
                                     uint8_t dualP, uint8_t dualCapOff,
                                     bool isUpstream) -> bool {
        int width = getWidth(r, p, capOff);
        if (width<0) return false;
        if (width == static_cast<int>(TB_LINK_WIDTH_SINGLE)) {
            if (!setLinkWidth(r, p, capOff, TB_LINK_WIDTH_DUAL)) {
                return false;
            }
        }
        width = getWidth(r, dualP, dualCapOff);
        if (width<0) return false;
        if (width == static_cast<int>(TB_LINK_WIDTH_SINGLE)) {
            if (!setLinkWidth(r, dualP, dualCapOff, TB_LINK_WIDTH_DUAL)) {
                if (!fPhoenix) (void)setLinkWidth(r, dualP, dualCapOff, TB_LINK_WIDTH_SINGLE);
                return false;
            }
        }
        if (width == static_cast<int>(TB_LINK_WIDTH_SINGLE) && !isUpstream) {
            if (!setLaneBonding(r, p, capOff, true)) {
                if (!fPhoenix) (void)setLinkWidth(r, dualP, dualCapOff, TB_LINK_WIDTH_SINGLE);
                if (!fPhoenix) (void)setLinkWidth(r, p, capOff, TB_LINK_WIDTH_SINGLE);
                return false;
            }
        }
        return true;
    };

    // up = downstream device upstream port (dsRoute), down = our host port.
    if (!portLaneBondingEnable(dsRoute, dsLane0, dsLane0Cap,
                               dsLane1, dsLane1Cap, true)) {
        rollback();
        setProperty("Stage3_LaneBond", "enable_up_failed");
        return false;
    }
    if (!portLaneBondingEnable(0, slot->lane0Port, slot->lane0CapOff,
                               slot->lane1Port, slot->lane1CapOff, false)) {
        setProperty("Stage3_LaneBond", "enable_down_failed");
        if (fPhoenix) {rollback();return false;}
        // Linux tb_port_lane_bonding_disable(up)
        (void)setLaneBonding(dsRoute, dsLane0, dsLane0Cap, false);
        (void)setLinkWidth(dsRoute, dsLane1, dsLane1Cap, TB_LINK_WIDTH_SINGLE);
        (void)setLinkWidth(dsRoute, dsLane0, dsLane0Cap, TB_LINK_WIDTH_SINGLE);
        return false;
    }

    // Linux tb_port_wait_for_link_width(down,
    //     TB_LINK_WIDTH_DUAL | TB_LINK_WIDTH_ASYM_TX | TB_LINK_WIDTH_ASYM_RX, 100)
    const uint32_t widthMask = TB_LINK_WIDTH_DUAL | TB_LINK_WIDTH_ASYM_TX |
                               TB_LINK_WIDTH_ASYM_RX;
    for (int t = 0; t < 100; t++) {
        int w = getWidth(0, slot->lane0Port, slot->lane0CapOff);
        if (w<0) break;
        if (w > 0 && !(w & (w-1)) && (static_cast<uint32_t>(w) & widthMask)) {
            char msg[64];
            snprintf(msg, sizeof(msg), "ok width=0x%x", static_cast<unsigned>(w));
            setProperty("Stage3_LaneBond", msg);
            return true;
        }
        IOSleep(1);
    }
    rollback();
    setProperty("Stage3_LaneBond", "wait_width_timeout");
    return false;
}

bool OpenUSB4::programHop(uint64_t route, uint8_t inPort, uint16_t inHop,
                         uint16_t nextHop, uint8_t outPort, bool enable,
                         bool isLaneIngress, uint8_t initialCredits,
                         bool ingressFc, bool egressFc) {
    uint32_t hop[2] = {0, 0};
    uint16_t off = static_cast<uint16_t>(2U * inHop);
    if (!cfgRead(route, kUSB4SpaceHops, inPort, off, 2, hop, 200)) {
        return false;
    }
    usb4BuildHopEntry(hop, nextHop, outPort, enable, isLaneIngress,
                      initialCredits, ingressFc, egressFc);
    return cfgWrite(route, kUSB4SpaceHops, inPort, off, 2, hop, 200);
}

bool OpenUSB4::programDmaHop(uint64_t route, uint8_t inPort, uint16_t inHop,
                             uint16_t nextHop, uint8_t outPort, bool enable,
                             bool isLaneIngress, uint8_t initialCredits,
                             bool ingressFc, bool egressFc) {
    uint32_t hop[2] = {0, 0};
    uint16_t off = static_cast<uint16_t>(2U * inHop);
    if (!cfgRead(route, kUSB4SpaceHops, inPort, off, 2, hop, 200)) {
        return false;
    }
    usb4BuildHopEntryEx(hop, nextHop, outPort, enable, isLaneIngress,
                        initialCredits, USB4_DMA_PRIORITY, USB4_DMA_WEIGHT,
                        ingressFc, egressFc);
    return cfgWrite(route, kUSB4SpaceHops, inPort, off, 2, hop, 200);
}

bool OpenUSB4::deactivateHop(uint64_t route, uint8_t inPort, uint16_t inHop,bool sleep) {
    uint32_t hop[2] = {0, 0};
    uint16_t off = static_cast<uint16_t>(2U * inHop);
    if (!cfgRead(route, kUSB4SpaceHops, inPort, off, 2, hop, sleep?30:150,nullptr,sleep)) {
        return false;
    }
    hop[0] &= ~(1U << 31); // Clear enable bit
    return cfgWrite(route, kUSB4SpaceHops, inPort, off, 2, hop, sleep?30:150,sleep);
}

void OpenUSB4::discoverTRPBridges() {
    if (fPhoenix) { phoenixBridge();return; }
    for (uint8_t i = 0; i < MAX_USB4_PORTS; i++) {
        OSSafeReleaseNULL(fPorts[i].trpBridge);
    }

    IORegistryEntry *parent = fPCIDevice ? fPCIDevice->getParentEntry(gIOServicePlane) : nullptr;
    if (!parent) {
        return;
    }

    uint16_t nhiVid = fPCIDevice->configRead16(kIOPCIConfigVendorID);
    uint16_t nhiDid = fPCIDevice->configRead16(kIOPCIConfigDeviceID);
    const USB4PlatformEntry *plat = usb4FindPlatformByNhi(nhiVid, nhiDid);
    if (!plat || (plat->trpDid0 == 0 && plat->trpDid1 == 0)) {
        setProperty("Stage4_TRP_Found", "unmapped_platform");
        return;
    }
    uint16_t wantDid0 = plat->trpDid0;
    uint16_t wantDid1 = plat->trpDid1;

    IOPCIDevice *fallbackDevs[MAX_USB4_PORTS] = {nullptr};
    uint16_t fallbackDids[MAX_USB4_PORTS] = {0};
    uint8_t fallbackCount = 0;

    OSIterator *iter = parent->getChildIterator(gIOServicePlane);
    if (!iter) {
        return;
    }
    OSObject *obj = nullptr;
    while ((obj = iter->getNextObject()) != nullptr) {
        IOPCIDevice *dev = OSDynamicCast(IOPCIDevice, obj);
        if (!dev) {
            continue;
        }
        uint16_t vid = dev->configRead16(kIOPCIConfigVendorID);
        uint16_t did = dev->configRead16(kIOPCIConfigDeviceID);
        if (vid != plat->vendorId) {
            continue;
        }
        // Pass 1: strict slot0=trpDid0 / slot1=trpDid1 pairing (preserves exact
        // receptacle-to-TRP mapping on Lunar Lake / Arrow Lake / Alder Lake).
        if (wantDid0 != 0 && did == wantDid0 && fPortCount >= 1 && !fPorts[0].trpBridge) {
            dev->retain();
            fPorts[0].trpBridge = dev;
        } else if (wantDid1 != 0 && did == wantDid1 && fPortCount >= 2 && !fPorts[1].trpBridge) {
            dev->retain();
            fPorts[1].trpBridge = dev;
        } else if (((wantDid0 != 0 && did == wantDid0) || (wantDid1 != 0 && did == wantDid1)) &&
                   fallbackCount < MAX_USB4_PORTS) {
            // Pass 2 fallback for platforms like Tiger Lake-LP where only one
            // interleaved TRP function is present per NHI.
            dev->retain();
            fallbackDevs[fallbackCount] = dev;
            fallbackDids[fallbackCount] = did;
            fallbackCount++;
        }
    }
    iter->release();

    for (uint8_t k = 0; k < fallbackCount; k++) {
        for (uint8_t i = 0; i < fPortCount && i < MAX_USB4_PORTS; i++) {
            if (!fPorts[i].trpBridge) {
                fPorts[i].trpBridge = fallbackDevs[k];
                fallbackDevs[k] = nullptr;
                LOG("TRP: fallback matched 0x%04x for slot %u", fallbackDids[k], i);
                break;
            }
        }
        OSSafeReleaseNULL(fallbackDevs[k]);
    }

    char trpInfo[64];
    snprintf(trpInfo, sizeof(trpInfo), "slot0=%u slot1=%u",
             (fPortCount >= 1 && fPorts[0].trpBridge) ? 1 : 0,
             (fPortCount >= 2 && fPorts[1].trpBridge) ? 1 : 0);
    setProperty("Stage4_TRP_Found", trpInfo);

    // Ensure DevCtl2.LTR_EN is enabled on discovered TRPs (IOPCIFamily does not restore LTR_EN
    // after deep S0ix / TCSS power-gating wakes).
    ensureTRPLtrEnabled();
}

// Never turn a failed or invalidated iterator into permission to tear down
// a live path. Only the PCI bridge's immediate PCI children establish a route.
OpenUSB4::BridgeView OpenUSB4::inspectBridge(USB4PortSlot *slot) {
    BridgeView view;
    auto bridge=slot?slot->trpBridge:nullptr;
    if (!bridge || bridge->isInactive() || bridge->configRead32(0)!=0x14ef1022) return view;
    UInt8 cap=0;
    if (!bridge->findPCICapability(kIOPCIPCIExpressCapability,&cap) || cap<0x40 || cap>0xec || (cap&3)) return view;
    const auto flags=bridge->configRead16(UInt8(cap+2));
    if (((flags>>4)&15)!=4) return view;
    view.link=bridge->configRead16(UInt8(cap+0x12));
    if (view.link==0xffff) return view;
    auto drivers=bridge->getChildIterator(gIOServicePlane);
    if (!drivers) return view;
    bool owner=false,uncertain=false,removing=false;
    while (auto object=drivers->getNextObject()) {
        auto driver=OSDynamicCast(IOService,object);
        if (!driver || !driver->metaCast("IOPCIBridge")) continue;
        if (driver->isInactive()) {removing=true;continue;}
        owner=true;
        auto nodes=driver->getChildIterator(gIOServicePlane);
        if (!nodes) {uncertain=true;continue;}
        while (auto node=nodes->getNextObject()) {
            auto pci=OSDynamicCast(IOPCIDevice,node);
            if (!pci) continue;
            if (pci->isInactive()) {removing=true;continue;}
            auto id=pci->configRead32(0);
            if (!(id&0xffff) || (id&0xffff)==0xffff || (id>>16)==0xffff) {uncertain=true;continue;}
            if (view.entry) {uncertain=true;continue;}
            view.entry=pci->getRegistryEntryID();
            view.vid=uint16_t(id);view.did=uint16_t(id>>16);
            view.revision=pci->configRead8(kIOPCIConfigRevisionID);
            auto clients=pci->getChildIterator(gIOServicePlane);
            if (clients) {
                while (auto item=clients->getNextObject()) {
                    auto client=OSDynamicCast(IOService,item);
                    if (client && !client->isInactive()) view.bound=true;
                }
                if (!clients->isValid()) view.bound=false;
                clients->release();
            }
            if (!view.entry || pci->isInactive() || pci->configRead32(0)!=id) uncertain=true;
        }
        if (!nodes->isValid() || driver->isInactive()) uncertain=true;
        nodes->release();
    }
    if (!drivers->isValid() || bridge->isInactive() || bridge->configRead16(UInt8(cap+0x12))!=view.link) uncertain=true;
    drivers->release();
    if (!uncertain) {
        if (removing) view.state=ChildState::removing;
        else if (owner) view.state=view.entry?ChildState::live:ChildState::empty;
    }
    return view;
}

bool OpenUSB4::trpHasPciChildren(USB4PortSlot *slot) {
    if (fPhoenix) return inspectBridge(slot).state!=ChildState::empty;
    if (!slot || !slot->trpBridge) {
        return false;
    }
    bool hasPciChildren = false;
    OSIterator *it1 = slot->trpBridge->getChildIterator(gIOServicePlane);
    if (it1) {
        OSObject *c1 = nullptr;
        while ((c1 = it1->getNextObject()) != nullptr && !hasPciChildren) {
            IORegistryEntry *bridgeEntry = OSDynamicCast(IORegistryEntry, c1);
            if (!bridgeEntry) {
                continue;
            }
            OSIterator *it2 = bridgeEntry->getChildIterator(gIOServicePlane);
            if (it2) {
                if (it2->getNextObject() != nullptr) {
                    hasPciChildren = true;
                }
                it2->release();
            }
        }
        it1->release();
    }
    return hasPciChildren;
}

void OpenUSB4::ensureTRPLtrEnabled() {
    if (fPhoenix) return;
    char buf[128] = "";
    size_t pos = 0;
    for (uint8_t i = 0; i < fPortCount; i++) {
        IOPCIDevice *trp = fPorts[i].trpBridge;
        if (!trp || trp->configRead16(kIOPCIConfigVendorID) == 0xffffU) {
            continue;
        }
        UInt8 pcieCapOff = 0;
        if (!trp->findPCICapability(kIOPCIPCIExpressCapability, &pcieCapOff)) {
            continue;
        }
        uint32_t devCap2 = trp->configRead32(static_cast<UInt8>(pcieCapOff + 0x24));
        uint16_t devCtl2 = trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x28));
        uint16_t afterCtl2 = devCtl2;
        if ((devCap2 & 0x0800U) && !(devCtl2 & 0x0400U)) {
            trp->configWrite16(static_cast<UInt8>(pcieCapOff + 0x28), static_cast<UInt16>(devCtl2 | 0x0400U));
            afterCtl2 = trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x28));
        }
        int n = snprintf(buf + pos, sizeof(buf) - pos, "%sslot%u:0x%04x->0x%04x",
                         (pos > 0) ? " " : "", i, devCtl2, afterCtl2);
        if (n > 0 && static_cast<size_t>(n) < sizeof(buf) - pos) {
            pos += static_cast<size_t>(n);
        }
    }
    if (pos > 0) {
        setProperty("Stage5_TRP_LTR_Init", buf);
    }
}

bool OpenUSB4::resetEmptyTRPLtr(USB4PortSlot *slot, const char *reason, bool allowD3Bounce) {
    if (fPhoenix) return false;
    // Work around Intel TCSS/iTBT Root Port (TRP0/TRP1) retaining the last downstream endpoint's
    // low-latency LTR (e.g. 204.8 us in PMC 0x1ba8) after a surprise hot-unplug, which otherwise
    // permanently blocks Lunar Lake S0ix (SLP_S0 / S0i2.1 = 0%) until reboot.
    if (!slot || !slot->trpBridge || slot->tunnelActive) {
        return false;
    }
    IOPCIDevice *trp = slot->trpBridge;
    if (trp->configRead16(kIOPCIConfigVendorID) == 0xffffU) {
        return false;
    }

    UInt8 pcieCapOff = 0;
    UInt8 pmCapOff = 0;
    (void)trp->findPCICapability(kIOPCIPCIExpressCapability, &pcieCapOff);
    (void)trp->findPCICapability(kIOPCIPowerManagementCapability, &pmCapOff);

    // Wait briefly (up to 200 ms) for IOPCIFamily to finish detaching dead child & link-down
    bool hasChildren = trpHasPciChildren(slot);
    uint16_t lnkSts = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x12)) : 0;
    for (int wait = 0; wait < 20 && (hasChildren || (lnkSts & 0x2000U)); wait++) {
        IOSleep(10);
        hasChildren = trpHasPciChildren(slot);
        lnkSts = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x12)) : 0;
    }

    uint32_t devCap2 = pcieCapOff ? trp->configRead32(static_cast<UInt8>(pcieCapOff + 0x24)) : 0;
    uint16_t devCtl2Before = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x28)) : 0;
    uint16_t pmcsrBefore = pmCapOff ? trp->configRead16(static_cast<UInt8>(pmCapOff + 4)) : 0xffffU;
    uint32_t ltrovr = trp->extendedConfigRead32(0x400);
    uint32_t ltrovr2 = trp->extendedConfigRead32(0x404);

    bool hasPs3 = false;
    OSObject *acpiProp = trp->copyProperty("acpi-device");
    IOACPIPlatformDevice *trpAcpi = OSDynamicCast(IOACPIPlatformDevice, acpiProp);
    if (trpAcpi && trpAcpi->validateObject("_PS3") == kIOReturnSuccess) {
        hasPs3 = true;
    }
    OSSafeReleaseNULL(acpiProp);

    char key[48];
    snprintf(key, sizeof(key), "Stage5_TRP_LtrReset_P%02u", slot->lane0Port);

    if (hasChildren || (lnkSts & 0x2000U)) {
        char skipBuf[192];
        snprintf(skipBuf, sizeof(skipBuf),
                 "%s skipped_busy child=%u lnk=0x%04x ctl2=0x%04x pm=0x%04x ovr=0x%08x/%08x ps3=%u",
                 reason ? reason : "?", hasChildren ? 1 : 0, lnkSts,
                 devCtl2Before, pmcsrBefore, ltrovr, ltrovr2, hasPs3 ? 1 : 0);
        setProperty(key, skipBuf);
        LOG("resetEmptyTRPLtr(P%02u): %s", slot->lane0Port, skipBuf);
        return false;
    }

    // Step 1: PCIe §6.18 LTR_EN 1 -> 0 -> 1 pulse forces an upstream "No Requirement" LTR message
    // and leaves LTR_EN = 1 (matching BIOS cold-boot state).
    bool ltrSupported = (pcieCapOff != 0 && (devCap2 & 0x0800U) != 0);
    if (ltrSupported) {
        UInt8 ctl2Off = static_cast<UInt8>(pcieCapOff + 0x28);
        if (!(devCtl2Before & 0x0400U)) {
            trp->configWrite16(ctl2Off, static_cast<UInt16>(devCtl2Before | 0x0400U));
            (void)trp->configRead16(ctl2Off);
            IODelay(100);
        }
        trp->configWrite16(ctl2Off, static_cast<UInt16>(devCtl2Before & ~0x0400U));
        (void)trp->configRead16(ctl2Off);
        IOSleep(2);
        trp->configWrite16(ctl2Off, static_cast<UInt16>(devCtl2Before | 0x0400U));
        (void)trp->configRead16(ctl2Off);
        IODelay(100);
    }

    // Step 2: Bounce empty TRP D0 -> D3hot (10 ms) -> D0 (10 ms) so the Intel Root Port PMU
    // unconditionally flushes cached downstream LTR (PMC 0x1ba8 -> req=0), while preserving all
    // PCIe bridge / hot-plug configuration registers.
    uint16_t pmcsrD3 = 0xffffU;
    uint16_t pmcsrD0 = pmcsrBefore;
    uint32_t restoredMask = 0;

    if (allowD3Bounce && pmCapOff != 0 && pmcsrBefore != 0xffffU) {
        uint16_t savedCmd     = trp->configRead16(kIOPCIConfigCommand);
        uint32_t savedBus     = trp->configRead32(0x18);
        uint16_t savedLinkCtl = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x10)) : 0;
        uint16_t savedSlotCtl = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x18)) : 0;
        uint16_t savedDevCtl2 = ltrSupported ? static_cast<uint16_t>(devCtl2Before | 0x0400U) : devCtl2Before;

        UInt8 pmcsrOff = static_cast<UInt8>(pmCapOff + 4);
        uint16_t d3Val = static_cast<uint16_t>((pmcsrBefore & ~(kPCIPMCSPowerStateMask | 0x8000U)) | kPCIPMCSPowerStateD3);
        trp->configWrite16(pmcsrOff, d3Val);
        (void)trp->configRead16(pmcsrOff);
        IOSleep(10);
        pmcsrD3 = trp->configRead16(pmcsrOff);

        uint16_t d0Val = static_cast<uint16_t>((pmcsrD3 & ~(kPCIPMCSPowerStateMask | 0x8000U)) | kPCIPMCSPowerStateD0);
        trp->configWrite16(pmcsrOff, d0Val);
        (void)trp->configRead16(pmcsrOff);
        IOSleep(10);
        pmcsrD0 = trp->configRead16(pmcsrOff);

        if (trp->configRead32(0x18) != savedBus) {
            trp->configWrite32(0x18, savedBus);
            restoredMask |= 0x01U;
        }
        if (trp->configRead16(kIOPCIConfigCommand) != savedCmd) {
            trp->configWrite16(kIOPCIConfigCommand, savedCmd);
            restoredMask |= 0x02U;
        }
        if (pcieCapOff) {
            if (trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x10)) != savedLinkCtl) {
                trp->configWrite16(static_cast<UInt8>(pcieCapOff + 0x10), savedLinkCtl);
                restoredMask |= 0x04U;
            }
            if (trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x18)) != savedSlotCtl) {
                trp->configWrite16(static_cast<UInt8>(pcieCapOff + 0x18), savedSlotCtl);
                restoredMask |= 0x08U;
            }
            if (trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x28)) != savedDevCtl2) {
                trp->configWrite16(static_cast<UInt8>(pcieCapOff + 0x28), savedDevCtl2);
                restoredMask |= 0x10U;
            }
        }
    }

    uint16_t devCtl2After = pcieCapOff ? trp->configRead16(static_cast<UInt8>(pcieCapOff + 0x28)) : 0;
    slot->ltrDirty = false;

    char diagBuf[224];
    snprintf(diagBuf, sizeof(diagBuf),
             "%s ok ctl2=0x%04x->0x%04x pm=0x%04x->0x%04x->0x%04x rst=0x%x ovr=0x%08x/%08x ps3=%u",
             reason ? reason : "?", devCtl2Before, devCtl2After,
             pmcsrBefore, pmcsrD3, pmcsrD0, restoredMask, ltrovr, ltrovr2, hasPs3 ? 1 : 0);
    setProperty(key, diagBuf);
    LOG("resetEmptyTRPLtr(P%02u): %s", slot->lane0Port, diagBuf);
    return true;
}

bool OpenUSB4::findLiveTRPChildPciId(USB4PortSlot *slot, uint16_t *outVid, uint16_t *outDid, uint8_t *outRev) {
    if (outVid) *outVid = 0;
    if (outDid) *outDid = 0;
    if (outRev) *outRev = 0;
    if (fPhoenix) {
        auto view=inspectBridge(slot);
        if (view.state!=ChildState::live || !(view.link&0x2000)) return false;
        if (outVid) *outVid=view.vid;
        if (outDid) *outDid=view.did;
        if (outRev) *outRev=view.revision;
        return true;
    }
    if (!slot || !slot->trpBridge) {
        return false;
    }
    bool found = false;
    OSIterator *it1 = slot->trpBridge->getChildIterator(gIOServicePlane);
    if (it1) {
        OSObject *c1 = nullptr;
        while ((c1 = it1->getNextObject()) != nullptr && !found) {
            IORegistryEntry *br = OSDynamicCast(IORegistryEntry, c1);
            if (!br) {
                continue;
            }
            OSIterator *it2 = br->getChildIterator(gIOServicePlane);
            if (it2) {
                OSObject *c2 = nullptr;
                while ((c2 = it2->getNextObject()) != nullptr && !found) {
                    IOPCIDevice *childPci = OSDynamicCast(IOPCIDevice, c2);
                    if (childPci && !childPci->isInactive()) {
                        uint16_t vid = childPci->configRead16(kIOPCIConfigVendorID);
                        uint16_t did = childPci->configRead16(kIOPCIConfigDeviceID);
                        uint8_t  rev = childPci->configRead8(kIOPCIConfigRevisionID);
                        if (vid != 0 && vid != 0xffffU && did!=0xffffU) {
                            if (outVid) *outVid = vid;
                            if (outDid) *outDid = did;
                            if (outRev) *outRev = rev;
                            found = true;
                        }
                    }
                }
                it2->release();
            }
        }
        it1->release();
    }
    return found;
}

void OpenUSB4::shrinkEmptyTRPSubordinate(USB4PortSlot *excludeSlot) {
    if (fPhoenix) return;
    // Work around IOPCIFamily leaving stale hardware Subordinate Bus numbers on an unplugged TRP
    // while freeing those bus numbers in software (which otherwise causes bus collisions when
    // the sibling TRP hotplugs!).
    for (uint8_t i = 0; i < fPortCount; i++) {
        USB4PortSlot *other = &fPorts[i];
        if (other == excludeSlot || other->tunnelActive || !other->trpBridge) {
            continue;
        }

        // Verify the TRP's IOPCI2PCIBridge child has no active PCI children
        bool hasPciChildren = false;
        OSIterator *it1 = other->trpBridge->getChildIterator(gIOServicePlane);
        if (it1) {
            OSObject *c1 = nullptr;
            while ((c1 = it1->getNextObject()) != nullptr) {
                IORegistryEntry *bridgeEntry = OSDynamicCast(IORegistryEntry, c1);
                if (!bridgeEntry) {
                    continue;
                }
                OSIterator *it2 = bridgeEntry->getChildIterator(gIOServicePlane);
                if (it2) {
                    if (it2->getNextObject() != nullptr) {
                        hasPciChildren = true;
                    }
                    it2->release();
                }
                if (hasPciChildren) {
                    break;
                }
            }
            it1->release();
        }
        if (hasPciChildren) {
            continue;
        }

        uint32_t busReg = other->trpBridge->configRead32(0x18);
        uint8_t sec = static_cast<uint8_t>((busReg >> 8) & 0xffU);
        uint8_t sub = static_cast<uint8_t>((busReg >> 16) & 0xffU);
        if (sec > 0 && sub > sec) {
            uint32_t newBusReg = (busReg & 0xff00ffffU) | (static_cast<uint32_t>(sec) << 16);
            other->trpBridge->configWrite32(0x18, newBusReg);

            char msg[80];
            snprintf(msg, sizeof(msg), "slot%u_P%02u: %u:%u -> %u:%u",
                     i, other->lane0Port, sec, sub, sec, sec);
            setProperty("Stage4_TRP_Shrink", msg);
            LOG("shrinkEmptyTRPSubordinate: %s", msg);
        }
    }
}

void OpenUSB4::usb4PortSetConfigured(USB4PortSlot *slot, bool configured) {
    if (!slot || slot->lane0Port == 0 || slot->usb4CapOff == 0) {
        return;
    }
    uint32_t cs19 = 0;
    if (!cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150)) {
        return;
    }
    if (configured) {
        cs19 |= USB4_PORT_CS_19_PC;
    } else {
        cs19 &= ~USB4_PORT_CS_19_PC;
    }
    (void)cfgWrite(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150);
}

bool OpenUSB4::peerPortReady(USB4PortSlot *slot) {
    if (!slot || !slot->usb4CapOff || slot->tunnelActive || fBondUncertain || fPreservedPCI || fSleeping ||
        fDeparted || fNetHeld || fDmaPath.used || pendingCleanup() || ringBlocked()) return false;
    const unsigned gen=fPortGeneration;
    usb4PortSetXDomain(slot,true);
    uint32_t cs=0;
    bool ready=cfgRead(0,kUSB4SpacePort,slot->lane0Port,slot->usb4CapOff+USB4_PORT_CS_19,1,&cs,120) &&
        cs!=~0u && (cs & USB4_PORT_CS_19_PID) && !(cs & USB4_PORT_CS_19_DPR) &&
        !fDeparted && gen==fPortGeneration && !fSleeping;
    if (!ready) setProperty("AMDDiscovery","pid-unconfirmed");
    return ready;
}

void OpenUSB4::usb4PortSetXDomain(USB4PortSlot *slot, bool configured,bool sleep) {
    // Matches Linux drivers/thunderbolt/usb4.c:usb4_set_xdomain_configured()
    if (!slot || slot->lane0Port == 0 || slot->usb4CapOff == 0) {
        return;
    }
    uint32_t cs19 = 0;
    if (fPhoenix && !configured && !fOwnPid) return;
    const auto generation=fPortGeneration;
    if (!cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, sleep?30:150,nullptr,sleep) || cs19==~0u) {
        return;
    }
    if (fPhoenix && generation!=fPortGeneration) return;
    if (configured) {
        if (cs19 & USB4_PORT_CS_19_PID) return;
        if (fPhoenix && (fDeparted || fSleeping || (cs19 & USB4_PORT_CS_19_DPR))) return;
        cs19 |= USB4_PORT_CS_19_PID;
    } else {
        cs19 &= ~USB4_PORT_CS_19_PID;
    }
    bool submitted=false;
    bool ack=cfgWrite(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, sleep?30:150,sleep,&submitted);
    if (fPhoenix && configured && submitted) fOwnPid=true;
    if ((ack || submitted) &&
        fPhoenix && !configured && cfgRead(0,kUSB4SpacePort,slot->lane0Port,slot->usb4CapOff+USB4_PORT_CS_19,1,&cs19,sleep?30:150,nullptr,sleep) &&
        !(cs19 & USB4_PORT_CS_19_PID)) fOwnPid=false;
}

bool OpenUSB4::usb4PortReset(USB4PortSlot *slot) {
    // USB4 Spec §6.9 / Linux usb4_port_reset(): assert PORT_CS_19.DPR for >=10ms to drive SBTX low
    // so any wedged downstream USB4 router (e.g. ASM2464PD across reboot/cold-boot) cleanly resets
    // and re-runs sideband initialization + link training.
    if (!slot || slot->lane0Port == 0 || slot->usb4CapOff == 0) {
        return false;
    }
    uint32_t cs19 = 0;
    if (!cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150)) {
        return false;
    }
    cs19 &= ~USB4_PORT_CS_19_PC;
    cs19 |= USB4_PORT_CS_19_DPR;
    if (!cfgWrite(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150)) {
        return false;
    }

    IOSleep(20);

    if (!cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150)) {
        return false;
    }
    cs19 &= ~USB4_PORT_CS_19_DPR;
    bool ok = cfgWrite(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 150);

    // Ensure Lane Disable (LD) is clear so the lane can train out of CLd
    if (slot->lane0CapOff != 0) {
        uint32_t lc1 = 0;
        if (cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff + USB4_LANE_ADP_CS_1, 1, &lc1, 120)) {
            if (lc1 & USB4_LANE_CS_1_LD) {
                lc1 &= ~USB4_LANE_CS_1_LD;
                (void)cfgWrite(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff + USB4_LANE_ADP_CS_1, 1, &lc1, 120);
            }
        }
    }
    return ok;
}

bool OpenUSB4::phoenixPathIO(bool write,const phoenix::Path::Entry &e,unsigned i,uint32_t *words,bool sleep) {
    auto space=i<4 ? kUSB4SpaceHops : kUSB4SpacePort;
    uint8_t count=i<4 ? 2 : 1;
    return write ? cfgWrite(e.route,space,uint8_t(e.port),uint16_t(e.offset),count,words,sleep?30:200,sleep)
                 : cfgRead(e.route,space,uint8_t(e.port),uint16_t(e.offset),count,words,sleep?30:200,nullptr,sleep);
}

bool OpenUSB4::ProtocolIO::operator()(bool write,phoenix::Reg r,uint32_t *words) {
    submitted=false;
    if (!owner->fPhoenixOwned || !owner->fRingsStarted) return false;
    return write ? owner->cfgWrite(r.route,r.space,r.port,r.off,r.count,words,sleep?30:150,sleep,&submitted)
                 : owner->cfgRead(r.route,r.space,r.port,r.off,r.count,words,sleep?30:150,nullptr,sleep);
}
void OpenUSB4::ProtocolIO::delay() { IOSleep(10); }
bool OpenUSB4::phoenixProtocolStop(bool sleep,bool departed) {
    ProtocolIO io{this,sleep};
    bool ok=fDisplay.stop(io,departed) && fProtocol.stop(io,departed);
    setProperty("AMDProtocolCleanup",ok?"acknowledged":"incomplete");
    return ok;
}

bool OpenUSB4::phoenixUndo(bool sleep,bool departed) {
    if (!releaseBranch(sleep,departed)) return false;
    bool ok=fPath.restore([this,sleep](auto... args){return phoenixPathIO(args...,sleep);},departed);
    setProperty("AMDPathCleanup",ok ? "writes-acknowledged" : "incomplete");
    return ok;
}

bool OpenUSB4::pciEvent(void *target,void *ref,IOService *service,IONotifier *) {
    auto self=static_cast<OpenUSB4 *>(target);
    if (!self || !service || !__atomic_load_n(&self->fPciWatching,__ATOMIC_ACQUIRE)) return true;
    auto provider=service->getProvider();
    auto root=provider?OSDynamicCast(IOPCIDevice,provider->getProvider()):nullptr;
    if (!root || !self->fPCIDevice || root->getBusNumber()!=0 || root->getFunctionNumber()!=1 ||
        root->getDeviceNumber()!=phoenix::rootDevice(self->fPCIDevice->getFunctionNumber())) return true;
    unsigned bit=ref==&self->fPciNotify[0]?1u:ref==&self->fPciNotify[1]?2u:4u;
    __atomic_fetch_or(&self->fPciEvent,bit,__ATOMIC_RELEASE);
    __atomic_add_fetch(&self->topology69,1u,__ATOMIC_RELEASE);
    // No configuration accesses under the IOKit matching/termination locks.
    if (!__atomic_load_n(&self->fSleeping,__ATOMIC_ACQUIRE) && self->fHotPlugTimer)
        self->fHotPlugTimer->setTimeoutMS(80);
    return true;
}

void OpenUSB4::watchPci() {
    if (!fHotPlugTimer || !fPhoenixTunnel) return;
    auto match=IOService::serviceMatching("IOPCIDevice");
    if (!match) return;
    const OSSymbol *events[]={gIOFirstPublishNotification,gIOMatchedNotification,gIOTerminatedNotification};
    unsigned count=0;
    for (unsigned i=0;i<3;i++) {
        fPciNotify[i]=IOService::addMatchingNotification(events[i],match,pciEvent,this,&fPciNotify[i]);
        if (fPciNotify[i]) ++count;
    }
    match->release();
    setProperty("AMDPCINotifications",count,32);
    __atomic_store_n(&fPciWatching,true,__ATOMIC_RELEASE);
}

void OpenUSB4::stopWatchingPci() {
    __atomic_store_n(&fPciWatching,false,__ATOMIC_RELEASE);
    for (auto &notifier:fPciNotify) {
        if (notifier) {notifier->remove();notifier=nullptr;}
    }
}

bool OpenUSB4::phoenixCheckBridge(USB4PortSlot *slot,bool rescan) {
    auto bridge=slot->trpBridge;
    slot->pciReady=false;
    if (fSleeping || !bridge || bridge->isInactive() || bridge->configRead32(0)!=0x14ef1022) {
        setProperty("AMDPCIReady",false);
        return false;
    }
    auto view=inspectBridge(slot);
    uint16_t status=view.link;
    bool link=status!=0xffff && (status&(1u<<13));
    bool child=view.state==ChildState::live && view.entry!=fPreviousEntry;
    setProperty("AMDChildState",view.state==ChildState::unknown?"unknown":view.state==ChildState::empty?"empty":
        view.state==ChildState::removing?"removing":child?"live":"previous");
    auto pref=bridge->configRead32(0x24);
    bool wide=(pref&0xf)==1;
    auto cmd=bridge->configRead16(4);
    auto highBase=wide?bridge->configRead32(0x28):0u;
    auto highLimit=wide?bridge->configRead32(0x2c):0u;
    bool validPref=(pref&15)<=1 && ((pref>>16)&15)==(pref&15) && highBase!=~0u && highLimit!=~0u;
    bool window=cmd!=0xffff && (cmd&2) && (phoenix::memoryWindow(bridge->configRead32(0x20)) ||
        (validPref && phoenix::memoryWindow(pref,highBase,highLimit)));
    if (link && rescan && (view.state==ChildState::empty || (child && !window))) {
        auto result=bridge->kernelRequestProbe(kIOPCIProbeOptionNeedsScan|kIOPCIProbeOptionDone);
        if (!fScanRetries) setProperty("AMDFirstScanResult",uint64_t(uint32_t(result)),32);
        setProperty("AMDScanResult",uint64_t(uint32_t(result)),32);
        recordStage("scan",int(result));
        // The request is asynchronous. Sample all fields together on the next tick.
    }
    setProperty("AMDLinkActive",link);
    setProperty("AMDMemoryWindow",window);
    setProperty("AMDPCIChild",child);
    bool ready=link && window && child;
    if (child) fLiveEntry=view.entry;
    slot->pciReady=ready;
    unsigned other=(fProtocol.pending()?2u:0u)|(fDisplay.pending()?4u:0u);
    setProperty("AMDActiveProtocols",uint64_t(other|(ready?1u:0u)),8);
    setProperty("AMDPCIServiceBound",ready && view.bound);
    setProperty("AMDPCIReady",ready);
    setProperty("AMDPath",ready?"pci-ready":"awaiting-enumeration");
    return ready;
}

bool OpenUSB4::routerIdentity(USB4PortSlot *slot,bool establish) {
    if (!slot || fDeparted || !slot->lane0Port) return false;
    const unsigned generation=fPortGeneration;
    uint32_t header[5]={},uid[2]={};uint8_t upstream=0;
    auto route=slot->lane0Port;
    if (!cfgRead(route,kUSB4SpaceSwitch,0,0,5,header,100,&upstream) || !upstream ||
        !header[0] || header[0]==~0u || generation!=fPortGeneration) return false;
    uint64_t identity=0;
    if (usb4VersionIsUsb4(header[4]>>24)) {
        if (!cfgRead(route,kUSB4SpaceSwitch,0,USB4_ROUTER_CS_7,2,uid,100)) return false;
        identity=(uint64_t(uid[0])<<32)|uid[1];
        if (!identity || identity==~0ULL) return false;
    }
    if (generation!=fPortGeneration || fDeparted) return false;
    if (establish) {
        fRouterModel=header[0];fRouterIdentity=identity;fIdentityGeneration=generation;fChildUp=upstream;
        return true;
    }
    bool changed=fRouterModel!=header[0] || identity!=fRouterIdentity || (fChildUp && upstream!=fChildUp);
    // TB3 CS7/8 are not a USB4 UID. A new PCI registry entry is independent
    // evidence of replacement. Never write an old remote journal on this basis.
    if (!identity && (generation!=fIdentityGeneration || fPreservedPCI)) {
        const auto pci=inspectBridge(slot);
        if (pci.state==ChildState::unknown || pci.state==ChildState::removing) return false;
        changed|=fLiveEntry && pci.entry!=fLiveEntry;
        if (!changed && !fLiveEntry && generation!=fIdentityGeneration) changed=true;
    }
    if (changed) {
        fDeparted=true;fPendingProbeMask|=1;fRebuilt=false;
        recordStage("identity-changed");return false;
    }
    fIdentityGeneration=generation;
    return true;
}

void OpenUSB4::checkEnumeration(USB4PortSlot *slot) {
    if ((fRetryPCI || fRollbackPCI) && fPciRetries>=4) {
        recordStage("pci-retries-exhausted");return;
    }
    auto retry=[&](){
        if (!fHotPlugTimer || fSleeping || fDeparted || fPciRetries>=4) return;
        fPendingProbeMask|=1;
        fHotPlugTimer->setTimeoutMS(150u<<fPciRetries++);
    };
    if (fRollbackPCI) {
        if (fSleeping || fDeparted || fPreservedPCI || slot->adoptedTunnel || !slot->trpBridge ||
            slot->trpBridge->isInactive() || inspectBridge(slot).state!=ChildState::empty ||
            !routerIdentity(slot,false)) return;
        if (!phoenixUndo()) {retry();return;}
        fRollbackPCI=false;
        unsigned mask=(fProtocol.pending()?2:0)|(fDisplay.pending()?4:0);
        slot->tunnelActive=mask!=0;slot->pciReady=false;
        setProperty("AMDActiveProtocols",uint64_t(mask),8);
        setProperty("AMDProgrammedProtocols",uint64_t(mask),8);
        if (!mask) removeDownstreamTbNode(slot);
        fScanRetries=0;
        if (!fRebuilt || fRetryPCI) {fRebuilt=true;fRetryPCI=mask!=0;retry();}
        recordStage("pci-cleaned");return;
    }
    if (fRetryPCI && !fSleeping && !fDeparted && slot->tunnelActive && !fPath.written) {
        auto plan=fPlan;
        if (!slot->trpBridge || slot->trpBridge->isInactive() || slot->adoptedTunnel || fPreservedPCI ||
            !plan.goal || plan.host>63 || plan.device>63 || plan.lane>63 || plan.up>63 || inspectBridge(slot).state!=ChildState::empty ||
            !routerIdentity(slot,false)) return;
        if (plan.generation!=fPortGeneration) {
            // A duplicate plug is recoverable only after the same USB4 UID and
            // both adapter types have been confirmed for this generation.
            unsigned gen=fPortGeneration;
            uint32_t src=0,dst=0;
            if (!fRouterIdentity || fIdentityGeneration!=gen || plan.up!=fChildUp || plan.lane!=slot->lane0Port ||
                !cfgRead(0,kUSB4SpacePort,uint8_t(plan.host),2,1,&src,100) || (src&0xffffff)!=kUSB4PortPCIeDown ||
                !cfgRead(plan.lane,kUSB4SpacePort,uint8_t(plan.device),2,1,&dst,100) || (dst&0xffffff)!=kUSB4PortPCIeUp ||
                gen!=fPortGeneration || fDeparted) {recordStage("pci-plan-stale");return;}
            plan.generation=gen;fPlan=plan;
        }
        auto credits=[&](unsigned route,unsigned port){
            uint32_t cs=0;
            if (!cfgRead(route,kUSB4SpacePort,uint8_t(port),4,1,&cs,150) || cs==~0u) return 0u;
            unsigned n=phoenix::available(cs,plan.reserved);
            return n<USB4_MIN_PCIE_CREDITS?0u:n<plan.goal?n:plan.goal;
        };
        unsigned a=credits(0,plan.lane),b=credits(plan.lane,plan.up);
        if (fDeparted || plan.generation!=fPortGeneration || fSleeping) return;
        if (!a || !b) {retry();return;}
        if (inspectBridge(slot).state!=ChildState::empty || !routerIdentity(slot,false) || plan.generation!=fPortGeneration) return;
        if (!fPath.activate([this](auto... args){return phoenixPathIO(args...);},plan.lane,plan.host,plan.hc,
                            plan.uc,plan.up,plan.device,plan.dc,a,b,true)) {
            if (fPath.written) fRollbackPCI=!phoenixUndo(false,fDeparted);
            recordStage("pci-rebuild-failed");retry();return;
        }
        fRetryPCI=false;fPciRetries=0;
        setProperty("AMDProgrammedProtocols",uint64_t(1|(fProtocol.pending()?2:0)|(fDisplay.pending()?4:0)),8);
        recordStage("pci-rebuilt");
    }
    if (fSleeping || fDeparted || (!fPath.written && !slot->adoptedTunnel) || !slot->tunnelActive) return;
    bool wasReady=slot->pciReady;
    if (phoenixCheckBridge(slot,fScanRetries<6)) {
        if (!wasReady) recordStage("pci-ready");
        fScanRetries=0;return;
    }
    if (fScanRetries<6 && fHotPlugTimer) {
        ++fScanRetries;
        fPendingProbeMask|=1;
        fHotPlugTimer->setTimeoutMS(300);
    } else if (!slot->adoptedTunnel && !fPreservedPCI && slot->trpBridge && !slot->trpBridge->isInactive() && !trpHasPciChildren(slot) &&
               !findLiveTRPChildPciId(slot,nullptr,nullptr,nullptr)) {
        // Roll back only our own PCIe path. USB3/DP can share this lane.
        if (!routerIdentity(slot,false)) {
            recordStage("rollback-identity-unknown");
            if (fDeparted && fHotPlugTimer) fHotPlugTimer->setTimeoutMS(100);
            return;
        }
        bool clean=phoenixUndo();
        if (!clean) {
            setProperty("AMDPath","cleanup-pending");
            fRollbackPCI=true;
            if (fHotPlugTimer) {fPendingProbeMask|=1;fHotPlugTimer->setTimeoutMS(500);}
            return;
        }
        unsigned remaining=(fProtocol.pending()?2:0)|(fDisplay.pending()?4:0);
        slot->tunnelActive=remaining!=0;
        if (!remaining) removeDownstreamTbNode(slot);
        setProperty("AMDActiveProtocols",uint64_t(remaining),8);
        setProperty("AMDProgrammedProtocols",uint64_t(remaining),8);
        setProperty("AMDPath","enumeration-timeout");
        fScanRetries=0;
        if (!fRebuilt && fHotPlugTimer && !fDeparted && !fSleeping) {
            fRetryPCI=remaining!=0;
            fRebuilt=true;
            fPendingProbeMask|=1;
            fHotPlugTimer->setTimeoutMS(1000);
        }
    }
}

// Physical lane events only. Sleep and service stop still use teardown directly.
void OpenUSB4::unplugTunnel(USB4PortSlot *slot) {
    if(fPhoenix && fWakeReconcile && (fPreservedPCI || occupied78)){recordStage("wake-unplug-deferred");return;}
    if (fPhoenix) fDeparted=true;
    tearDownDownstreamPCIe(slot);
    if (!fPhoenix || fSleeping || !fPhoenixOwned || slot!=&fPorts[0]) return;
    auto bridge=slot->trpBridge;
    if (!bridge || bridge->isInactive()) return;
    removeProperty("AMDUnplugScanResult");
    auto view=inspectBridge(slot);
    const bool children=view.state==ChildState::live || view.state==ChildState::removing;
    fAwaitRemoval=view.state!=ChildState::empty;
    fPreviousEntry=fLiveEntry?fLiveEntry:view.entry;
    fLiveEntry=0;
    setProperty("AMDUnplugChildren",children);
    if (!phoenix::rescanOffline(bridge->configRead32(0),view.link,children,fSleeping)) return;
    // Let IOPCIFamily reconcile the offline tree. Never eject the root or NHI.
    auto result=bridge->kernelRequestProbe(kIOPCIProbeOptionNeedsScan|kIOPCIProbeOptionDone);
    setProperty("AMDUnplugScanResult",uint64_t(uint32_t(result)),32);
}

void OpenUSB4::tearDownDownstreamPCIe(USB4PortSlot *slot,bool sleep) {
    if (!slot || (!slot->tunnelActive && !(fPhoenix && pendingCleanup()))) {
        return;
    }
    if (fPhoenix) {
        // Never zero firmware-owned adapters or hops without a saved image.
        bool clean=phoenixUndo(sleep,fDeparted) && phoenixProtocolStop(sleep,fDeparted);
        fPreservedPCI=false;
        fDromAttempted=false;
        fChildLimit=fChildUp=0;fPlan={};fRetryPCI=fRollbackPCI=false;fPciRetries=0;
        fReplyPort[1]=fReplyPort[2]=0;fReplyRoute2=0;
        slot->adoptedTunnel=false;
        slot->pciReady=false;
        setProperty("AMDPCIServiceBound",false);
        fScanRetries=0;
        setProperty("AMDPCIReady",false);
        setProperty("AMDActiveProtocols",uint64_t(0),8);
        setProperty("AMDProgrammedProtocols",uint64_t(0),8);
        slot->tunnelActive=false;
        removeDownstreamTbNode(slot);
        setProperty("AMDPath",clean?"inactive":"cleanup-pending");
        removeProperty("AMDPCIChild");removeProperty("AMDLinkActive");removeProperty("AMDMemoryWindow");
        return;
    }
    if (slot->hostPciePort && slot->hostPcieCapOff) {
        uint32_t zero = 0;
        (void)cfgWrite(0, kUSB4SpacePort, slot->hostPciePort,
                       slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &zero, 150);
        (void)deactivateHop(0, slot->hostPciePort, USB4_PCI_HOPID);
    }
    if (slot->lane0Port) {
        (void)deactivateHop(0, slot->lane0Port, USB4_PCI_HOPID);
    }
    usb4PortSetConfigured(slot, false);
    slot->tunnelActive = false;
    removeDownstreamTbNode(slot);
    (void)resetEmptyTRPLtr(slot, "unplug", true);

    char key[40];
    snprintf(key, sizeof(key), "Stage4_PCIe_P%02u", slot->lane0Port);
    setProperty(key, "torn_down_unplug");
    LOG("tearDownDownstreamPCIe: Port %02u PCIe tunnel torn down", slot->lane0Port);
}

static void detachAndReleaseTbNode(IOService *node, IOService *parent,
                                   bool doTerminate = true) {
    if (!node) {
        return;
    }
    // Calling terminate() synchronously while our own provider is being
    // removed can deadlock the PCI hotplug teardown chain (IOService::stop()
    // runs under IOPCIFamily's termination lock). Detaching is sufficient on
    // the device-removal path: IOKit cascades termination of attached clients.
    if (doTerminate) {
        node->terminate(kIOServiceRequired);
    }
    if (parent) {
        node->detach(parent);
    }
    node->release();
}

uint64_t OpenUSB4::readRouterUID(uint64_t route, uint16_t vid, uint16_t did, bool allowCfgRead) {
    if (allowCfgRead) {
        uint32_t dw[2] = {0, 0};
        if (cfgRead(route, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_7, 2, dw, 150)) {
            // USB4 ROUTER_CS_7 = UID High (contains Vendor OUI), ROUTER_CS_8 = UID Low
            uint64_t uid = (static_cast<uint64_t>(dw[0]) << 32) | dw[1];
            if (uid != 0 && uid != 0xffffffffffffffffULL) {
                return uid;
            }
        }
    }
    if (route == 0 && fPCIDevice) {
        if (fPhoenix) return (uint64_t(vid)<<48) | (uint64_t(did)<<32) | fPCIDevice->getFunctionNumber();
        if (!fIsDiscrete) {
            uint32_t c10 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_10);
            uint32_t c11 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_11);
            uint64_t uid = (static_cast<uint64_t>(c11) << 32) | c10;
            if (uid != 0 && uid != 0xffffffffffffffffULL) {
                return uid;
            }
        }
        return (static_cast<uint64_t>(vid) << 48) | (static_cast<uint64_t>(did) << 32);
    }
    return (static_cast<uint64_t>(vid) << 48)
         | (static_cast<uint64_t>(did) << 32)
         | 0x00010000ULL
         | (route & 0xffffULL);
}

void OpenUSB4::readLaneLinkCaps(uint64_t route, uint8_t port, uint8_t capOff,
                               uint32_t *supSpeed, uint32_t *supWidth,
                               uint32_t *curSpeed, uint32_t *curWidth) {
    if (supSpeed && !fPhoenix) *supSpeed = 0x0cU; // Gen2 + Gen3 (up to 20 Gb/s/lane)
    if (supWidth && !fPhoenix) *supWidth = 0x03U; // x1 + x2
    if (curSpeed) *curSpeed = 0;
    if (curWidth) *curWidth = 0;

    if (port == 0 || capOff == 0) {
        return;
    }
    uint32_t lc[2] = {0, 0};
    if (!cfgRead(route, kUSB4SpacePort, port, capOff, 2, lc, 150) || lc[0]==~0u || lc[1]==~0u) {
        return;
    }
    uint32_t sSpd = (lc[0] >> 16) & 0xfU;
    uint32_t sWid = (lc[0] >> 20) & 0x3fU;
    uint32_t cSpd = (lc[1] >> 16) & 0xfU;
    uint32_t cWid = (lc[1] >> 20) & 0x3fU;
    uint32_t st   = (lc[1] >> 26) & 0xfU;

    if (supSpeed && sSpd != 0) *supSpeed = sSpd;
    if (supWidth && sWid != 0) *supWidth = sWid;
    if (st == 2U) { // CL0 active link
        if (curSpeed) *curSpeed = cSpd;
        if (curWidth) *curWidth = cWid;
    }
}

void OpenUSB4::bumpTbGeneration() {
    fTbGeneration++;
    if (fTbController) {
        fTbController->setProperty("Generation", static_cast<unsigned long long>(fTbGeneration), 32);
    }
    if (fTbRootSwitch) {
        fTbRootSwitch->setProperty("Generation", static_cast<unsigned long long>(fTbGeneration), 32);
    }
}

void OpenUSB4::publishHostTbTopology(uint16_t vid, uint16_t did, uint8_t rev,
                                    uint8_t upPort, uint8_t hrVer) {
    uint64_t hostUid = readRouterUID(0, vid, did);
    if (fDomainUuid[0] == '\0') {
        snprintf(fDomainUuid, sizeof(fDomainUuid),
                 "%08X-%04X-4%03X-8%03X-%04X%08X",
                 static_cast<unsigned int>((hostUid >> 32) & 0xffffffffU),
                 static_cast<unsigned int>(vid),
                 static_cast<unsigned int>(did & 0x0fffU),
                 static_cast<unsigned int>((hostUid >> 16) & 0x0fffU),
                 static_cast<unsigned int>(hostUid & 0xffffU),
                 static_cast<unsigned int>(0x4f553430U)); // "OU40"
    }

    fTbController = OSTypeAlloc(IOThunderboltController);
    if (!fTbController || !fTbController->init()) {
        OSSafeReleaseNULL(fTbController);
        return;
    }
    fTbController->setName("IOThunderboltController");
    if (!fTbController->attach(this)) {
        OSSafeReleaseNULL(fTbController);
        return;
    }
    fTbController->setProperty("Domain UUID", fDomainUuid);
    tbSetPowerStateProperty(fTbController, 0);

    // SPThunderboltBus walks up 2 parents from Root Switch (RootSwitch -> Controller -> OpenUSB4)
    // and looks for child IOThunderboltLocalNode to read "Domain UUID".
    // Do NOT call registerService() on IOThunderboltLocalNode so AppleThunderboltIP/EDM never match it.
    fTbLocalNode = OSTypeAlloc(IOThunderboltLocalNode);
    if (fTbLocalNode && fTbLocalNode->init() && fTbLocalNode->attach(this)) {
        fTbLocalNode->setName("IOThunderboltLocalNode");
        fTbLocalNode->setProperty("Domain UUID", fDomainUuid);
    } else {
        OSSafeReleaseNULL(fTbLocalNode);
    }

    fTbRootSwitch = OSTypeAlloc(IOThunderboltSwitchUSB4);
    if (!fTbRootSwitch || !fTbRootSwitch->init() || !fTbRootSwitch->attach(fTbController)) {
        OSSafeReleaseNULL(fTbRootSwitch);
        fTbController->registerService();
        return;
    }
    fTbRootSwitch->setName("IOThunderboltSwitchUSB4");
    uint32_t reportVer = usb4VersionIsUsb4(hrVer) ? 0x20U : 0x03U;
    tbSetSwitchProperties(fTbRootSwitch, 0, 0, hostUid, vid, did, rev,
                          reportVer, upPort,
                          tbLookupVendorName(vid), tbLookupModelName(vid, did));
    fTbRootSwitch->setProperty("Domain UUID", fDomainUuid);

    for (uint8_t i = 0; i < fPortCount; i++) {
        USB4PortSlot *slot = &fPorts[i];
        slot->receptacleId = static_cast<uint8_t>(fPhoenix ? fPCIDevice->getFunctionNumber()-4 : i+1);

        uint32_t curSpd0 = 0, curW0 = 0;
        readLaneLinkCaps(0, slot->lane0Port, slot->lane0CapOff,
                         &slot->lane0SupSpeed, &slot->lane0SupWidth, &curSpd0, &curW0);
        uint32_t curSpd1 = 0, curW1 = 0;
        if (slot->lane1Port > 0 && slot->lane1CapOff > 0) {
            readLaneLinkCaps(0, slot->lane1Port, slot->lane1CapOff,
                             &slot->lane1SupSpeed, &slot->lane1SupWidth, &curSpd1, &curW1);
        }

        // Publish 1 clean IOThunderboltPort per physical USB-C Receptacle (avoids duplicate Port rows)
        IOThunderboltPort *p0 = OSTypeAlloc(IOThunderboltPort);
        if (p0 && p0->init() && p0->attach(fTbRootSwitch)) {
            char pname[24];
            snprintf(pname, sizeof(pname), "IOThunderboltPort@%u", slot->lane0Port);
            p0->setName(pname);
            tbSetPortLinkProperties(p0, slot->lane0Port, 0, slot->receptacleId,
                                    slot->lane0SupSpeed, slot->lane0SupWidth,
                                    fIcmMode ? curSpd0 : 0, fIcmMode ? curW0 : 0,
                                    (fIcmOps == kUSB4IcmOpsAlpineRidge) ? 0x08U : 0);
            slot->hostLane0Node = p0;
        } else {
            OSSafeReleaseNULL(p0);
        }
    }

    bumpTbGeneration();
    fTbRootSwitch->registerService();
    fTbController->registerService();
    setProperty("Stage6_TBReport", "published");
    LOG("Stage 6: Published native IOThunderboltController/SwitchUSB4/Ports (ports=%u, uuid=%s)",
        fPortCount, fDomainUuid);
}

void OpenUSB4::publishDownstreamTbNode(USB4PortSlot *slot, uint64_t dsRoute,
                                      uint16_t dsVid, uint16_t dsDid, uint8_t dsRev,
                                      uint8_t dsVer, uint8_t dsUpPort, uint8_t dsLane0Cap,
                                      uint8_t dsLane1Port, uint8_t dsLane1Cap,
                                      const char *customVendor, const char *customModel,
                                      uint64_t customUid) {
    if (!slot || !slot->hostLane0Node) {
        return;
    }
    removeDownstreamTbNode(slot);

    // Refresh live Host Lane 0 speed & width (after lane bonding!)
    uint32_t hSpd0 = 0, hW0 = 0, hSupSpd0 = slot->lane0SupSpeed, hSupW0 = slot->lane0SupWidth;
    readLaneLinkCaps(0, slot->lane0Port, slot->lane0CapOff, &hSupSpd0, &hSupW0, &hSpd0, &hW0);
    if (!fPhoenix && !hSpd0) hSpd0 = 0x04U;
    if (!fPhoenix && !hW0) hW0 = 0x01U;
    // Reflect actual negotiated speed/width on the active port
    tbSetPortLinkProperties(slot->hostLane0Node, slot->lane0Port, 0, slot->receptacleId,
                            hSupSpd0, hSupW0, hSpd0, hW0,
                            (fIcmOps == kUSB4IcmOpsAlpineRidge) ? 0x08U : 0);

    // Read Downstream Lane 0 capabilities & live speed/width
    uint32_t dsSupSpd0 = 0, dsSupW0 = 0, dsCurSpd0 = hSpd0, dsCurW0 = hW0;
    readLaneLinkCaps(dsRoute, dsUpPort, dsLane0Cap, &dsSupSpd0, &dsSupW0, &dsCurSpd0, &dsCurW0);
    if (dsCurSpd0 == 0) dsCurSpd0 = hSpd0;
    if (dsCurW0 == 0)   dsCurW0   = hW0;
    (void)dsLane1Port;
    (void)dsLane1Cap;

    // SPThunderboltReporter expects:
    //   Host IOThunderboltPort -> child IOThunderboltPort (upstream link) -> child IOThunderboltSwitchUSB4 (Depth=1)
    IOThunderboltPort *linkPort = OSTypeAlloc(IOThunderboltPort);
    if (!linkPort || !linkPort->init() || !linkPort->attach(slot->hostLane0Node)) {
        OSSafeReleaseNULL(linkPort);
        return;
    }
    char lpName[32];
    snprintf(lpName, sizeof(lpName), "IOThunderboltPort@%u", dsUpPort);
    linkPort->setName(lpName);
    tbSetPortLinkProperties(linkPort, dsUpPort, 0, 1,
                            dsSupSpd0, dsSupW0, dsCurSpd0, dsCurW0);
    slot->dsLinkPortNode = linkPort;

    uint32_t mode=0;
    const bool tcm=fPhoenix && slot->usb4CapOff && cfgRead(0,kUSB4SpacePort,slot->lane0Port,
        slot->usb4CapOff+USB4_PORT_CS_18,1,&mode,100) && mode!=~0u && (mode&USB4_PORT_CS_18_TCM);
    const bool isUsb4 = usb4VersionIsUsb4(dsVer) && !tcm;
    if (fPhoenix) setProperty("AMDReportedProtocol",isUsb4?"USB4":"TB3");
    IOThunderboltSwitch *dsSw = isUsb4
        ? static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchUSB4))
        : static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchType4));
    if (!dsSw || !dsSw->init() || !dsSw->attach(linkPort)) {
        OSSafeReleaseNULL(dsSw);
        removeDownstreamTbNode(slot);
        return;
    }
    const char *vName = (customVendor && customVendor[0] != '\0')
                        ? customVendor : tbLookupVendorName(dsVid);
    const char *mName = (customModel && customModel[0] != '\0')
                        ? customModel : tbLookupModelName(dsVid, dsDid);
    uint64_t dsUid = (customUid != 0)
                     ? customUid
                     : readRouterUID(dsRoute, dsVid, dsDid, (dsLane0Cap != 0 && isUsb4));
    uint32_t dsReportVer = isUsb4 ? 0x20U : 0x03U;

    dsSw->setName(isUsb4 ? "IOThunderboltSwitchUSB4" : "IOThunderboltSwitchType4");
    tbSetSwitchProperties(dsSw, 1, dsRoute, dsUid, dsVid, dsDid, dsRev,
                          dsReportVer, dsUpPort, vName, mName);
    if (fPhoenix && !dsVid && !dsDid && fXdUp) {
        // A host has no downstream switch header. Identity comes from XDP.
        const char *keys[]={"Vendor ID","Device Vendor ID","Device ID","Device Model ID",
                                "Device Model Revision","Device Vendor Name"};
        for (auto key:keys) dsSw->removeProperty(key);
    }
    slot->dsSwitchNode = dsSw;

    bumpTbGeneration();
    LOG("Stage 6: Published downstream %s %s on Receptacle %u (route=0x%llx uid=0x%llx spd=0x%x w=0x%x)",
        vName, mName, slot->receptacleId, (unsigned long long)dsRoute,
        (unsigned long long)dsUid, dsCurSpd0, dsCurW0);
}

// Publish or update a Depth 1 downstream Thunderbolt/USB4 node in System Information
// using ICM event metadata (zero bus I/O, never blocks, never writes hardware registers).
void OpenUSB4::publishIcmDownstreamTbNode(USB4PortSlot *slot) {
    if (!slot || !slot->icmDsConnected || !slot->hostLane0Node) {
        return;
    }
    const uint32_t maxSupSpd = (fIcmOps == kUSB4IcmOpsAlpineRidge) ? 0x08U : 0;
    uint32_t curSpd = slot->icmDsCurSpeed ? slot->icmDsCurSpeed : ((maxSupSpd != 0) ? maxSupSpd : 0x04U);
    uint32_t curW   = slot->icmDsCurWidth ? slot->icmDsCurWidth : 0x01U;
    uint8_t  upPort = slot->icmDsUpPort   ? slot->icmDsUpPort   : 1U;

    tbSetPortLinkProperties(slot->hostLane0Node, slot->lane0Port, 0, slot->receptacleId,
                            curSpd, curW, curSpd, curW, maxSupSpd);

    if (!slot->dsLinkPortNode) {
        IOThunderboltPort *linkPort = OSTypeAlloc(IOThunderboltPort);
        if (!linkPort || !linkPort->init() || !linkPort->attach(slot->hostLane0Node)) {
            OSSafeReleaseNULL(linkPort);
            return;
        }
        char lpName[32];
        snprintf(lpName, sizeof(lpName), "IOThunderboltPort@%u", upPort);
        linkPort->setName(lpName);
        slot->dsLinkPortNode = linkPort;
    }
    tbSetPortLinkProperties(slot->dsLinkPortNode, upPort, 0, 1,
                            curSpd, curW, curSpd, curW, maxSupSpd);

    const bool isUsb4 = usb4VersionIsUsb4(slot->icmDsVer);
    if (slot->dsSwitchNode) {
        bool curIsUsb4 = (OSDynamicCast(IOThunderboltSwitchUSB4, slot->dsSwitchNode) != nullptr);
        if (curIsUsb4 != isUsb4) {
            removeDownstream2TbNode(slot);
            detachAndReleaseTbNode(slot->dsSwitchNode, slot->dsLinkPortNode);
            slot->dsSwitchNode = nullptr;
        }
    }
    if (!slot->dsSwitchNode) {
        IOThunderboltSwitch *dsSw = isUsb4
            ? static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchUSB4))
            : static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchType4));
        if (!dsSw || !dsSw->init() || !dsSw->attach(slot->dsLinkPortNode)) {
            OSSafeReleaseNULL(dsSw);
            removeDownstreamTbNode(slot);
            return;
        }
        dsSw->setName(isUsb4 ? "IOThunderboltSwitchUSB4" : "IOThunderboltSwitchType4");
        slot->dsSwitchNode = dsSw;
    }

    const char *vName = (slot->icmDsVendorName[0] != '\0')
                        ? slot->icmDsVendorName
                        : tbLookupVendorName(slot->icmDsVid);
    const char *mName = (slot->icmDsModelName[0] != '\0')
                        ? slot->icmDsModelName
                        : tbLookupModelName(slot->icmDsVid, slot->icmDsDid);
    uint32_t dsReportVer = isUsb4 ? 0x20U : 0x03U;

    tbSetSwitchProperties(slot->dsSwitchNode, 1, slot->icmDsRoute, slot->icmDsUid,
                          slot->icmDsVid, slot->icmDsDid, slot->icmDsRev,
                          dsReportVer, upPort, vName, mName);

    bumpTbGeneration();
    LOG("Stage 6 (ICM): Published downstream %s %s on Receptacle %u (route=0x%llx vid=0x%04x did=0x%04x uid=0x%llx spd=0x%x w=0x%x)",
        vName, mName, slot->receptacleId, (unsigned long long)slot->icmDsRoute,
        slot->icmDsVid, slot->icmDsDid, (unsigned long long)slot->icmDsUid,
        curSpd, curW);
}

// Deferred read-only enrichment for ICM downstream devices on the workloop timer.
// Attempts safe short-timeout cfgRead() for VID/DID/UID/live link speed; gracefully
// preserves event-derived metadata if downstream config reads are unavailable.
void OpenUSB4::enrichIcmDownstreamTbNode(USB4PortSlot *slot) {
    if (!slot || !slot->icmDsConnected || slot->icmDsRoute == 0 || !slot->hostLane0Node ||
        fIcmOps == kUSB4IcmOpsAlpineRidge) {
        return;
    }
    uint32_t dsSw[5] = {0};
    uint8_t dsUpPort = 0;
    bool swReadOk = cfgRead(slot->icmDsRoute, kUSB4SpaceSwitch, 0, 0, 5, dsSw, 120, &dsUpPort);
    if (swReadOk) {
        uint16_t vid = static_cast<uint16_t>(dsSw[0] & 0xffffU);
        uint16_t did = static_cast<uint16_t>((dsSw[0] >> 16) & 0xffffU);
        uint8_t  rev = static_cast<uint8_t>((dsSw[1] >> 24) & 0xffU);
        uint8_t  ver = static_cast<uint8_t>((dsSw[4] >> 24) & 0xffU);
        if (vid != 0 && vid != 0xffffU) {
            // For TB3 routers (ver < 0x10), ROUTER_CS_0 holds Intel silicon IDs
            // (e.g. 0x8086:0x15D3) rather than product Vendor/Model IDs; preserve
            // the real DROM VSS IDs already delivered by ICM_EVENT_DEVICE_CONNECTED.
            if (!slot->icmDsHasEventIds || usb4VersionIsUsb4(ver)) {
                slot->icmDsVid = vid;
                slot->icmDsDid = did;
            }
            slot->icmDsRev = rev;
            slot->icmDsVer = ver;
            if (dsUpPort != 0) {
                slot->icmDsUpPort = dsUpPort;
            } else {
                uint8_t cfgUp = static_cast<uint8_t>((dsSw[1] >> 8) & 0x3fU);
                if (cfgUp != 0) {
                    slot->icmDsUpPort = cfgUp;
                }
            }
        }
        // Only USB4 routers (ver >= 0x10) expose a 64-bit UID in ROUTER_CS_7..8;
        // on TB3 routers those registers do not hold the UID (keep ep_uuid UID).
        if (usb4VersionIsUsb4(slot->icmDsVer)) {
            uint32_t uidDw[2] = {0, 0};
            if (cfgRead(slot->icmDsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_7, 2, uidDw, 120)) {
                uint64_t uid = (static_cast<uint64_t>(uidDw[0]) << 32) | uidDw[1];
                if (uid != 0 && uid != 0xffffffffffffffffULL) {
                    slot->icmDsUid = uid;
                }
            }
        }
        if (fIcmProtoVersion >= 3 && usb4VersionIsUsb4(slot->icmDsVer)) {
            USB4RouterProbe dromProbe;
            bzero(&dromProbe, sizeof(dromProbe));
            dromProbe.ver = slot->icmDsVer;
            readRouterDromICM(slot->icmDsRoute, &dromProbe);
            if (dromProbe.dromVendorId != 0) {
                slot->icmDsVid = dromProbe.dromVendorId;
                slot->icmDsDid = dromProbe.dromModelId;
            }
            if (dromProbe.hasDromRev) {
                slot->icmDsRev = dromProbe.dromModelRev;
            }
            if (dromProbe.vendorName[0] != '\0') {
                snprintf(slot->icmDsVendorName, sizeof(slot->icmDsVendorName), "%s", dromProbe.vendorName);
            }
            if (dromProbe.modelName[0] != '\0') {
                snprintf(slot->icmDsModelName, sizeof(slot->icmDsModelName), "%s", dromProbe.modelName);
            }
        }
    }

    // Read-only refresh of live Host Router Lane 0 negotiated speed & width
    uint32_t hSupSpd = slot->lane0SupSpeed, hSupW = slot->lane0SupWidth;
    uint32_t hCurSpd = 0, hCurW = 0;
    readLaneLinkCaps(0, slot->lane0Port, slot->lane0CapOff,
                     &hSupSpd, &hSupW, &hCurSpd, &hCurW);
    if (hCurSpd != 0) {
        slot->icmDsCurSpeed = hCurSpd;
    }
    if (hCurW != 0) {
        slot->icmDsCurWidth = hCurW;
    }

    char key[48], diag[128];
    snprintf(key, sizeof(key), "Stage6_ICM_DS_P%02u", slot->lane0Port);
    snprintf(diag, sizeof(diag), "cfg=%s vid=0x%04x did=0x%04x rev=0x%02x ver=0x%02x spd=0x%x w=0x%x",
             swReadOk ? "ok" : "fallback",
             slot->icmDsVid, slot->icmDsDid, slot->icmDsRev, slot->icmDsVer,
             slot->icmDsCurSpeed, slot->icmDsCurWidth);
    setProperty(key, diag);

    publishIcmDownstreamTbNode(slot);
}

void OpenUSB4::removeDownstreamTbNode(USB4PortSlot *slot, bool skipTerminate) {
    if (!slot) {
        return;
    }
    bool hadDs = (slot->dsLinkPortNode != nullptr || slot->dsSwitchNode != nullptr);
    bool term = !skipTerminate;

    removeDownstream2TbNode(slot, skipTerminate);

    if (slot->dsSwPort1Node) {
        detachAndReleaseTbNode(slot->dsSwPort1Node, slot->dsSwitchNode, term);
        slot->dsSwPort1Node = nullptr;
    }
    if (slot->dsSwPort0Node) {
        detachAndReleaseTbNode(slot->dsSwPort0Node, slot->dsSwitchNode, term);
        slot->dsSwPort0Node = nullptr;
    }
    if (slot->dsSwitchNode) {
        detachAndReleaseTbNode(slot->dsSwitchNode, slot->dsLinkPortNode, term);
        slot->dsSwitchNode = nullptr;
    }
    if (slot->dsLinkPortNode) {
        detachAndReleaseTbNode(slot->dsLinkPortNode, slot->hostLane0Node, term);
        slot->dsLinkPortNode = nullptr;
    }

    // Reset Host Lane 0 back to full supported capability when disconnected
    if (slot->hostLane0Node) {
        tbSetPortLinkProperties(slot->hostLane0Node, slot->lane0Port, 0, slot->receptacleId,
                                slot->lane0SupSpeed, slot->lane0SupWidth, 0, 0,
                                (fIcmOps == kUSB4IcmOpsAlpineRidge) ? 0x08U : 0);
    }
    if (hadDs) {
        bumpTbGeneration();
    }
}

void OpenUSB4::removeDownstream2TbNode(USB4PortSlot *slot, bool skipTerminate) {
    if (!slot) {
        return;
    }
    bool had = (slot->ds2SwitchNode || slot->ds2LinkPortNode || slot->ds2DownPortNode);
    bool term = !skipTerminate;
    if (slot->ds2SwitchNode) {
        detachAndReleaseTbNode(slot->ds2SwitchNode, slot->ds2LinkPortNode, term);
        slot->ds2SwitchNode = nullptr;
    }
    if (slot->ds2LinkPortNode) {
        detachAndReleaseTbNode(slot->ds2LinkPortNode, slot->ds2DownPortNode, term);
        slot->ds2LinkPortNode = nullptr;
    }
    if (slot->ds2DownPortNode) {
        detachAndReleaseTbNode(slot->ds2DownPortNode, slot->dsSwitchNode, term);
        slot->ds2DownPortNode = nullptr;
    }
    slot->ds2Route = 0;
    slot->ds2Port = 0;
    if (had) {
        bumpTbGeneration();
    }
}

// ---------------------------------------------------------------------------
// Read-only USB4 DROM reader via ICM_USB4_SWITCH_OP (proto >= 3) &
// Depth-1 / Depth-2 downstream router reporting for discrete firmware-ICM
// controllers (e.g. Maple Ridge). Never writes router/port state.
// Alpine Ridge (Thunderbolt 3) does not support ICM_USB4_SWITCH_OP (0x20)
// and is explicitly guarded out below.
// ---------------------------------------------------------------------------
bool OpenUSB4::icmUsb4DromReadBlock(uint64_t route, uint32_t dwAddr, uint32_t dwords, uint8_t *outBuf) {
    if (fPhoenix) {
        if (!outBuf || !fPhoenixOwned || !fRouterIdentity || fPortCount!=1 || route!=fPorts[0].lane0Port ||
            fPreservedPCI || fPorts[0].adoptedTunnel || fXdUp || fDmaPath.used || !dwords || dwords>16 || dwAddr>128-dwords) return false;
        const unsigned generation=fIdentityGeneration;
        auto current=[&]{return generation==fPortGeneration && !fSleeping && !fDeparted && !ringBlocked();};
        uint32_t op=0,data[16]={};
        if (!current() || !cfgRead(route,kUSB4SpaceSwitch,0,26,1,&op,50) || (op>>31)) return false;
        // USB4 native DROM_READ. CS25/26 are operation registers, never NVM writes.
        const uint32_t metadata=(dwAddr<<USB4_DROM_ADDRESS_SHIFT)|(dwords<<USB4_DROM_SIZE_SHIFT);
        op=(1u<<31)|USB4_SWITCH_OP_DROM_READ;
        if (!current() || !cfgWrite(route,kUSB4SpaceSwitch,0,25,1,&metadata,50) || !current() ||
            !cfgWrite(route,kUSB4SpaceSwitch,0,26,1,&op,50)) return false;
        for (unsigned n=0;n<20;n++) {
            if (!current() || !cfgRead(route,kUSB4SpaceSwitch,0,26,1,&op,50) || op==~0u) return false;
            if (!(op>>31)) {
                if ((op&0x7f00ffffu)!=USB4_SWITCH_OP_DROM_READ || !current() ||
                    !cfgRead(route,kUSB4SpaceSwitch,0,9,uint8_t(dwords),data,50) || !current()) return false;
                memcpy(outBuf,data,dwords*4);return true;
            }
            IOSleep(1);
        }
        return false;
    }
    if (!fIcmMode || fIcmOps == kUSB4IcmOpsAlpineRidge ||
        fIcmProtoVersion < 3 || !outBuf || dwords == 0 || dwords > 16) {
        return false;
    }
    // struct icm_usb4_switch_op (84 bytes):
    //   hdr[4], route_hi[4], route_lo[4], metadata[4], opcode[2], data_len_valid[2], data[64]
    uint8_t req[84];
    bzero(req, sizeof(req));
    req[0] = USB4_ICM_USB4_SWITCH_OP;
    uint32_t routeHi = static_cast<uint32_t>((route >> 32) & 0xffffffffULL);
    uint32_t routeLo = static_cast<uint32_t>(route & 0xffffffffULL);
    uint32_t metadata = ((dwords << USB4_DROM_SIZE_SHIFT) & USB4_DROM_SIZE_MASK)
                      | ((dwAddr << USB4_DROM_ADDRESS_SHIFT) & USB4_DROM_ADDRESS_MASK);
    uint16_t opcode = USB4_SWITCH_OP_DROM_READ;
    memcpy(req + 4,  &routeHi, 4);
    memcpy(req + 8,  &routeLo, 4);
    memcpy(req + 12, &metadata, 4);
    memcpy(req + 16, &opcode, 2);

    uint8_t resp[84];
    bzero(resp, sizeof(resp));
    uint32_t respLen = 0;
    if (!icmRequest(req, sizeof(req), resp, sizeof(resp), &respLen,
                    USB4_ICM_USB4_SWITCH_OP, 400U, 1U)) {
        return false;
    }
    if (resp[1] & USB4_ICM_FLAGS_ERROR) {
        return false;
    }
    uint16_t status = static_cast<uint16_t>(resp[18] | (static_cast<uint16_t>(resp[19]) << 8));
    if (status != 0) {
        return false;
    }
    memcpy(outBuf, resp + 20, dwords * 4U);
    return true;
}

void OpenUSB4::readRouterDromICM(uint64_t route, USB4RouterProbe *out) {
    if (!out || route == 0 || (!fPhoenix && (!fIcmMode || fIcmOps == kUSB4IcmOpsAlpineRidge ||
        fIcmProtoVersion < 3)) || !usb4VersionIsUsb4(out->ver)) {
        return;
    }
    // Read the first 16 bytes (4 dwords) to get device_rom_revision & data_len.
    uint8_t drom[512];
    bzero(drom, sizeof(drom));
    if (!icmUsb4DromReadBlock(route, 0, 4, drom)) {
        return;
    }
    uint8_t dromRev = drom[13];
    uint16_t dataLen = static_cast<uint16_t>((static_cast<uint32_t>(drom[14]) |
                                              (static_cast<uint32_t>(drom[15]) << 8)) & 0x0fffU);
    uint32_t totalSize = static_cast<uint32_t>(dataLen) + USB4_DROM_DATA_START;
    uint32_t hdrSize = (dromRev == 3U) ? USB4_DROM_HEADER_SIZE_V3 : USB4_DROM_HEADER_SIZE_V1;
    if (totalSize < hdrSize || totalSize > sizeof(drom)) {
        return;
    }

    // Read remaining dwords in 16-dword (64-byte) blocks.
    uint32_t totalDwords = (totalSize + 3U) / 4U;
    for (uint32_t dw = 4; dw < totalDwords; dw += 16U) {
        uint32_t chunk = totalDwords - dw;
        if (chunk > 16U) {
            chunk = 16U;
        }
        if (!icmUsb4DromReadBlock(route, dw, chunk, drom + dw * 4U)) {
            return;
        }
    }

    if (fPhoenix) {
        uint32_t stored=0;memcpy(&stored,drom+9,4);
        if (stored!=usb4Crc32c(drom+13,totalSize-13)) return;
    }
    auto copyAscii = [](char *dst, size_t dstCap, const uint8_t *src, size_t srcLen) {
        if (!dst || dstCap == 0 || !src || srcLen == 0) {
            return;
        }
        while (srcLen > 0 && (src[srcLen - 1] == 0 || src[srcLen - 1] == ' ')) {
            srcLen--;
        }
        if (srcLen == 0) {
            return;
        }
        size_t n = (srcLen < dstCap - 1) ? srcLen : (dstCap - 1);
        for (size_t i = 0; i < n; i++) {
            if (src[i] < 0x20 || src[i] > 0x7e) {
                return;
            }
        }
        memcpy(dst, src, n);
        dst[n] = '\0';
    };

    if (dromRev != 3U && totalSize >= USB4_DROM_HEADER_SIZE_V1) {
        uint16_t v = static_cast<uint16_t>(drom[16] | (static_cast<uint16_t>(drom[17]) << 8));
        uint16_t m = static_cast<uint16_t>(drom[18] | (static_cast<uint16_t>(drom[19]) << 8));
        if (v != 0 && v != 0xffffU) {
            out->dromVendorId = v;
            out->dromModelId  = m;
        }
        out->dromModelRev = drom[20];
        out->hasDromRev   = true;
    }

    uint32_t pos = hdrSize;
    while (pos + 2U <= totalSize) {
        uint8_t entryLen = drom[pos];
        uint8_t byte1    = drom[pos + 1];
        if (entryLen < 2U || pos + entryLen > totalSize) {
            if (fPhoenix) return;
            break;
        }
        uint8_t entryType  = static_cast<uint8_t>((byte1 >> 7) & 0x01U); // 0 = GENERIC, 1 = PORT
        uint8_t entryIndex = static_cast<uint8_t>(byte1 & 0x3fU);
        if (entryType == 0U) {
            const uint8_t *data = drom + pos + 2U;
            size_t dataBytes = static_cast<size_t>(entryLen - 2U);
            if (entryIndex == 1U && out->vendorName[0] == '\0') {
                copyAscii(out->vendorName, sizeof(out->vendorName), data, dataBytes);
            } else if (entryIndex == 2U && out->modelName[0] == '\0') {
                copyAscii(out->modelName, sizeof(out->modelName), data, dataBytes);
            } else if (entryIndex == 9U && entryLen >= 15U) {
                // USB4 Product Descriptor (USB4 Spec Table 11-11, packed bytes):
                // +4: idVendor (le16), +6: idProduct (le16), +14: productHWRevision (u8)
                uint16_t idV = static_cast<uint16_t>(drom[pos + 4] | (static_cast<uint16_t>(drom[pos + 5]) << 8));
                uint16_t idP = static_cast<uint16_t>(drom[pos + 6] | (static_cast<uint16_t>(drom[pos + 7]) << 8));
                if (idV != 0 && idV != 0xffffU) {
                    out->dromVendorId = idV;
                    out->dromModelId  = idP;
                }
                out->dromModelRev = drom[pos + 14];
                out->hasDromRev   = true;
            }
        }
        pos += entryLen;
    }

    if (out->vendorName[0] != '\0' || out->modelName[0] != '\0' || out->dromVendorId != 0) {
        out->hasDrom = true;
        LOG("Stage 6 (DROM): route=0x%llx rev=%u id=%04x:%04x hwRev=0x%02x v=\"%s\" m=\"%s\"",
            (unsigned long long)route, dromRev, out->dromVendorId, out->dromModelId,
            out->dromModelRev, out->vendorName, out->modelName);
    }
}

bool OpenUSB4::probeRouterReadOnly(uint64_t route, USB4RouterProbe *out, bool readDrom) {
    if (!out) {
        return false;
    }
    bzero(out, sizeof(*out));
    uint32_t dw[5] = {0};
    uint8_t respPort = 0;
    if (!cfgRead(route, kUSB4SpaceSwitch, 0, 0, 5, dw, 300, &respPort)) {
        return false;
    }
    uint16_t vid = static_cast<uint16_t>(dw[0] & 0xffffU);
    if (vid == 0x0000U || vid == 0xffffU) {
        return false;
    }
    out->vid     = vid;
    out->did     = static_cast<uint16_t>((dw[0] >> 16) & 0xffffU);
    out->rev     = static_cast<uint8_t>((dw[1] >> 24) & 0xffU);
    out->maxPort = static_cast<uint8_t>((dw[1] >> 14) & 0x3fU);
    out->ver     = static_cast<uint8_t>((dw[4] >> 24) & 0xffU);
    uint8_t cfgUp = static_cast<uint8_t>((dw[1] >> 8) & 0x3fU);
    out->upPort  = respPort ? respPort : cfgUp;
    if (out->upPort == 0) {
        out->upPort = 1;
    }
    uint32_t ph[8] = {0};
    if (cfgRead(route, kUSB4SpacePort, out->upPort, 0, 8, ph, 200)) {
        char caps[96];
        uint8_t laneOff = 0, adapOff = 0, usb4Off = 0;
        dumpCapList(route, kUSB4SpacePort, out->upPort, static_cast<uint8_t>(ph[1] & 0xffU),
                    caps, sizeof(caps), &laneOff, &adapOff, &usb4Off);
        out->upLaneCap = laneOff;
    }
    if (readDrom && fIcmOps != kUSB4IcmOpsAlpineRidge) {
        readRouterDromICM(route, out);
    }
    out->headerOk = 1;
    return true;
}

void OpenUSB4::publishDownstream2TbNode(USB4PortSlot *slot, uint64_t route2, uint8_t downPort,
                                        uint8_t downLaneCap, const USB4RouterProbe *r2) {
    if (!slot || !slot->dsSwitchNode || !r2) {
        return;
    }
    removeDownstream2TbNode(slot);

    uint32_t supSpd = 0, supW = 0, curSpd = 0, curW = 0;
    readLaneLinkCaps(slot->lane0Port, downPort, downLaneCap, &supSpd, &supW, &curSpd, &curW);
    if (!fPhoenix && !curSpd) curSpd = 0x04U;
    if (!fPhoenix && !curW) curW = 0x01U;

    // Router 1 downstream lane port -> router 2 upstream port -> router 2 switch (Depth = 2)
    IOThunderboltPort *down = OSTypeAlloc(IOThunderboltPort);
    if (!down || !down->init() || !down->attach(slot->dsSwitchNode)) {
        OSSafeReleaseNULL(down);
        return;
    }
    char nm[32];
    snprintf(nm, sizeof(nm), "IOThunderboltPort@%u", downPort);
    down->setName(nm);
    tbSetPortLinkProperties(down, downPort, 0, 0, supSpd, supW, curSpd, curW);
    slot->ds2DownPortNode = down;

    IOThunderboltPort *link = OSTypeAlloc(IOThunderboltPort);
    if (!link || !link->init() || !link->attach(down)) {
        OSSafeReleaseNULL(link);
        removeDownstream2TbNode(slot);
        return;
    }
    snprintf(nm, sizeof(nm), "IOThunderboltPort@%u", r2->upPort);
    link->setName(nm);
    tbSetPortLinkProperties(link, r2->upPort, 0, 1, curSpd, curW, curSpd, curW);
    slot->ds2LinkPortNode = link;

    const bool isUsb4 = usb4VersionIsUsb4(r2->ver);
    IOThunderboltSwitch *sw = isUsb4
        ? static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchUSB4))
        : static_cast<IOThunderboltSwitch *>(OSTypeAlloc(IOThunderboltSwitchType4));
    if (!sw || !sw->init() || !sw->attach(link)) {
        OSSafeReleaseNULL(sw);
        removeDownstream2TbNode(slot);
        return;
    }
    uint16_t repVid = r2->dromVendorId ? r2->dromVendorId : r2->vid;
    uint16_t repDid = r2->dromVendorId ? r2->dromModelId  : r2->did;
    uint8_t  repRev = r2->hasDromRev   ? r2->dromModelRev : r2->rev;
    const char *vName = (r2->vendorName[0] != '\0') ? r2->vendorName : tbLookupVendorName(repVid);
    const char *mName = (r2->modelName[0] != '\0')  ? r2->modelName  : tbLookupModelName(repVid, repDid);
    uint64_t uid = readRouterUID(route2, repVid, repDid, (r2->upLaneCap != 0 && isUsb4));
    uint32_t reportVer = isUsb4 ? 0x20U : 0x03U;
    sw->setName(isUsb4 ? "IOThunderboltSwitchUSB4" : "IOThunderboltSwitchType4");
    tbSetSwitchProperties(sw, 2, route2, uid, repVid, repDid, repRev, reportVer, r2->upPort,
                          vName, mName);
    slot->ds2SwitchNode = sw;
    slot->ds2Route = route2;
    slot->ds2Port = downPort;

    bumpTbGeneration();
    LOG("Stage 6: Published 2nd-hop %s %s on Receptacle %u (route=0x%llx vid=0x%04x did=0x%04x uid=0x%llx)",
        vName, mName, slot->receptacleId, (unsigned long long)route2,
        repVid, repDid, (unsigned long long)uid);
}

// Find a lane adapter with an active (CL0) link below router 1 and report the
// router behind it. Returns true if the caller should retry soon (link still
// training or header not readable yet).
bool OpenUSB4::icmReportSecondHop(USB4PortSlot *slot, const USB4RouterProbe *r1) {
    if (!slot || !r1) {
        return false;
    }
    const uint64_t route1 = slot->lane0Port;
    char key[40];
    char val[224];
    snprintf(key, sizeof(key), "Stage6_ICM_DS2_P%02u", slot->lane0Port);

    uint8_t limit = (r1->maxPort > 24) ? 24 : r1->maxPort;
    uint8_t child = 0, childLaneCap = 0;
    bool training = false;
    bool uncertainChild=false;
    for (uint8_t p = 1; p <= limit; p++) {
        if ((p & 1U) == 0 || p == r1->upPort || (p + 1U) == r1->upPort) {
            continue; // lane 0 adapters only, never the upstream pair
        }
        uint32_t ph[8] = {0};
        if (!cfgRead(route1, kUSB4SpacePort, p, 0, 8, ph, 150)) {
            uncertainChild=true;
            continue;
        }
        if ((ph[2] & 0xffffffU) != kUSB4PortLane) {
            continue;
        }
        char caps[96];
        uint8_t laneOff = 0, adapOff = 0, usb4Off = 0;
        dumpCapList(route1, kUSB4SpacePort, p, static_cast<uint8_t>(ph[1] & 0xffU),
                    caps, sizeof(caps), &laneOff, &adapOff, &usb4Off);
        if (laneOff == 0) {
            continue;
        }
        uint32_t lc[2] = {0};
        if (!cfgRead(route1, kUSB4SpacePort, p, laneOff, 2, lc, 150)) {
            uncertainChild=true;
            continue;
        }
        uint32_t st = (lc[1] >> 26) & 0xfU;
        if (st == 2U) {
            if (child && fPhoenix) {setProperty("AMDSecondHopPCI","ambiguous-lanes");return false;}
            child = p;
            childLaneCap = laneOff;
            if (!fPhoenix) break;
        }
        if (st == 1U) {
            training = true;
        }
    }

    if (fPhoenix && (uncertainChild || training)) return true;
    if (child == 0) {
        if (fPhoenix && fBranch.written) {fBranchGone=true;if (!releaseBranch(false,false)) return true;}
        if (slot->ds2SwitchNode) {
            removeDownstream2TbNode(slot);
        }
        setProperty(key, training ? "none_training" : "none");
        return training;
    }

    const uint64_t route2 = route1 | (static_cast<uint64_t>(child) << 8);
    if (slot->ds2SwitchNode && slot->ds2Route == route2 && !fPhoenix) {
        return false; // already published
    }
    USB4RouterProbe r2;
    if (!probeRouterReadOnly(route2, &r2, !fPhoenix)) {
        snprintf(val, sizeof(val), "probe_failed route=0x%llx port=%u rx=[%s]",
                 (unsigned long long)route2, child, fLastCfgDiag);
        setProperty(key, val);
        return true;
    }
    if (fPhoenix && slot->pciReady && fPath.written && !slot->adoptedTunnel)
        connectBranch(slot,unsigned(route2),child,childLaneCap,r2);
    if (!slot->ds2SwitchNode || slot->ds2Route!=route2)
        publishDownstream2TbNode(slot, route2, child, childLaneCap, &r2);
    snprintf(val, sizeof(val),
             "published route=0x%llx via_port=%u VID=0x%04x DID=0x%04x up=%u ver=0x%02x drom=%u v=\"%s\" m=\"%s\"",
             (unsigned long long)route2, child,
             r2.dromVendorId ? r2.dromVendorId : r2.vid,
             r2.dromVendorId ? r2.dromModelId  : r2.did,
             r2.upPort, r2.ver, r2.hasDrom ? 1 : 0, r2.vendorName, r2.modelName);
    setProperty(key, val);
    return false;
}

bool OpenUSB4::branchIO(bool write,const phoenix::Path::Entry &entry,unsigned i,uint32_t *data,bool sleep) {
    if (fDeparted || (entry.route && fBranchGone)) return false;
    auto translated=entry;
    translated.route=entry.route?fBranchRoute:fBranchParent;
    return phoenixPathIO(write,translated,i,data,sleep);
}

bool OpenUSB4::releaseBranch(bool sleep,bool departed) {
    if (!fBranch.written) return true;
    // Every entry of this journal belongs to one of the two remote routers.
    if (departed) fBranch.written=0;
    else if (!fBranch.restore([this,sleep](auto... args){return branchIO(args...,sleep);},fBranchGone)) {
        setProperty("AMDSecondHopPCI","cleanup-pending");return false;
    }
    fBranchParent=fBranchRoute=0;fBranchIdentity=0;fBranchGone=fBranchReady=false;
    setProperty("AMDSecondHopPCI","inactive");return true;
}

// Router 1 acts as the source of a separate PCIe segment. Never repurpose
// the host-facing adapter or infer a mapping when multiple outputs exist.
void OpenUSB4::connectBranch(USB4PortSlot *slot,unsigned route,uint8_t lane,uint8_t cap,const USB4RouterProbe &child) {
    if (fSleeping || fDeparted || !fPhoenixTunnel || !fRouterIdentity || !usb4VersionIsUsb4(child.ver) ||
        !child.upLaneCap || !cap || !child.upPort || child.maxPort>24 || fChildLimit>24) return;
    uint32_t sw[9]={};
    if (!cfgRead(route,kUSB4SpaceSwitch,0,0,9,sw,150) || sw[2]!=route || !(sw[3]&USB4_ROUTER_CS_3_V) ||
        ((sw[1]>>20)&7)!=2 || !(sw[5]&USB4_ROUTER_CS_5_PTO) || !(sw[6]&USB4_ROUTER_CS_6_CR)) return;
    uint64_t uid=(uint64_t(sw[7])<<32)|sw[8];
    if (!uid || uid==~0ULL) return;
    if (fBranch.written) {
        if (route!=fBranchRoute || uid!=fBranchIdentity) fBranchGone=true;
        if (fBranchReady && !fBranchGone) return;
        if (!releaseBranch(false,false)) return;
    }
    auto adapter=[this](unsigned r,unsigned count,unsigned type,phoenix::Adapter &out){
        for (unsigned p=1;p<=count;p++) {
            uint32_t header[8]={};
            if (!cfgRead(r,kUSB4SpacePort,uint8_t(p),0,8,header,100)) return false;
            if ((header[2]&0xffffff)!=type) continue;
            if (out.port) return false;
            char text[96];uint8_t l=0,a=0,u=0;
            dumpCapList(r,kUSB4SpacePort,uint8_t(p),uint8_t(header[1]),text,sizeof(text),&l,&a,&u);
            if (!a) return false;
            out={uint8_t(p),a};
        }
        return out.port!=0;
    };
    phoenix::Adapter down={},up={};
    if (!adapter(slot->lane0Port,fChildLimit,kUSB4PortPCIeDown,down) || !adapter(route,child.maxPort,kUSB4PortPCIeUp,up)) return;
    uint32_t port[8]={},cs=0,remote=0;
    if (!cfgRead(slot->lane0Port,kUSB4SpacePort,lane,0,8,port,100) ||
        !cfgRead(route,kUSB4SpacePort,child.upPort,4,1,&remote,100) ||
        !cfgRead(slot->lane0Port,kUSB4SpacePort,lane,cap+1,1,&cs,100) || ((cs>>26)&15)!=2) return;
    char text[96];uint8_t l=0,a=0,u=0;
    dumpCapList(slot->lane0Port,kUSB4SpacePort,lane,uint8_t(port[1]),text,sizeof(text),&l,&a,&u);
    if (!u || l!=cap || phoenix::available(port[4],0)<16 || phoenix::available(remote,0)<16) return;
    fBranchParent=slot->lane0Port;fBranchRoute=route;fBranchIdentity=uid;fBranchGone=false;
    fBranchReady=fBranch.activate([this](auto... args){return branchIO(args...,false);},lane,down.port,down.cap,u,
                                  child.upPort,up.port,up.cap,16,16);
    if (!fBranchReady) {releaseBranch(false,false);return;}
    setProperty("AMDSecondHopPCI","programmed-awaiting-service");
    recordStage("branch-programmed");
}

void OpenUSB4::serviceProtocols(USB4PortSlot *slot) {
    if (!slot || !slot->tunnelActive || fSleeping || fDeparted || slot->adoptedTunnel) return;
    ProtocolIO io{this};
    if (fProtocol.pending()) {
        uint32_t host=0,remote=0;
        bool enabled=io(false,fProtocol.host.at(0),&host) && io(false,fProtocol.device.at(fProtocol.lane),&remote) &&
            host!=~0u && remote!=~0u && ((host&remote)&(1u<<31));
        setProperty("AMDUSB3AdaptersEnabled",enabled);
    }
    if (!fDisplay.pending()) return;
    uint32_t hpd=0,common=0;
    if (!io(false,fDisplay.device.at(fDisplay.lane,2),&hpd) || hpd==~0u) {
        setProperty("AMDDPState","unknown");return;
    }
    if (!(hpd&64)) {
        // A shared USB4 configured bit may still be owned by the display.
        // Never clear it while another protocol uses this port.
        setProperty("AMDDPState","hpd-low");
        if (!fPath.written && !fProtocol.pending() && !fBranch.written) tearDownDownstreamPCIe(slot);
        return;
    }
    if (!fDisplay.serviceDP(io)) {setProperty("AMDDPState","allocation-pending");return;}
    bool trained=io(false,fDisplay.host.at(0,7),&common) && common!=~0u && (common>>31);
    setProperty("AMDDPState",trained?"receiver-ready":"training");
    setProperty("AMDDPAllocatedMbps",uint64_t(fDisplay.dpUnits)*250,32);
}

void OpenUSB4::refreshChild(USB4PortSlot *slot) {
    if (!fPhoenix || fSleeping || fDeparted || !slot->tunnelActive || !fChildLimit || !slot->dsSwitchNode) return;
    if (fRouterIdentity && !slot->adoptedTunnel && !fPreservedPCI && !fDromAttempted &&
        (!fPath.written || slot->pciReady) && !fRollbackPCI && !fRetryPCI && !stale70) {
        fDromAttempted=true;
        USB4RouterProbe info{};info.ver=0x20;
        const auto generation=fPortGeneration;
        if (routerIdentity(slot,false)) readRouterDromICM(slot->lane0Port,&info);
        if (fDeparted || generation!=fPortGeneration || fSleeping) return;
        if (info.hasDrom && routerIdentity(slot,false) && generation==fPortGeneration) {
            auto vid=info.dromVendorId?info.dromVendorId:uint16_t(fRouterModel);
            auto did=info.dromVendorId?info.dromModelId:uint16_t(fRouterModel>>16);
            auto oldRev=OSDynamicCast(OSNumber,slot->dsSwitchNode->getProperty("Device Model Revision"));
            auto oldVer=OSDynamicCast(OSNumber,slot->dsSwitchNode->getProperty("Thunderbolt Version"));
            tbSetSwitchProperties(slot->dsSwitchNode,1,slot->lane0Port,fRouterIdentity,vid,did,
                info.hasDromRev?info.dromModelRev:(oldRev?oldRev->unsigned8BitValue():0),
                oldVer?oldVer->unsigned32BitValue():0x20,fChildUp,
                info.vendorName[0]?info.vendorName:tbLookupVendorName(vid),
                info.modelName[0]?info.modelName:tbLookupModelName(vid,did));
            bumpTbGeneration();setProperty("AMDDROM","verified");
        } else setProperty("AMDDROM","unavailable");
        if (fDeparted || generation!=fPortGeneration || fSleeping) return;
    }
    if (fBranchGone) {
        if (!releaseBranch(false,false)) return;
        removeDownstream2TbNode(slot);
    }
    USB4RouterProbe parent={};
    parent.maxPort=fChildLimit;
    parent.upPort=fChildUp;
    icmReportSecondHop(slot,&parent);
}

void OpenUSB4::icmReportDownstream(const char *why) {
    if (!fIsDiscrete || fIcmOps == kUSB4IcmOpsAlpineRidge || !fRingsStarted || !fTbRootSwitch || !why) {
        return;
    }
    bool retry = false;
    for (uint8_t i = 0; i < fPortCount && i < MAX_USB4_PORTS; i++) {
        USB4PortSlot *slot = &fPorts[i];
        if (!slot->hostLane0Node || slot->lane0Port == 0 || slot->lane0CapOff == 0) {
            continue;
        }
        uint32_t lc[2] = {0, 0};
        if (!cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff, 2, lc, 150)) {
            continue; // transient read failure: leave what is published untouched
        }
        const uint32_t st = (lc[1] >> 26) & 0xfU;
        slot->lastLaneState = static_cast<uint8_t>(st);

        char key[40];
        char val[256];
        snprintf(key, sizeof(key), "Stage6_ICM_DS_P%02u", slot->lane0Port);

        if (st != 2U) {
            if (slot->dsSwitchNode || slot->dsLinkPortNode) {
                removeDownstreamTbNode(slot); // also removes 2nd hop & resets host port to idle
                snprintf(val, sizeof(val), "removed (%s) lane_state=%u", why, st);
                setProperty(key, val);
                LOG("ICM report: P%02u link down (state=%u), downstream nodes removed", slot->lane0Port, st);
            }
            slot->icmDsConnected = false;
            slot->icmDsProbePending = false;
            slot->icmDsHasEventIds = false;
            slot->icmDsRoute = 0;
            slot->icmDsUid = 0;
            slot->icmDsVid = 0;
            slot->icmDsDid = 0;
            slot->icmDsVendorName[0] = '\0';
            slot->icmDsModelName[0] = '\0';
            slot->icmDsProbeTries = 0;
            if (st == 1U && slot->hotPlugRetries < 6) { // TRAINING: look again shortly
                slot->hotPlugRetries++;
                retry = true;
            } else if (st != 1U) {
                slot->hotPlugRetries = 0;
            }
            continue;
        }
        slot->hotPlugRetries = 0;

        // Link is up (CL0): mirror the live speed/width on the host port.
        uint32_t supSpd = 0, supW = 0, curSpd = 0, curW = 0;
        readLaneLinkCaps(0, slot->lane0Port, slot->lane0CapOff, &supSpd, &supW, &curSpd, &curW);
        slot->lane0SupSpeed = supSpd;
        slot->lane0SupWidth = supW;

        const uint64_t route1 = slot->lane0Port; // hop 1 = host lane-0 port number
        const bool fallbackPublished = (slot->dsSwitchNode && slot->icmDsProbeTries == 0xffU);
        const bool needPublish = (!slot->dsSwitchNode || fallbackPublished);
        USB4RouterProbe r1;
        // Only perform the USB4 DROM read when publishing a newly detected router.
        const bool ok = probeRouterReadOnly(route1, &r1, needPublish);

        if (ok && needPublish) {
            if (fallbackPublished) {
                removeDownstreamTbNode(slot);
            }
            const bool useCachedTb3 = (!usb4VersionIsUsb4(r1.ver) && !r1.hasDrom);
            uint16_t repVid = r1.dromVendorId ? r1.dromVendorId
                            : ((useCachedTb3 && slot->icmDsHasEventIds && slot->icmDsVid != 0) ? slot->icmDsVid : r1.vid);
            uint16_t repDid = r1.dromVendorId ? r1.dromModelId
                            : ((useCachedTb3 && slot->icmDsHasEventIds && slot->icmDsDid != 0) ? slot->icmDsDid : r1.did);
            uint8_t  repRev = r1.hasDromRev   ? r1.dromModelRev : r1.rev;
            uint64_t repUid = (useCachedTb3 && slot->icmDsUid != 0) ? slot->icmDsUid : 0ULL;
            const char *vName = (r1.vendorName[0] != '\0') ? r1.vendorName
                              : (slot->icmDsVendorName[0] != '\0' ? slot->icmDsVendorName : nullptr);
            const char *mName = (r1.modelName[0] != '\0')  ? r1.modelName
                              : (slot->icmDsModelName[0] != '\0'  ? slot->icmDsModelName  : nullptr);
            publishDownstreamTbNode(slot, route1, repVid, repDid, repRev, r1.ver,
                                    r1.upPort, r1.upLaneCap, 0, 0, vName, mName, repUid);
            slot->icmDsConnected = true;
            slot->icmDsRoute = route1;
            slot->icmDsRev = repRev;
            slot->icmDsVer = r1.ver;
            slot->icmDsUpPort = r1.upPort;
            slot->icmDsCurSpeed = curSpd ? curSpd : 0x04U;
            slot->icmDsCurWidth = curW ? curW : 0x01U;
            slot->icmDsProbeTries = 0;
            snprintf(val, sizeof(val),
                     "published (%s) route=0x%llx VID=0x%04x DID=0x%04x rev=0x%02x up=%u ver=0x%02x spd=0x%x w=%u drom=%u v=\"%s\" m=\"%s\"",
                     why, (unsigned long long)route1, repVid, repDid, repRev,
                     r1.upPort, r1.ver, curSpd, curW, r1.hasDrom ? 1 : 0,
                     vName ? vName : "", mName ? mName : "");
            setProperty(key, val);
            LOG("ICM report: P%02u %s", slot->lane0Port, val);
        } else if (!ok && !slot->dsSwitchNode) {
            if (slot->icmDsProbeTries < 3U) {
                slot->icmDsProbeTries++;
                snprintf(val, sizeof(val), "probe_failed (%s) tries=%u rx=[%s]",
                         why, slot->icmDsProbeTries, fLastCfgDiag);
                setProperty(key, val);
                retry = true;
            } else {
                // Link is up but router header cannot be read: reflect generic connection.
                publishDownstreamTbNode(slot, route1, 0x0000, 0x0000, 0, 0x20U, 1, 0, 0, 0);
                slot->icmDsProbeTries = 0xffU;
                snprintf(val, sizeof(val), "link_only_fallback (%s) lane_state=2 spd=0x%x w=%u",
                         why, curSpd, curW);
                setProperty(key, val);
                LOG("ICM report: P%02u %s", slot->lane0Port, val);
            }
        }

        if (slot->hostLane0Node && !slot->dsSwitchNode) {
            tbSetPortLinkProperties(slot->hostLane0Node, slot->lane0Port, 0, slot->receptacleId,
                                    supSpd, supW, curSpd, curW);
        }
        if (ok && slot->dsSwitchNode && slot->icmDsProbeTries != 0xffU) {
            if (icmReportSecondHop(slot, &r1)) {
                retry = true;
            }
        }
    }
    if (retry && fHotPlugTimer) {
        fLinkDiagDirty = true;
        fHotPlugTimer->setTimeoutMS(300);
    }
}

void OpenUSB4::teardownHostTbTopology(bool skipTerminate) {
    bool term = !skipTerminate;
    for (uint8_t i = 0; i < MAX_USB4_PORTS; i++) {
        removeDownstreamTbNode(&fPorts[i], skipTerminate);
        if (fPorts[i].hostLane1Node) {
            detachAndReleaseTbNode(fPorts[i].hostLane1Node, fTbRootSwitch, term);
            fPorts[i].hostLane1Node = nullptr;
        }
        if (fPorts[i].hostLane0Node) {
            detachAndReleaseTbNode(fPorts[i].hostLane0Node, fTbRootSwitch, term);
            fPorts[i].hostLane0Node = nullptr;
        }
    }
    if (fTbRootSwitch) {
        detachAndReleaseTbNode(fTbRootSwitch, fTbController, term);
        fTbRootSwitch = nullptr;
    }
    if (fTbLocalNode) {
        detachAndReleaseTbNode(fTbLocalNode, this, term);
        fTbLocalNode = nullptr;
    }
    if (fTbController) {
        detachAndReleaseTbNode(fTbController, this, term);
        fTbController = nullptr;
    }
    removeProperty("Stage6_TBReport");
}

bool OpenUSB4::bringUpDownstreamPCIe(USB4PortSlot *slot) {
    if (fPhoenix && fBondUncertain) {recordStage("lane-isolated");return false;}
    if (fPhoenix && slot && !slot->tunnelActive && (!slot->trpBridge || slot->trpBridge->isInactive())) phoenixBridge();
    if (fPhoenix && (fSleeping || fDeparted || fDmaPath.used || (pendingCleanup() && !fPreservedPCI) || !fPhoenixOwned || !slot || slot->tunnelActive || slot->xdomainActive ||
        !(fPhoenixTunnel || fPhoenixUSB || fPhoenixDP || fNetEnabled))) return false;
    if (!slot || slot->lane0Port == 0) {
        return false;
    }

    if(fPhoenix && fWakeReconcile && (occupied78 || fPreservedPCI)){
        auto v=inspectBridge(slot);
        if(!xy79::samePath(sleepEntry78,v.entry,v.state==ChildState::live,v.link) || !routerIdentity(slot,false)){
            recordStage("wake-preserved-isolated");return false;
        }
    }
    uint64_t dsRoute = slot->lane0Port;
    char prefix[32];
    snprintf(prefix, sizeof(prefix), "Stage3_DS_P%02u", slot->lane0Port);
    char pcieKey[40];
    snprintf(pcieKey, sizeof(pcieKey), "Stage4_PCIe_P%02u", slot->lane0Port);

    if (fPhoenix && slot->xdomainProbed && fPeerRequests>=4 && !fXdUp) {
        setProperty("AMDDiscovery","uuid-timeout");
        fPeerSequences=0;
        if (fOwnPid) usb4PortSetXDomain(slot,false);
        if (fOwnPid || fXdUp || fDeparted) return false;
        // Give a slowly training router one final switch-header attempt.
        slot->xdomainProbed=false;
    } else if (fPhoenix && fPeerRequests>=4) {
        return false;
    }
    // Step 3.1: Unlock Host Router downstream Lane 0 (and Lane 1 if present) (Clears ADP_CS_4_LCK!)
    if (!unlockHostPort(slot->lane0Port)) {
        setProperty(pcieKey, "fail_unlock_host_port");
        return false;
    }
    if (slot->lane1Port != 0) {
        (void)unlockHostPort(slot->lane1Port);
    }
    IOSleep(20);

    uint32_t adpCs4L0 = 0;
    uint32_t preHostPcieCs0 = 0;
    (void)cfgRead(0, kUSB4SpacePort, slot->lane0Port, USB4_ADP_CS_4, 1, &adpCs4L0, 120);
    if (slot->hostPciePort != 0 && slot->hostPcieCapOff != 0) {
        (void)cfgRead(0, kUSB4SpacePort, slot->hostPciePort,
                      slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &preHostPcieCs0, 120);
    }
    uint16_t livePciVid = 0, livePciDid = 0;
    uint8_t  livePciRev = 0;
    bool hasLivePci = findLiveTRPChildPciId(slot, &livePciVid, &livePciDid, &livePciRev);
    if (fPhoenix && fAwaitRemoval) {
        auto view=inspectBridge(slot);
        if (view.state!=ChildState::empty && !(view.state==ChildState::live && fPreviousEntry && view.entry!=fPreviousEntry)) {
            recordStage("await-removal");return false;
        }
        fAwaitRemoval=false;
    }
    if (fPhoenix && fPreservedPCI && !hasLivePci) {
        auto view=inspectBridge(slot);
        if (view.state!=ChildState::empty || !routerIdentity(slot,false)) return false;
        if (view.link&0x2000) {
            if(view.link==0xffff || scans78>=6 || sleepEntry78){
                recordStage("preserved-unverified");return false;
            }
            if (fScanRetries<6) {
                ++scans78;++fScanRetries;
                auto rc=slot->trpBridge->kernelRequestProbe(kIOPCIProbeOptionNeedsScan|kIOPCIProbeOptionDone);
                recordStage("resume-rescan",int(rc));
            }
            return false;
        }
        if(fWakeReconcile || sleepEntry78) return false;
        // The PCI branch disappeared and the link is down. Retire only the
        // local side of the old path. A new device may already own the route.
        fDeparted=true;tearDownDownstreamPCIe(slot);return false;
    }
    if (fPhoenix && (hasLivePci || (fPhoenixTunnel && trpHasPciChildren(slot)) || (preHostPcieCs0 & USB4_ADP_PCIE_CS_0_PE))) {
        // Firmware/BIOS already established the PCIe tunnel before we ran
        // (cold boot with a pre-trained dock): a live PCI child sits behind
        // GPxx. Programming adapters over it would fail the PE-bit checks,
        // so adopt it read-only instead: read the downstream header/ports,
        // publish the report node (otherwise System Information keeps
        // showing "No device connected" for a working tunnel), and mark
        // the slot. Partial state without a live child keeps the bail-out.
        if (!hasLivePci || !slot->hostPciePort || !slot->hostPcieCapOff) return false;
        uint32_t adpSw[7] = {0};
        uint8_t adpUpPort = 0;
        bool gotDs = false;
        for (int attempt = 0; attempt < 5 && !gotDs; attempt++) {
            gotDs = cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 0, 1, &adpSw[0], 250, &adpUpPort);
            if (!gotDs) IOSleep(100);
        }
        if (!gotDs || !adpUpPort) return false;
        if (!cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 0, 5, adpSw, 300)) return false;
        (void)cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 5, 2, &adpSw[5], 200);
        uint16_t aVid = static_cast<uint16_t>(adpSw[0] & 0xffffU);
        uint16_t aDid = static_cast<uint16_t>((adpSw[0] >> 16) & 0xffffU);
        uint8_t aMaxPort = static_cast<uint8_t>((adpSw[1] >> 14) & 0x3fU);
        uint8_t aVer = static_cast<uint8_t>((adpSw[4] >> 24) & 0xffU);
        if (!aVid || aVid == 0xffffU || !aDid || aDid == 0xffffU || aVer < 0x10U || aVer > 0x20U) return false;
        uint8_t dsLane0Cap = 0, dsLane1Cap = 0;
        uint8_t limit = (aMaxPort > 24) ? 24 : aMaxPort;
        for (uint8_t p = 1; p <= limit; p++) {
            uint32_t ph[8] = {0};
            if (!cfgRead(dsRoute, kUSB4SpacePort, p, 0, 8, ph, 150)) {
                continue;
            }
            uint16_t pVid = static_cast<uint16_t>(ph[0] & 0xffffU);
            uint16_t pDid = static_cast<uint16_t>((ph[0] >> 16) & 0xffffU);
            uint8_t pCap = static_cast<uint8_t>(ph[1] & 0xffU);
            uint32_t pType = ph[2] & 0xffffffU;
            uint16_t inHop = static_cast<uint16_t>(ph[5] & 0x7ffU);
            uint16_t outHop = static_cast<uint16_t>((ph[5] >> 11) & 0x7ffU);
            char pCaps[96];
            uint8_t laneCapOff = 0, adapCapOff = 0;
            dumpCapList(dsRoute, kUSB4SpacePort, p, pCap, pCaps, sizeof(pCaps), &laneCapOff, &adapCapOff);
            if (pType == kUSB4PortLane && laneCapOff != 0) {
                if (p == adpUpPort) dsLane0Cap = laneCapOff;
                else if (p == adpUpPort + 1) dsLane1Cap = laneCapOff;
            }
            char pKey[48];
            char pVal[224];
            snprintf(pKey, sizeof(pKey), "%s_P%02u", prefix, p);
            snprintf(pVal, sizeof(pVal), "%s(0x%06x) vid=0x%04x did=0x%04x hops=%u/%u caps=[%s]",
                     usb4PortTypeName(pType), pType, pVid, pDid, inHop, outHop, pCaps);
            setProperty(pKey, pVal);
        }
        char aSummary[200];
        snprintf(aSummary, sizeof(aSummary),
                 "ADOPTED_PREBOOT route=0x%llx VID=0x%04x DID=0x%04x up=%u ver=0x%02x livePci=%04x:%04x",
                 (unsigned long long)dsRoute, aVid, aDid, adpUpPort, aVer, livePciVid, livePciDid);
        setProperty(pcieKey, aSummary);
        setProperty("AMDProgrammedProtocols", uint64_t(1), 8);
        setProperty("AMDActiveProtocols", uint64_t(0), 8);
        slot->tunnelActive = true;
        if (!routerIdentity(slot,!fPreservedPCI)) {slot->tunnelActive=false;return false;}
        slot->adoptedTunnel = !fPreservedPCI;
        fChildLimit=aMaxPort;fChildUp=adpUpPort;
        setProperty("AMDPath", "adopted-preboot");
        publishDownstreamTbNode(slot, dsRoute, aVid, aDid, uint8_t(adpSw[1]>>24), aVer,
                                adpUpPort, dsLane0Cap,
                                static_cast<uint8_t>(adpUpPort + 1), dsLane1Cap);
        checkEnumeration(slot);
        refreshChild(slot);
        return true;
    }

    // After a missing switch response, retry only XDP until its bounded window ends.
    if (fPhoenix && slot->xdomainProbed && fPeerRequests && fPeerRequests<4 && fNetEnabled) {
        if (peerPortReady(slot)) xdomainSendUuidRequest(dsRoute);
        return false;
    }
    // Step 3.2: Discover downstream router upstream port & Switch Header (with retries)
    uint32_t dw0 = 0;
    uint8_t dsUpPort = 0;
    bool gotDs = false;
    for (int attempt = 0; attempt < (fPhoenix?1:5); attempt++) {
        if (cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 0, 1, &dw0, 250, &dsUpPort)) {
            gotDs = true;
            break;
        }
        IOSleep(100);
    }
    if (!gotDs) {
        char diagKey[40], diagVal[192];
        snprintf(diagKey, sizeof(diagKey), "Stage4_DS_Diag_P%02u", slot->lane0Port);
        snprintf(diagVal, sizeof(diagVal), "rx=[%s] l0cs4=0x%08x hostPcie=0x%08x livePci=%u(%04x:%04x)",
                 fLastCfgDiag, adpCs4L0, preHostPcieCs0,
                 hasLivePci ? 1 : 0, livePciVid, livePciDid);
        setProperty(diagKey, diagVal);

        // If BIOS pre-boot already brought up a working 40G USB4 PCIe tunnel on this port's TRP
        // (e.g. NVMe already mounted at full speed) but the downstream control channel is muted,
        // adopt the active tunnel cleanly so System Information reports it and unplug/sleep teardown works!
        if (hasLivePci) {
            slot->tunnelActive = true;
            slot->ltrDirty = true;
            publishDownstreamTbNode(slot, dsRoute, livePciVid, livePciDid, livePciRev,
                                    0x20U, 1, 0, 0, 0);
            char adoptBuf[160];
            snprintf(adoptBuf, sizeof(adoptBuf),
                     "ACTIVE_PREBOOT_ADOPT hostP%u<->laneP%u pci=%04x:%04x hostCs0=0x%08x",
                     slot->hostPciePort, slot->lane0Port, livePciVid, livePciDid, preHostPcieCs0);
            setProperty(pcieKey, adoptBuf);
            LOG("STAGE 4 PCIE TUNNEL (PREBOOT ADOPTED): %s", adoptBuf);
            return true;
        }
        // Linux tb_scan_port() -> tb_scan_xdomain(): when an active CL0 lane has
        // no downstream switch reply and no pre-boot PCIe child, it may be a peer
        // Thunderbolt/USB4 host. Configure PORT_CS_19.PID and probe XDP UUID_REQUEST.
        if (!fIcmMode && fNetEnabled) {
            if (fPhoenix) {
                if (fPeerRequests>=4) return false;
                if (!peerPortReady(slot)) return false;
            } else usb4PortSetXDomain(slot, true);
            slot->xdomainProbed = true;
            xdomainSendUuidRequest(dsRoute);
            setProperty(pcieKey, "xdomain_probing");
            LOG("SW CM: P%02u has no downstream switch; probing XDomain peer (route=0x%llx)",
                slot->lane0Port, (unsigned long long)dsRoute);
            return false;
        }
        setProperty(pcieKey, "fail_ds_no_reply");
        return false;
    }

    if (fPhoenix && !fPhoenixUSB && !fPhoenixDP && (!fPhoenixTunnel || !slot->trpBridge ||
        slot->trpBridge->isInactive() || !slot->hostPciePort || !slot->hostPcieCapOff)) return false;
    uint32_t dsSw[7] = {0};
    if (!cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 0, 5, dsSw, 300)) {
        setProperty(pcieKey, "fail_ds_header_read");
        return false;
    }
    (void)cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 5, 2, &dsSw[5], 200);

    uint16_t vid      = static_cast<uint16_t>(dsSw[0] & 0xffffU);
    uint16_t did      = static_cast<uint16_t>((dsSw[0] >> 16) & 0xffffU);
    uint8_t  firstCap = static_cast<uint8_t>(dsSw[1] & 0xffU);
    uint8_t  maxPort  = static_cast<uint8_t>((dsSw[1] >> 14) & 0x3fU);
    uint8_t  rev      = static_cast<uint8_t>((dsSw[1] >> 24) & 0xffU);
    uint8_t  dsVer    = static_cast<uint8_t>((dsSw[4] >> 24) & 0xffU);
    if (fPhoenix && (!dsUpPort || dsUpPort>maxPort || dw0!=dsSw[0] || !dw0 || dw0==~0u ||
        dsVer<0x10 || dsVer>0x20 || !cfgRead(dsRoute,kUSB4SpaceSwitch,0,5,2,&dsSw[5],200))) return false;

    if (fPhoenix && (!routerIdentity(slot,true) || fRouterModel!=dw0 || fChildUp!=dsUpPort)) return false;
    if (fPhoenix && fOwnPid) {
        usb4PortSetXDomain(slot,false);
        if (fOwnPid) return false;
        slot->xdomainProbed=false;
    }
    // Step 3.3: Configure Downstream Router (tb_switch_configure + usb4_switch_setup + CV)
    uint8_t dsCmuv = uint8_t(usb4Cmuv(dsVer,dsSw[4]));
    uint32_t cfgSw[4];
    cfgSw[0] = (dsSw[1] & ~((0x3fU << 8) | (0x7U << 20)))
             | ((static_cast<uint32_t>(dsUpPort) & 0x3fU) << 8)
             | (1U << 20); // depth = 1
    cfgSw[1] = static_cast<uint32_t>(dsRoute & 0xffffffffULL); // route_lo
    cfgSw[2] = USB4_ROUTER_CS_3_V;                             // route_hi = 0, enabled = 1
    cfgSw[3] = (dsSw[4] & 0xffff0000U) | (static_cast<uint32_t>(dsCmuv) << 8) | 0xffU;

    if (!cfgWrite(dsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_1, 4, cfgSw, 300)) {
        setProperty(pcieKey, "fail_ds_cfg_write");
        return false;
    }

    bool dsSetupOk = true;
    if (usb4VersionIsUsb4(dsVer)) {
        // usb4_switch_setup(): enable PTO + UTO, clear CNS, wait for RR
        uint32_t cs5 = 0;
        if (cfgRead(dsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_5, 1, &cs5, 200)) {
            if (!fPhoenix || fPhoenixTunnel) cs5 |= USB4_ROUTER_CS_5_PTO;
            if (!fPhoenix || fPhoenixUSB) cs5 |= USB4_ROUTER_CS_5_UTO;
            else if (fPhoenixTunnel && (dsSw[6]&USB4_ROUTER_CS_6_HCI) && !(cs5&USB4_ROUTER_CS_5_UTO)) cs5 |= USB4_ROUTER_CS_5_HCO;
            cs5 &= ~USB4_ROUTER_CS_5_CNS;
            if (!cfgWrite(dsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_5, 1, &cs5, 200) ||
                (!fPhoenix && !waitForRouterBit(dsRoute, USB4_ROUTER_CS_6, USB4_ROUTER_CS_6_RR, USB4_ROUTER_CS_6_RR, 500))) {
                dsSetupOk = false;
            }
        } else {
            dsSetupOk = false;
        }

        // usb4_switch_configuration_valid(): set CV, wait for CR
        if (dsSetupOk) {
            if (cfgRead(dsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_5, 1, &cs5, 200)) {
                cs5 |= USB4_ROUTER_CS_5_CV;
                if (!cfgWrite(dsRoute, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_5, 1, &cs5, 200) ||
                    !waitForRouterBit(dsRoute, USB4_ROUTER_CS_6, USB4_ROUTER_CS_6_CR, USB4_ROUTER_CS_6_CR, 500)) {
                    dsSetupOk = false;
                }
            } else {
                dsSetupOk = false;
            }
        }
    }

    // Re-read CS5 & CS6 after setup
    (void)cfgRead(dsRoute, kUSB4SpaceSwitch, 0, 5, 2, &dsSw[5], 200);

    char summary[240];
    snprintf(summary, sizeof(summary),
             "route=0x%llx VID=0x%04x DID=0x%04x up=%u maxPort=%u rev=0x%02x ver=0x%02x setup=%u cs5=0x%08x cs6=0x%08x",
             (unsigned long long)dsRoute, vid, did, dsUpPort, maxPort, rev,
             dsVer, dsSetupOk ? 1 : 0, dsSw[5], dsSw[6]);
    setProperty(prefix, summary);
    if (fPhoenix && !dsSetupOk) return false;
    LOG("DOWNSTREAM ROUTER: %s", summary);

    char capsStr[128];
    dumpCapList(dsRoute, kUSB4SpaceSwitch, 0, firstCap, capsStr, sizeof(capsStr));
    if (capsStr[0] != '\0') {
        char capKey[48];
        snprintf(capKey, sizeof(capKey), "%s_Caps", prefix);
        setProperty(capKey, capsStr);
    }

    // Step 3.4: Enumerate ALL active Downstream Router ports
    uint8_t dsLane0Cap = 0;
    uint8_t dsLane1Port = static_cast<uint8_t>(dsUpPort + 1);
    uint8_t dsLane1Cap = 0;
    uint8_t dsPcieUpPort = 0;
    uint8_t dsPcieCapOff = 0;
    phoenix::Adapter usb={},display={};

    uint8_t limit = (maxPort > 24) ? 24 : maxPort;
    for (uint8_t p = 1; p <= limit; p++) {
        uint32_t ph[8] = {0};
        if (!cfgRead(dsRoute, kUSB4SpacePort, p, 0, 8, ph, 150)) {
            continue;
        }
        uint16_t pVid  = static_cast<uint16_t>(ph[0] & 0xffffU);
        uint16_t pDid  = static_cast<uint16_t>((ph[0] >> 16) & 0xffffU);
        uint8_t  pCap  = static_cast<uint8_t>(ph[1] & 0xffU);
        uint32_t pType = ph[2] & 0xffffffU;
        uint16_t inHop = static_cast<uint16_t>(ph[5] & 0x7ffU);
        uint16_t outHop= static_cast<uint16_t>((ph[5] >> 11) & 0x7ffU);
        if (pType == kUSB4PortInactive) {
            continue;
        }

        char pCaps[96];
        uint8_t laneCapOff = 0;
        uint8_t adapCapOff = 0;
        dumpCapList(dsRoute, kUSB4SpacePort, p, pCap, pCaps, sizeof(pCaps), &laneCapOff, &adapCapOff);
        if (fPhoenix && adapCapOff) {
            if (fPhoenixUSB && !usb.port && pType==kUSB4PortUSB3Up) usb={p,adapCapOff};
            if (fPhoenixDP && !display.port && pType==kUSB4PortDPOut) {
                uint32_t hpd=0;
                if (cfgRead(dsRoute,kUSB4SpacePort,p,adapCapOff+2,1,&hpd,120) && hpd!=~0u && (hpd&64)) display={p,adapCapOff};
            }
        }

        char extra[80] = "";
        if (pType == kUSB4PortLane && laneCapOff != 0) {
            if (p == dsUpPort) {
                dsLane0Cap = laneCapOff;
            } else if (p == dsLane1Port) {
                dsLane1Cap = laneCapOff;
            }
            uint32_t lc[2] = {0};
            if (cfgRead(dsRoute, kUSB4SpacePort, p, laneCapOff, 2, lc, 120)) {
                uint32_t state = (lc[1] >> 26) & 0xfU;
                uint32_t speed = (lc[1] >> 16) & 0xfU;
                uint32_t width = (lc[1] >> 20) & 0x3fU;
                snprintf(extra, sizeof(extra), " st=%u(%s) spd=%u w=%u",
                         state, usb4LaneStateName(state), speed, width);
            }
        } else if (pType == kUSB4PortPCIeUp && dsPcieUpPort == 0) {
            dsPcieUpPort = p;
            dsPcieCapOff = adapCapOff;
        }

        char pKey[48];
        char pVal[224];
        snprintf(pKey, sizeof(pKey), "%s_P%02u", prefix, p);
        snprintf(pVal, sizeof(pVal), "%s(0x%06x) vid=0x%04x did=0x%04x hops=%u/%u caps=[%s]%s",
                 usb4PortTypeName(pType), pType, pVid, pDid, inHop, outHop, pCaps, extra);
        setProperty(pKey, pVal);
        LOG("  DS route=0x%llx Port %02u: %s", (unsigned long long)dsRoute, p, pVal);
    }

    // Step 3.5: Attempt Dual-Lane Bonding (40 Gbps)
    bool bonded = enableLaneBonding(slot, dsRoute, dsUpPort, dsLane0Cap, dsLane1Port, dsLane1Cap);
    if (fPhoenix && fBondUncertain) return false;
    char bondKey[40];
    snprintf(bondKey, sizeof(bondKey), "Stage3_Bonding_P%02u", slot->lane0Port);
    setProperty(bondKey, bonded ? "bonded_dual_lane" : "single_lane");
    if (fPhoenix) {
        uint32_t phy=0;
        if (!dsLane0Cap || !slot->lane0CapOff || !slot->usb4CapOff || fXdUp || slot->xdomainActive ||
            !cfgRead(0,kUSB4SpacePort,slot->lane0Port,slot->lane0CapOff+1,1,&phy,150) ||
            ((phy>>26)&15)!=2) return false;
        if (!routerIdentity(slot,false)) return false;
        ProtocolIO io{this};
        unsigned active=0, reserved=0;
        bool clean=true;
        if (usb.port && fUSBHost.port) {
            if (fProtocol.start(io,fUSBHost,usb,slot->lane0Port,dsUpPort,slot->usb4CapOff,
                                false,bonded,fPhoenixTunnel?9:8)) {
                active|=2;reserved=bonded?32:16;
            } else clean=fProtocol.stop(io);
        }
        if (clean && display.port && fDPHost.port && bonded && ((phy>>16)&15)==4) {
            if (fDisplay.start(io,fDPHost,display,slot->lane0Port,dsUpPort,slot->usb4CapOff,
                               true,bonded,active?10:fPhoenixTunnel?9:8,reserved,active!=0,
                               !fPhoenixTunnel && !fPhoenixUSB && usb4VersionIsUsb4(dsVer))) {
                active|=4;++reserved;
            } else clean=fDisplay.stop(io);
        }
        if (clean && fPhoenixTunnel && slot->trpBridge && !slot->trpBridge->isInactive() &&
            dsPcieUpPort && dsPcieCapOff && slot->hostPciePort && slot->hostPcieCapOff) {
            auto credits=[&](uint64_t route,uint8_t port) -> unsigned {
                uint32_t cs=0;
                if (!cfgRead(route,kUSB4SpacePort,uint8_t(port),4,1,&cs,150)) return 0;
                unsigned avail=phoenix::available(cs,reserved), goal=bonded?32:16;
                return avail<USB4_MIN_PCIE_CREDITS?0:avail<goal?avail:goal;
            };
            unsigned host=credits(0,slot->lane0Port),dev=credits(dsRoute,dsUpPort);
            fPlan={fPortGeneration,slot->lane0Port,slot->hostPciePort,slot->hostPcieCapOff,slot->usb4CapOff,
                   dsUpPort,dsPcieUpPort,dsPcieCapOff,reserved,bonded?32u:16u};
            if (fPath.activate([this](auto... args){return phoenixPathIO(args...);},slot->lane0Port,
                slot->hostPciePort,slot->hostPcieCapOff,slot->usb4CapOff,dsUpPort,dsPcieUpPort,
                dsPcieCapOff,host,dev,active!=0)) active|=1;
            else if (fPath.written) clean=phoenixUndo();
        }
        if (!clean) {
            tearDownDownstreamPCIe(slot);
            setProperty("AMDProtocolCleanup","incomplete");
            return false;
        }
        setProperty("AMDProgrammedProtocols",uint64_t(active),8);
        setProperty("AMDActiveProtocols",uint64_t(active&~1u),8);
        slot->tunnelActive=active!=0;
        slot->adoptedTunnel=false;
        setProperty("AMDPath",active?"adapters-enabled":"no-compatible-path");
        if (active && (fDeparted || fIdentityGeneration!=fPortGeneration)) {
            fDeparted=true;tearDownDownstreamPCIe(slot);return false;
        }
        if (active) publishDownstreamTbNode(slot,dsRoute,vid,did,rev,dsVer,dsUpPort,dsLane0Cap,dsLane1Port,dsLane1Cap);
        if (active&1) {IOSleep(100);checkEnumeration(slot);}
        if (slot->tunnelActive) {fChildLimit=maxPort;fChildUp=dsUpPort;serviceProtocols(slot);refreshChild(slot);}
        return active!=0;
    }

    // Step 4: Build & Activate Bidirectional PCIe Tunnel!
    if (slot->hostPciePort == 0 || slot->hostPcieCapOff == 0) {
        setProperty(pcieKey, "fail_no_host_pcie_down");
        return false;
    }
    if (dsPcieUpPort == 0 || dsPcieCapOff == 0) {
        setProperty(pcieKey, "fail_no_ds_pcie_up");
        return false;
    }

    uint8_t hostLaneCred = calcLaneCredits(0, slot->lane0Port, bonded);
    uint8_t dsLaneCred   = calcLaneCredits(dsRoute, dsUpPort, bonded);
    // Check existing pre-boot PCIe tunnel state before programming hops:
    // - If TRP already has a live working PCIe device AND both ends have PE=1, adopt it cleanly
    //   without bouncing PE=0 (avoids "Disk Not Ejected Properly" on cold-booted NVMe drives!).
    // - Only bounce PE=0 if PE=1 is wedged WITHOUT any live PCI child on TRP.
    uint32_t preHostCs0 = 0;
    uint32_t preDsCs0   = 0;
    (void)cfgRead(0, kUSB4SpacePort, slot->hostPciePort,
                  slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &preHostCs0, 150);
    (void)cfgRead(dsRoute, kUSB4SpacePort, dsPcieUpPort,
                  dsPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &preDsCs0, 150);
    if (hasLivePci && (preHostCs0 & USB4_ADP_PCIE_CS_0_PE) && (preDsCs0 & USB4_ADP_PCIE_CS_0_PE)) {
        usb4PortSetConfigured(slot, true);
        slot->tunnelActive = true;
        slot->ltrDirty = true;
        publishDownstreamTbNode(slot, dsRoute, vid, did, rev, dsVer,
                                dsUpPort, dsLane0Cap, dsLane1Port, dsLane1Cap);
        char adoptSummary[200];
        snprintf(adoptSummary, sizeof(adoptSummary),
                 "ACTIVE_ADOPTED hostP%u<->laneP%u<->dsLaneP%u<->dsPcieP%u bonded=%u hostCs0=0x%08x dsCs0=0x%08x",
                 slot->hostPciePort, slot->lane0Port, dsUpPort, dsPcieUpPort,
                 bonded ? 1 : 0, preHostCs0, preDsCs0);
        setProperty(pcieKey, adoptSummary);
        LOG("STAGE 4 PCIE TUNNEL (ADOPTED): %s", adoptSummary);
        return true;
    }
    if (!hasLivePci && ((preHostCs0 & USB4_ADP_PCIE_CS_0_PE) || (preDsCs0 & USB4_ADP_PCIE_CS_0_PE))) {
        uint32_t zero = 0;
        (void)cfgWrite(0, kUSB4SpacePort, slot->hostPciePort,
                       slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &zero, 150);
        (void)cfgWrite(dsRoute, kUSB4SpacePort, dsPcieUpPort,
                       dsPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &zero, 150);
        (void)deactivateHop(0, slot->hostPciePort, USB4_PCI_HOPID);
        (void)deactivateHop(0, slot->lane0Port, USB4_PCI_HOPID);
        LOG("bringUpDownstreamPCIe: bounced dead pre-boot PCIe link on P%02u (hostCs0=0x%08x dsCs0=0x%08x)",
            slot->lane0Port, preHostCs0, preDsCs0);
        setProperty("Stage4_ColdBoot_Reset", "bounced_dead_preboot");
        IOSleep(800);
    }

    // 4 Hop entries (HopID 8, priority 3, weight 1, matching Linux tb_tunnel_alloc_pci + tb_path_activate):
    // Down Hop 0: Host PCIE_DOWN (source) -> Host LANE 0
    bool ok = programHop(0, slot->hostPciePort, USB4_PCI_HOPID,
                         USB4_PCI_HOPID, slot->lane0Port, true,
                         false, 0, true, true);
    // Down Hop 1: Device LANE 0 (internal->dest) -> Device PCIE_UP
    if (ok) {
        ok = programHop(dsRoute, dsUpPort, USB4_PCI_HOPID,
                        USB4_PCI_HOPID, dsPcieUpPort, true,
                        true, dsLaneCred, true, false);
    }
    // Up Hop 0: Device PCIE_UP (source) -> Device LANE 0
    if (ok) {
        ok = programHop(dsRoute, dsPcieUpPort, USB4_PCI_HOPID,
                        USB4_PCI_HOPID, dsUpPort, true,
                        false, 0, true, true);
    }
    // Up Hop 1: Host LANE 0 (internal->dest) -> Host PCIE_DOWN
    if (ok) {
        ok = programHop(0, slot->lane0Port, USB4_PCI_HOPID,
                        USB4_PCI_HOPID, slot->hostPciePort, true,
                        true, hostLaneCred, true, false);
    }
    if (!ok) {
        setProperty(pcieKey, "fail_hop_program");
        return false;
    }

    // Before activating PCIe tunnel, shrink any empty sibling TRP's stale hardware Subordinate Bus
    // so IOPCIFamily's newly assigned bus range for this TRP will never collide with an unplugged sibling!
    shrinkEmptyTRPSubordinate(slot);

    // Activate PCIe Adapters in exact Linux tb_pci_activate() order: dst (PCIE_UP) first, then src (PCIE_DOWN)!
    uint32_t peWord = USB4_ADP_PCIE_CS_0_PE;
    if (!cfgWrite(dsRoute, kUSB4SpacePort, dsPcieUpPort,
                  dsPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &peWord, 200)) {
        setProperty(pcieKey, "fail_enable_ds_pcie_up");
        return false;
    }
    if (!cfgWrite(0, kUSB4SpacePort, slot->hostPciePort,
                  slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &peWord, 200)) {
        setProperty(pcieKey, "fail_enable_host_pcie_down");
        return false;
    }

    usb4PortSetConfigured(slot, true);
    slot->tunnelActive = true;
    slot->ltrDirty = true;
    publishDownstreamTbNode(slot, dsRoute, vid, did, rev, dsVer,
                            dsUpPort, dsLane0Cap, dsLane1Port, dsLane1Cap);
    IOSleep(100);

    // Read back ADP_PCIE_CS_0 on both ends (bit 31 = PE, bits [28:25] = LTSSM)
    uint32_t hostPcieCs0 = 0;
    uint32_t dsPcieCs0   = 0;
    (void)cfgRead(0, kUSB4SpacePort, slot->hostPciePort,
                  slot->hostPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &hostPcieCs0, 150);
    (void)cfgRead(dsRoute, kUSB4SpacePort, dsPcieUpPort,
                  dsPcieCapOff + USB4_ADP_PCIE_CS_0, 1, &dsPcieCs0, 150);

    char pcieSummary[200];
    snprintf(pcieSummary, sizeof(pcieSummary),
             "ACTIVE hostP%u<->laneP%u<->dsLaneP%u<->dsPcieP%u bonded=%u cred=%u/%u hostCs0=0x%08x dsCs0=0x%08x",
             slot->hostPciePort, slot->lane0Port, dsUpPort, dsPcieUpPort,
             bonded ? 1 : 0, hostLaneCred, dsLaneCred, hostPcieCs0, dsPcieCs0);
    setProperty(pcieKey, pcieSummary);
    LOG("STAGE 4 PCIE TUNNEL: %s", pcieSummary);
    return true;
}

bool OpenUSB4::configureHostRouter(uint32_t sw[7], uint8_t upstreamPort) {
    // Matches Linux tb_switch_alloc() + tb_switch_configure():
    // ROUTER_CS_4[31:24] encodes the major version in bits 7:5.
    uint8_t hrVer = static_cast<uint8_t>((sw[4] >> 24) & 0xffU);
    uint8_t cmuv = uint8_t(usb4Cmuv(hrVer,sw[4]));
    fHostVer = hrVer;

    uint32_t newSw[4];
    newSw[0] = (sw[1] & ~((0x3fU << 8) | (0x7U << 20)))
             | ((static_cast<uint32_t>(upstreamPort) & 0x3fU) << 8); // ROUTER_CS_1: upstream_port, depth=0
    newSw[1] = 0;                                                    // ROUTER_CS_2: route_lo = 0
    newSw[2] = USB4_ROUTER_CS_3_V;                                   // ROUTER_CS_3: route_hi = 0, enabled = 1
    newSw[3] = (sw[4] & 0xffff0000U) | (static_cast<uint32_t>(cmuv) << 8) | 0xffU; // ROUTER_CS_4

    bool wrote = cfgWrite(0, kUSB4SpaceSwitch, 0, USB4_ROUTER_CS_1, 4, newSw, 300);
    if (!wrote) {
        LOG("configureHostRouter: cfgWrite(ROUTER_CS_1..4) FAILED");
        setProperty("Stage3_HR_Config", "write_failed");
        return false;
    }
    // NOTE: Linux tb_switch_configure() then calls usb4_switch_setup(sw)
    // (usb4.c). That file is not available in linux_src yet, so it is not
    // ported here.

    if (cfgRead(0, kUSB4SpaceSwitch, 0, 0, 5, sw, 300)) {
        (void)cfgRead(0, kUSB4SpaceSwitch, 0, 5, 2, &sw[5], 200);
        char afterBuf[192];
        snprintf(afterBuf, sizeof(afterBuf),
                 "up=%u cs1=0x%08x cs3=0x%08x cs4=0x%08x cs5=0x%08x cs6=0x%08x",
                 upstreamPort, sw[1], sw[3], sw[4], sw[5], sw[6]);
        setProperty("Stage3_HR_After", afterBuf);
        setProperty("Stage3_HR_Config", "configured_ok");
        LOG("configureHostRouter: SUCCESS! %s", afterBuf);
        return true;
    }
    setProperty("Stage3_HR_Config", "reread_failed");
    return false;
}

// Read-only link-layer/training diagnostics for PHY power, lane adapter state,
// target/current speed+width, lane bonding and USB4 port CS_18/CS_19. Safe in
// ICM mode (no router writes) and used to trace link negotiation/training.
void OpenUSB4::publishLinkDiagnostics(const char *tag) {
    if (!fRingsStarted || !fBar0Base || !tag) {
        return;
    }
    char buf[1024];
    int pos = 0;

    uint32_t sw[5] = {0};
    if (cfgRead(0, kUSB4SpaceSwitch, 0, 0, 5, sw, 120)) {
        pos = snprintf(buf, sizeof(buf), "sw_en=%u up=%u cmuv=0x%02x",
                       (sw[3] & USB4_ROUTER_CS_3_V) ? 1 : 0,
                       (sw[1] >> 8) & 0x3fU, (sw[4] >> 8) & 0xffU);
    } else {
        pos = snprintf(buf, sizeof(buf), "sw=err");
    }
    if (pos < 0) pos = 0;

    auto appendLane = [&](const char *name, uint8_t port, uint8_t capOff,
                          uint32_t *outCs0, uint32_t *outCs1) {
        if (pos >= static_cast<int>(sizeof(buf)) - 1 || !port || !capOff) {
            return;
        }
        size_t rem = sizeof(buf) - static_cast<size_t>(pos);
        uint32_t lc[2] = {0, 0};
        if (!cfgRead(0, kUSB4SpacePort, port, capOff, 2, lc, 120) || lc[0]==~0u || lc[1]==~0u) {
            int n = snprintf(buf + pos, rem, " %s=err", name);
            if (n > 0 && static_cast<size_t>(n) < rem) pos += n;
            return;
        }
        if (outCs0) *outCs0 = lc[0];
        if (outCs1) *outCs1 = lc[1];
        uint32_t st   = (lc[1] >> 26) & 0xfU;
        uint32_t cSpd = (lc[1] >> 16) & 0xfU;
        uint32_t cWid = (lc[1] >> 20) & 0x3fU;
        uint32_t sSpd = (lc[0] >> 16) & 0xfU;
        uint32_t sWid = (lc[0] >> 20) & 0x3fU;
        if (fPhoenix && fXdUp && port==fXdRoute && st==2 && !fDeparted && fPeerGeneration==fPortGeneration)
            updatePeerRate(lc[1]);
        uint32_t tSpd = lc[1] & 0xfU;
        uint32_t tWid = (lc[1] >> 4) & 0x3U;
        uint32_t ld = (lc[1] & USB4_LANE_CS_1_LD) ? 1 : 0;
        uint32_t lb = (lc[1] & USB4_LANE_CS_1_LB) ? 1 : 0;
        int n = snprintf(buf + pos, rem,
                         " %s:p%u st=%u(%s) spd=0x%x w=%u sup=0x%x/0x%x tgt=0x%x/%u ld=%u lb=%u raw0=0x%08x raw1=0x%08x",
                         name, port, st, usb4LaneStateName(st), cSpd, cWid,
                         sSpd, sWid, tSpd, tWid, ld, lb, lc[0], lc[1]);
        if (n > 0 && static_cast<size_t>(n) < rem) pos += n;
    };

    for (uint8_t i = 0; i < fPortCount && i < MAX_USB4_PORTS; i++) {
        USB4PortSlot *s = &fPorts[i];
        if (!s->lane0Port || !s->lane0CapOff) {
            continue;
        }
        char n0[12], n1[12];
        snprintf(n0, sizeof(n0), "s%uL0", i);
        appendLane(n0, s->lane0Port, s->lane0CapOff, &s->lane0CS0, &s->lane0CS1);
        if (s->lane0CS0) {
            s->lane0SupSpeed = (s->lane0CS0 >> 16) & 0xfU;
            s->lane0SupWidth = (s->lane0CS0 >> 20) & 0x3fU;
        }
        if (s->lane0CS1) {
            s->lastLaneState = static_cast<uint8_t>((s->lane0CS1 >> 26) & 0xfU);
        }
        if (s->lane1Port && s->lane1CapOff) {
            snprintf(n1, sizeof(n1), "s%uL1", i);
            appendLane(n1, s->lane1Port, s->lane1CapOff, &s->lane1CS0, &s->lane1CS1);
            if (s->lane1CS0) {
                s->lane1SupSpeed = (s->lane1CS0 >> 16) & 0xfU;
                s->lane1SupWidth = (s->lane1CS0 >> 20) & 0x3fU;
            }
        }
        if (s->usb4CapOff && pos < static_cast<int>(sizeof(buf)) - 1) {
            size_t rem = sizeof(buf) - static_cast<size_t>(pos);
            uint32_t cs18 = 0, cs19 = 0;
            (void)cfgRead(0, kUSB4SpacePort, s->lane0Port, s->usb4CapOff + USB4_PORT_CS_18, 1, &cs18, 100);
            (void)cfgRead(0, kUSB4SpacePort, s->lane0Port, s->usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 100);
            int n = snprintf(buf + pos, rem,
                             " u4[cs18=0x%08x BE=%u TCM=%u cs19=0x%08x PC=%u DPR=%u]",
                             cs18, (cs18 & USB4_PORT_CS_18_BE) ? 1 : 0,
                             (cs18 & USB4_PORT_CS_18_TCM) ? 1 : 0,
                             cs19, (cs19 & USB4_PORT_CS_19_PC) ? 1 : 0,
                             (cs19 & USB4_PORT_CS_19_DPR) ? 1 : 0);
            if (n > 0 && static_cast<size_t>(n) < rem) pos += n;
        }
    }

    setProperty("Stage8_Link", buf);
    if (!fLinkDiagValid || strcmp(buf, fLinkDiagLast) != 0) {
        snprintf(fLinkDiagLast, sizeof(fLinkDiagLast), "%s", buf);
        fLinkDiagValid = true;
        char key[64];
        snprintf(key, sizeof(key), "Stage8_Link_%s", tag);
        setProperty(key, buf);
        LOG("LINK[%s]: %s", tag, buf);
    }
}

// Populate deterministic local XDomain UUID for the Host Router:
// - Integrated Intel (ICL/TGL/ADL/RPL/MTL/ARL/LNL/PTL): Linux icm_icl_set_uuid()
//   uses VS_CAP_10/11 + 0xffffffff x2.
// - Discrete controllers (Maple Ridge): no VS_CAP_10/11; Linux tb_switch_set_uuid()
//   derives UUID from USB4 ROUTER_CS_7..8 UID + 0xffffffff x2.
void OpenUSB4::initLocalHostUuid(uint16_t vid, uint16_t did) {
    if (fIsDiscrete || fPhoenix) {
        uint64_t hostUid = readRouterUID(0, vid, did, true);
        // readRouterUID() packs ROUTER_CS_7 in [63:32] and ROUTER_CS_8 in [31:0];
        // place ROUTER_CS_7 in uuid[0] and ROUTER_CS_8 in uuid[1] matching Linux
        // usb4_switch_read_uid() + tb_switch_set_uuid().
        uint32_t w0 = static_cast<uint32_t>((hostUid >> 32) & 0xffffffffU);
        uint32_t w1 = static_cast<uint32_t>(hostUid & 0xffffffffU);
        memcpy(fSwCmLocalUuid, &w0, 4);
        memcpy(fSwCmLocalUuid + 4, &w1, 4);
        memset(fSwCmLocalUuid + 8, 0xff, 8);
    } else if (fPCIDevice) {
        uint32_t c10 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_10);
        uint32_t c11 = fPCIDevice->configRead32(NHI_CFG_VS_CAP_11);
        memcpy(fSwCmLocalUuid, &c10, 4);
        memcpy(fSwCmLocalUuid + 4, &c11, 4);
        memset(fSwCmLocalUuid + 8, 0xff, 8);
    } else {
        return;
    }
    if (!fXdUp) {
        memcpy(fXdLocalUuid, fSwCmLocalUuid, 16);
        memcpy(fXdRootUuid, fSwCmLocalUuid, 16);
    }
}

// Firmware ICM path: the ICM firmware owns link/tunnel management, so only
// read the host router configuration space (like Linux tb_switch_alloc() in
// ICM mode) and publish reporting nodes. Never write ROUTER_CS_*/lane state.
bool OpenUSB4::enumerateHostRouterICM() {
    uint32_t sw[7] = {0};
    uint32_t firstDw = 0;
    uint8_t upstreamPort = 0;
    bool ok = false;

    for (int attempt = 0; attempt < 5; attempt++) {
        if (cfgRead(0, kUSB4SpaceSwitch, 0, 0, 1, &firstDw, 250, &upstreamPort)) {
            ok = true;
            break;
        }
        IOSleep(100);
    }
    if (!ok) {
        setProperty("Stage2_HostRouter_Status", "timeout");
        publishStage2Diag("HR_Fail");
        return false;
    }

    (void)cfgRead(0, kUSB4SpaceSwitch, 0, 0, 5, sw, 400);
    (void)cfgRead(0, kUSB4SpaceSwitch, 0, 5, 2, &sw[5], 200);

    uint16_t vid     = static_cast<uint16_t>(sw[0] & 0xffffU);
    uint16_t did     = static_cast<uint16_t>((sw[0] >> 16) & 0xffffU);
    uint8_t upPort   = static_cast<uint8_t>((sw[1] >> 8) & 0x3fU);
    uint8_t rev      = static_cast<uint8_t>((sw[1] >> 24) & 0xffU);
    uint8_t tbVer    = static_cast<uint8_t>((sw[4] >> 24) & 0xffU);
    fHostUpPort = upPort;
    fRouterVendor=vid;fRouterDevice=did;fRouterRevision=rev;
    initLocalHostUuid(vid, did);
    bool enabled     = (sw[3] & USB4_ROUTER_CS_3_V) != 0;

    setProperty("Stage2_HostRouter_Status", "ok");
    char hrSummary[192];
    snprintf(hrSummary, sizeof(hrSummary),
             "ICM VID=0x%04x DID=0x%04x up=%u rev=0x%02x en=%u ver=0x%02x",
             vid, did, upPort, rev, enabled ? 1 : 0, tbVer);
    setProperty("Stage2_HostRouter", hrSummary);
    LOG("ICM HOST ROUTER: %s", hrSummary);

    fHostVer = tbVer;

    // Read-only port scan for System Information reporting (no writes: the
    // firmware ICM owns all link/tunnel state).
    bzero(fPorts, sizeof(fPorts));
    fPortCount = 0;
    uint8_t maxPort = static_cast<uint8_t>((sw[1] >> 14) & 0x3fU);
    uint8_t limit = (maxPort > 32) ? 32 : maxPort;
    uint8_t pcieDownPorts[MAX_USB4_PORTS] = {0};
    uint8_t pcieDownCaps[MAX_USB4_PORTS]  = {0};
    uint8_t pcieDownCount = 0;
    for (uint8_t p = 1; p <= limit; p++) {
        uint32_t ph[8] = {0};
        if (!cfgRead(0, kUSB4SpacePort, p, 0, 8, ph, 150)) {
            continue;
        }
        uint8_t pCap   = static_cast<uint8_t>(ph[1] & 0xffU);
        uint32_t pType = ph[2] & 0xffffffU;
        if (pType == kUSB4PortInactive) {
            continue;
        }
        char pCaps[96];
        uint8_t laneCapOff = 0, adapCapOff = 0, usb4CapOff = 0;
        dumpCapList(0, kUSB4SpacePort, p, pCap, pCaps, sizeof(pCaps),
                    &laneCapOff, &adapCapOff, &usb4CapOff);
        if (pType == kUSB4PortLane && laneCapOff != 0) {
            uint32_t lc[2] = {0};
            uint8_t laneState = 0xff;
            uint32_t maxInHop = ph[5] & 0x7ffU;
            if ((p % 2 == 1) && maxInHop >= 1 && maxInHop <= 0x3ffU) {
                fLocalMaxHop = maxInHop;
            }
            if (cfgRead(0, kUSB4SpacePort, p, laneCapOff, 2, lc, 150)) {
                laneState = static_cast<uint8_t>((lc[1] >> 26) & 0xfU);
            }
            if ((p % 2 == 1) && fPortCount < MAX_USB4_PORTS) {
                fPorts[fPortCount].lane0Port = p;
                fPorts[fPortCount].lane0CapOff = laneCapOff;
                fPorts[fPortCount].usb4CapOff = usb4CapOff;
                fPorts[fPortCount].lastLaneState = laneState;
                fPortCount++;
            } else if ((p % 2 == 0) && fPortCount > 0 &&
                       fPorts[fPortCount - 1].lane0Port == p - 1) {
                fPorts[fPortCount - 1].lane1Port = p;
                fPorts[fPortCount - 1].lane1CapOff = laneCapOff;
            }
        } else if (pType == kUSB4PortPCIeDown && pcieDownCount < MAX_USB4_PORTS) {
            pcieDownPorts[pcieDownCount] = p;
            pcieDownCaps[pcieDownCount]  = adapCapOff;
            pcieDownCount++;
        }
        char key[32];
        char val[240];
        snprintf(key, sizeof(key), "Stage2_Port_%02u", p);
        snprintf(val, sizeof(val), "%s(0x%06x) caps=[%s]",
                 usb4PortTypeName(pType), pType, pCaps);
        setProperty(key, val);
    }
    for (uint8_t i = 0; i < fPortCount && i < pcieDownCount; i++) {
        fPorts[i].hostPciePort   = pcieDownPorts[i];
        fPorts[i].hostPcieCapOff = pcieDownCaps[i];
    }
    publishHostTbTopology(vid, did, rev, upPort, tbVer);
    publishLinkDiagnostics("ICM_Init");
    if (fIsDiscrete && fIcmOps != kUSB4IcmOpsAlpineRidge) {
        icmReportDownstream("ICM_Init");
    }
    return true;
}

bool OpenUSB4::enumerateHostRouter() {
    uint32_t sw[7] = {0};
    uint32_t firstDw = 0;
    uint8_t upstreamPort = 0;

    // After _PS0 + _SB._OSC USB4 Grant + ForcePower/LTR, retry up to 5 times while firmware hands off
    // NOTE: do NOT override fUseZeroSof here; caller controls SOF=0 vs SOF=PDF retries.
    bool ok = false;
    for (int attempt = 0; attempt < 5; attempt++) {
        if (cfgRead(0, kUSB4SpaceSwitch, 0, 0, 1, &firstDw, 250, &upstreamPort)) {
            ok = true;
            break;
        }
        IOSleep(100);
    }

    if (ok) {
        ok = cfgRead(0, kUSB4SpaceSwitch, 0, 0, 5, sw, 400);
    }

    if (!ok) {
        LOG("enumerateHostRouter: FAILED (TX_CP=0x%08x RX_CP=0x%08x diag=%s)",
            readMMIO32(NHI_REG_TX_RING_BASE + 8),
            readMMIO32(NHI_REG_RX_RING_BASE + 8),
            fLastCfgDiag);
        setProperty("Stage2_HostRouter_Status", "timeout");
        setProperty("Stage2_Fail_LastCfgDiag", fLastCfgDiag);
        publishHexProp("Stage2_Fail_TX_CP", readMMIO32(NHI_REG_TX_RING_BASE + 8), 32);
        publishHexProp("Stage2_Fail_RX_CP", readMMIO32(NHI_REG_RX_RING_BASE + 8), 32);
        publishStage2Diag("HR_Fail");
        return false;
    }

    (void)cfgRead(0, kUSB4SpaceSwitch, 0, 5, 2, &sw[5], 200);

    setProperty("Stage2_HR_UpstreamPort", (uint64_t)upstreamPort, 32);
    publishHexProp("Stage2_TX_CP_After", readMMIO32(NHI_REG_TX_RING_BASE + 8), 32);
    publishHexProp("Stage2_RX_CP_After", readMMIO32(NHI_REG_RX_RING_BASE + 8), 32);

    char beforeBuf[192];
    snprintf(beforeBuf, sizeof(beforeBuf),
             "cs1=0x%08x cs3=0x%08x cs4=0x%08x cs5=0x%08x cs6=0x%08x",
             sw[1], sw[3], sw[4], sw[5], sw[6]);
    setProperty("Stage3_HR_Before", beforeBuf);

    // Stage 3A: Configure Host Router (upstream_port, enabled=1, cmuv=0x20/0x10, plug_events_delay=0xff)
    if (fPhoenix && (sw[0]!=firstDw || sw[0]==0 || sw[0]==~0U || (sw[4]>>24)<0x10 || (sw[4]>>24)>0x20 ||
        upstreamPort>((sw[1]>>14)&63))) return false;
    if (!configureHostRouter(sw, upstreamPort) && fPhoenix) return false;

    uint16_t vid     = static_cast<uint16_t>(sw[0] & 0xffffU);
    uint16_t did     = static_cast<uint16_t>((sw[0] >> 16) & 0xffffU);
    uint8_t firstCap = static_cast<uint8_t>(sw[1] & 0xffU);
    uint8_t upPort   = static_cast<uint8_t>((sw[1] >> 8) & 0x3fU);
    uint8_t maxPort  = static_cast<uint8_t>((sw[1] >> 14) & 0x3fU);
    uint8_t rev      = static_cast<uint8_t>((sw[1] >> 24) & 0xffU);
    bool enabled     = (sw[3] & USB4_ROUTER_CS_3_V) != 0;
    uint8_t cmuv     = static_cast<uint8_t>((sw[4] >> 8) & 0xffU);
    uint8_t tbVer    = static_cast<uint8_t>((sw[4] >> 24) & 0xffU);
    fHostUpPort = upPort;
    fRouterVendor=vid;fRouterDevice=did;fRouterRevision=rev;
    initLocalHostUuid(vid, did);

    LOG("HOST ROUTER SUCCESS! VID=0x%04x DID=0x%04x maxPort=%u up=%u cap=0x%02x rev=0x%02x en=%u cmuv=0x%02x ver=0x%02x",
        vid, did, maxPort, upPort, firstCap, rev, enabled ? 1 : 0, cmuv, tbVer);

    setProperty("Stage2_HostRouter_Status", "ok");
    char hrSummary[192];
    snprintf(hrSummary, sizeof(hrSummary),
             "VID=0x%04x DID=0x%04x maxPort=%u up=%u cap=0x%02x rev=0x%02x en=%u cmuv=0x%02x ver=0x%02x",
             vid, did, maxPort, upPort, firstCap, rev, enabled ? 1 : 0, cmuv, tbVer);
    setProperty("Stage2_HostRouter", hrSummary);

    char hrCaps[128];
    dumpCapList(0, kUSB4SpaceSwitch, 0, firstCap, hrCaps, sizeof(hrCaps));
    if (hrCaps[0] != '\0') {
        setProperty("Stage3_HR_Caps", hrCaps);
    }

    teardownHostTbTopology();
    for (uint8_t i = 0; i < MAX_USB4_PORTS; i++) {
        OSSafeReleaseNULL(fPorts[i].trpBridge);
    }
    bzero(fPorts, sizeof(fPorts));
    fPortCount = 0;
    uint8_t pcieDownPorts[MAX_USB4_PORTS] = {0};
    uint8_t pcieDownCaps[MAX_USB4_PORTS]  = {0};
    uint8_t pcieDownCount = 0;

    uint8_t limit = (maxPort > 32) ? 32 : maxPort;
    for (uint8_t p = 1; p <= limit; p++) {
        uint32_t ph[8] = {0};
        if (!cfgRead(0, kUSB4SpacePort, p, 0, 8, ph, 150)) {
            continue;
        }
        uint16_t pVid  = static_cast<uint16_t>(ph[0] & 0xffffU);
        uint16_t pDid  = static_cast<uint16_t>((ph[0] >> 16) & 0xffffU);
        uint8_t pCap   = static_cast<uint8_t>(ph[1] & 0xffU);
        uint32_t pType = ph[2] & 0xffffffU;
        uint8_t pNum   = static_cast<uint8_t>((ph[3] >> 20) & 0x3fU);
        uint16_t inHop = static_cast<uint16_t>(ph[5] & 0x7ffU);
        uint16_t outHop= static_cast<uint16_t>((ph[5] >> 11) & 0x7ffU);

        if (pType == kUSB4PortInactive) {
            continue;
        }

        char pCaps[96];
        uint8_t laneCapOff = 0;
        uint8_t adapCapOff = 0;
        uint8_t usb4CapOff = 0;
        dumpCapList(0, kUSB4SpacePort, p, pCap, pCaps, sizeof(pCaps), &laneCapOff, &adapCapOff, &usb4CapOff);
        if (fPhoenix && adapCapOff) {
            if (pType==kUSB4PortUSB3Down && !fUSBHost.port) fUSBHost={p,adapCapOff};
            if (pType==kUSB4PortDPIn && !fDPHost.port) fDPHost={p,adapCapOff};
        }

        char extra[96] = "";
        uint8_t laneState = 0xff;

        if (pType == kUSB4PortLane && laneCapOff != 0) {
            uint32_t lc[2] = {0};
            if (cfgRead(0, kUSB4SpacePort, p, laneCapOff, 2, lc, 150)) {
                if (lc[1] & USB4_LANE_CS_1_LD) {
                    lc[1] &= ~USB4_LANE_CS_1_LD;
                    (void)cfgWrite(0, kUSB4SpacePort, p, laneCapOff + USB4_LANE_ADP_CS_1, 1, &lc[1], 120);
                    (void)cfgRead(0, kUSB4SpacePort, p, laneCapOff, 2, lc, 150);
                }
                uint32_t state = (lc[1] >> 26) & 0xfU;
                uint32_t speed = (lc[1] >> 16) & 0xfU;
                uint32_t width = (lc[1] >> 20) & 0x3fU;
                laneState = static_cast<uint8_t>(state);
                snprintf(extra, sizeof(extra), " st=%u(%s) spd=%u w=%u",
                         state, usb4LaneStateName(state), speed, width);
            }
            if (phoenix::primaryLane(fPhoenix,p,usb4CapOff) && fPortCount < MAX_USB4_PORTS) {
                if (inHop >= 1 && inHop <= 0x3ffU) {
                    fLocalMaxHop = inHop;
                }
                fPorts[fPortCount].lane0Port = p;
                fPorts[fPortCount].lane0CapOff = laneCapOff;
                fPorts[fPortCount].usb4CapOff = usb4CapOff;
                fPorts[fPortCount].lastLaneState = laneState;
                if (usb4CapOff != 0) {
                    uint32_t cs18 = 0, cs19 = 0;
                    (void)cfgRead(0, kUSB4SpacePort, p, usb4CapOff + USB4_PORT_CS_18, 1, &cs18, 120);
                    (void)cfgRead(0, kUSB4SpacePort, p, usb4CapOff + USB4_PORT_CS_19, 1, &cs19, 120);
                    char uKey[40], uVal[96];
                    snprintf(uKey, sizeof(uKey), "Stage2_Port_%02u_USB4", p);
                    snprintf(uVal, sizeof(uVal), "cap=0x%02x cs18=0x%08x cs19=0x%08x lc1=0x%08x",
                             usb4CapOff, cs18, cs19, lc[1]);
                    setProperty(uKey, uVal);
                }
                fPortCount++;
            } else if ((fPhoenix || p % 2 == 0) && fPortCount > 0 &&
                       fPorts[fPortCount - 1].lane0Port == p - 1) {
                fPorts[fPortCount - 1].lane1Port = p;
                fPorts[fPortCount - 1].lane1CapOff = laneCapOff;
            }
        } else if (pType == kUSB4PortPCIeDown && pcieDownCount < MAX_USB4_PORTS) {
            pcieDownPorts[pcieDownCount] = p;
            pcieDownCaps[pcieDownCount]  = adapCapOff;
            pcieDownCount++;
        }

        char key[32];
        char val[240];
        snprintf(key, sizeof(key), "Stage2_Port_%02u", p);
        snprintf(val, sizeof(val), "%s(0x%06x) vid=0x%04x did=0x%04x pnum=%u hops=%u/%u caps=[%s]%s",
                 usb4PortTypeName(pType), pType, pVid, pDid, pNum, inHop, outHop, pCaps, extra);
        setProperty(key, val);
        LOG("  Port %02u: %s", p, val);
    }

    // Pair discovered USB4 Lane slots with Host PCIE_DOWN ports (Port 1/2 <-> Port 8, Port 3/4 <-> Port 9)
    for (uint8_t i = 0; i < fPortCount && i < pcieDownCount; i++) {
        fPorts[i].hostPciePort   = pcieDownPorts[i];
        fPorts[i].hostPcieCapOff = pcieDownCaps[i];
    }
    if (fPhoenix && (fPortCount!=1 || !enabled || upPort!=upstreamPort)) return false;
    if (fPhoenix && pcieDownCount!=1) fPhoenixTunnel=false;
    discoverTRPBridges();
    publishHostTbTopology(vid, did, rev, upPort, tbVer);
    if (fPhoenix && (!fTbRootSwitch || !fTbLocalNode || !fPorts[0].hostLane0Node)) return false;

    // Defer cold-boot / post-wake downstream PCIe bring-up to pollTimerFired (1.5s)
    // so TRP0/TRP1 hot-plug interrupts and any BIOS pre-boot PCIe children are settled first.
    return true;
}

bool OpenUSB4::installInterruptSources() {
    if (fInterruptSource) {
        return true; // Already installed
    }
    fWorkLoop = IOWorkLoop::workLoop();
    if (!fWorkLoop) {
        return false;
    }

    int msiIndex = -1;
    int msiType = 0;
    for (int i = 0; i < 8; i++) {
        int intType = 0;
        if (fPCIDevice->getInterruptType(i, &intType) != kIOReturnSuccess) {
            break;
        }
        if (intType & kIOInterruptTypePCIMessaged) {
            msiIndex = i;
            msiType = intType;
            break;
        }
    }

    if (msiIndex < 0) {
        if (fPhoenix) return false;
        LOG("installInterruptSources: no MSI interrupt found, falling back to index 0");
        msiIndex = 0;
        (void)fPCIDevice->getInterruptType(0, &msiType);
    }
    // IOKit interrupt index 0 is INTx, index >= 1 is MSI/MSI-X vector (index - 1).
    // Re-program the NHI INT_VEC_ALLOC registers with the vector actually granted.
    if (fPhoenix && msiIndex!=1) return false;
    fIcmMsiVector = (msiIndex >= 1 && msiIndex <= 16) ? static_cast<uint8_t>(msiIndex - 1) : 0U;
    (void)programRing0InterruptVector();

    fInterruptSource = IOInterruptEventSource::interruptEventSource(
        this,
        &OpenUSB4::interruptOccurred,
        fPCIDevice,
        msiIndex);
    if (!fInterruptSource) {
        LOG("installInterruptSources: interruptEventSource failed");
        return false;
    }

    if (fWorkLoop->addEventSource(fInterruptSource) != kIOReturnSuccess) {
        LOG("installInterruptSources: addEventSource failed");
        OSSafeReleaseNULL(fInterruptSource);
        return false;
    }

    fHotPlugTimer = IOTimerEventSource::timerEventSource(this, &OpenUSB4::hotPlugTimerFired);
    if (fHotPlugTimer) {
        if (fWorkLoop->addEventSource(fHotPlugTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fHotPlugTimer);
        }
    }

    fPollTimer = IOTimerEventSource::timerEventSource(this, &OpenUSB4::pollTimerFired);
    if (fPollTimer) {
        if (fWorkLoop->addEventSource(fPollTimer) == kIOReturnSuccess) {
            fBootSettling = true;
            fBootSettleTicks = 0;
            setProperty("Stage5_PowerMode", "boot_settle");
            // Do not arm the poll timer yet: Linux starts tb_domain_add()
            // (control rings + ICM_DRIVER_READY) before running any workqueue
            // reconciliation. setupInterrupts() arms it once rings are live.
        } else {
            OSSafeReleaseNULL(fPollTimer);
        }
    }

    // Keep the IOKit event source disabled during synchronous Stage 2 polling
    // to avoid racing with cfgRead()/icmDriverReady() on fRxNext.
    fInterruptSource->disable();

    fXdTimer = IOTimerEventSource::timerEventSource(this, &OpenUSB4::xdTimerThunk);
    if (fXdTimer) {
        if (fWorkLoop->addEventSource(fXdTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fXdTimer);
        }
    }

    fNetPollTimer = IOTimerEventSource::timerEventSource(this, &OpenUSB4::netPollThunk);
    if (fNetPollTimer) {
        if (fWorkLoop->addEventSource(fNetPollTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fNetPollTimer);
        }
    }

    setProperty("Stage2_MSI_Index", (uint64_t)msiIndex, 32);
    setProperty("Stage2_MSI_Vector", (uint64_t)fIcmMsiVector, 32);
    publishHexProp("Stage2_MSI_Type", static_cast<uint32_t>(msiType), 32);
    LOG("installInterruptSources: MSI index=%d vector=%u type=0x%x installed (disabled)",
        msiIndex, fIcmMsiVector, msiType);
    return true;
}

// Linux nhi_probe(): interrupt sources are allocated/registered once before
// ForcePower and tb_ctl_start(). This final step only unmasks the control ring
// interrupt, drains completions that arrived while masked, enables the MSI
// event source, and starts the one-shot ICM rescan timer (Linux
// icm_rescan_work, 500 ms) after the control rings are live.
bool OpenUSB4::setupInterrupts() {
    if (ringBlocked()) return false;
    if (!fInterruptSource) {
        LOG("setupInterrupts: interrupt source missing");
        return false;
    }

    enableInterruptsHardware();
    // Drain anything that completed before interrupts are unmasked (avoids lost events)
    (void)drainRxRing();
    fInterruptSource->enable();
    if (fPollTimer) {
        fPollTimer->setTimeoutMS(500);
    }
    LOG("setupInterrupts: MSI enabled");
    return true;
}

void OpenUSB4::enableInterruptsHardware() {
    if (fPhoenix) {
        if (ringBlocked() || fSleeping) return;
        phoenixClear();
        writeMMIO32(NHI_REG_RING_INTERRUPT_BASE,phoenix::irqMask(fNetRingStarted));
        if (fNetRingStarted) {tbipReclaimTx();if (fNetPollTimer) fNetPollTimer->setTimeoutMS(0);}
        (void)readMMIO32(NHI_REG_RING_INTERRUPT_BASE);
        return;
    }
    if (!fBar0Base || fHopCount == 0 || fHopCount > 64) {
        return;
    }
    // Clear all pending notify registers before unmasking
    uint32_t notifyRegs = (31U + 3U * fHopCount) / 32U;
    for (uint32_t r = 0; r < notifyRegs; r++) {
        (void)readMMIO32(NHI_REG_RING_NOTIFY_BASE + r * 4);
    }

    // Unmask RX Ring 0 interrupt: bit index = fHopCount (TX is [0..hop-1], RX is [hop..2*hop-1])
    uint32_t rxBit = fHopCount;
    uint32_t regOff = NHI_REG_RING_INTERRUPT_BASE + (rxBit / 32U) * 4U;
    uint32_t mask = readMMIO32(regOff);
    mask |= (1U << (rxBit % 32U));
    writeMMIO32(regOff, mask);
    publishHexProp("Stage2_RX0_IRQ_Mask", mask, 32);
}

void OpenUSB4::setRx0InterruptMask(bool enable) {
    if (fPhoenix) {
        if (!fPhoenixOwned || !fInterruptSource || fSleeping || (enable && ringBlocked())) return;
        if (!enable) { phoenixMask(); fInterruptSource->disable(); }
        else { enableInterruptsHardware(); (void)drainRxRing(); fInterruptSource->enable(); }
        return;
    }
    if (!fBar0Base || fHopCount == 0 || fHopCount > 64) {
        return;
    }
    uint32_t rxBit = fHopCount;
    uint32_t regOff = NHI_REG_RING_INTERRUPT_BASE + (rxBit / 32U) * 4U;
    uint32_t bitMask = (1U << (rxBit % 32U));

    if (!enable) {
        // Mask RX0 in hardware FIRST so synchronous cfgRead/cfgWrite never triggers spurious MSIs
        uint32_t mask = readMMIO32(regOff);
        mask &= ~bitMask;
        writeMMIO32(regOff, mask);
        (void)readMMIO32(regOff); // flush posted MMIO write
        if (fInterruptSource) {
            fInterruptSource->disable();
        }
        return;
    }

    // Drain any async event that arrived while masked, clear sync notify bits, then re-enable RX0 IRQ
    (void)drainRxRing();
    uint32_t notifyRegs = (31U + 3U * fHopCount) / 32U;
    for (uint32_t r = 0; r < notifyRegs; r++) {
        (void)readMMIO32(NHI_REG_RING_NOTIFY_BASE + r * 4);
    }
    uint32_t mask = readMMIO32(regOff);
    mask |= bitMask;
    writeMMIO32(regOff, mask);
    if (fInterruptSource) {
        fInterruptSource->enable();
    }
    // Race-free second drain in case a packet arrived between initial drain and hardware unmask.
    // Also drain Ring 1 (TBIP) because reading NHI_REG_RING_NOTIFY_BASE above auto-clears all rings.
    (void)drainRxRing();
    if (fNetRingStarted) {
        tbipReclaimTx();
        (void)tbipPoll(64);
    }
}

void OpenUSB4::scheduleWatchdog() {
    if (fPhoenix && fRestartPending && fPollTimer && !fSleeping) {fPollTimer->setTimeoutMS(250);return;}
    if (!fPollTimer || fBootSettling) {
        return;
    }
    if (fIsDiscrete && fIcmOps != kUSB4IcmOpsAlpineRidge && fIcmMode) {
        setProperty("Stage5_PowerMode", "discrete_icm_poll");
        fPollTimer->setTimeoutMS(5000); // 5s discrete ICM read-only topology sync (Maple Ridge)
        return;
    }
    bool anyActive = false;
    for (uint8_t i = 0; i < fPortCount; i++) {
        if (fPorts[i].tunnelActive || fPorts[i].xdomainActive) {
            anyActive = true;
            break;
        }
    }
    if (anyActive) {
        setProperty("Stage5_PowerMode", "event_driven_active");
        fPollTimer->setTimeoutMS(30000); // 30s active safety watchdog (zero spurious MSI)
    } else {
        setProperty("Stage5_PowerMode", "event_driven_idle");
        fPollTimer->setTimeoutMS(fPhoenix ? phoenix::idleDelay(fIdleChecks) : 60000);
    }
}

IOReturn OpenUSB4::quiesceAction(OSObject *owner,void *,void *,void *,void *) {
    auto self=OSDynamicCast(OpenUSB4,owner);
    if (!self) return kIOReturnBadArgument;
    if (self->fInterruptSource) self->fInterruptSource->disable();
    if (self->fXdTimer) self->fXdTimer->cancelTimeout();
    if (self->fNetPollTimer) self->fNetPollTimer->cancelTimeout();
    if (self->fPollTimer) self->fPollTimer->cancelTimeout();
    if (self->fHotPlugTimer) self->fHotPlugTimer->cancelTimeout();
    self->fTransactionDeadline=0;
    self->fTbipTearDownPending=false;
    self->fTbipStartLoginPending=false;
    self->fXdPendLinkReq=false;
    __atomic_store_n(&self->fNetworkEvent,0u,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

void OpenUSB4::teardownInterrupts() {
    if (fPhoenix) stopWatchingPci();
    if (fPhoenix && fWorkLoop) fWorkLoop->runAction(quiesceAction,this);
    if (fPhoenix) {if (fPCIDevice && !fPCIDevice->isInactive()) phoenixMask();}
    else if (fBar0Base && fHopCount > 0 && fHopCount <= 64) {
        uint32_t intRegs = (31U + 2U * fHopCount) / 32U;
        for (uint32_t r = 0; r < intRegs; r++) {
            writeMMIO32(NHI_REG_RING_INTERRUPT_BASE + r * 4, 0);
        }
    }
    if (fXdTimer) {
        fXdTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fXdTimer);
        }
        OSSafeReleaseNULL(fXdTimer);
    }
    if (fNetPollTimer) {
        fNetPollTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fNetPollTimer);
        }
        OSSafeReleaseNULL(fNetPollTimer);
    }
    if (fPollTimer) {
        fPollTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fPollTimer);
        }
        OSSafeReleaseNULL(fPollTimer);
    }
    if (fHotPlugTimer) {
        fHotPlugTimer->cancelTimeout();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fHotPlugTimer);
        }
        OSSafeReleaseNULL(fHotPlugTimer);
    }
    if (fInterruptSource) {
        fInterruptSource->disable();
        if (fWorkLoop) {
            fWorkLoop->removeEventSource(fInterruptSource);
        }
        OSSafeReleaseNULL(fInterruptSource);
    }
    OSSafeReleaseNULL(fWorkLoop);
}

uint32_t OpenUSB4::drainRxRing() {
    Owner69 owner69(fPhoenix?&ringOwner69:nullptr);
    if(fPhoenix && (!owner69.slot || fSleeping))return 0;
    return drainOwned();
}
uint32_t OpenUSB4::drainOwned() {
    if (!fRingsStarted || ringBlocked()) {
        return 0;
    }
    dispatchDeferredIcmEvent();
    uint32_t drained = 0;
    for (uint32_t n = 0; n < CTRL_RX_RING_SIZE; n++) {
        memoryBarrier();
        uint32_t meta = fRxRing[fRxNext].meta;
        if (!(nhiDescFlags(meta) & NHI_DESC_FLAG_COMPLETED)) {
            break;
        }
        uint16_t idx = fRxNext;
        fRxNext = (fRxNext + 1) % CTRL_RX_RING_SIZE;
        drained++;

        uint32_t len = nhiDescLength(meta);
        uint8_t pdf = nhiDescEOF(meta);
        const uint8_t *rxBuf = fRxBufVirt + static_cast<size_t>(idx) * CTRL_FRAME_SIZE;

        if (len >= 12 && (len % 4) == 0 && len <= CTRL_FRAME_SIZE) {
            const uint32_t *beWords = reinterpret_cast<const uint32_t *>(rxBuf);
            uint32_t wordsNoCrc = (len / 4) - 1;
            if (!fPhoenix || (len>=16 && usb4Crc32c(rxBuf,len-4)==OSSwapBigToHostInt32(beWords[wordsNoCrc])))
                handleAsyncPacket(pdf, beWords, wordsNoCrc);
        }
        repostRxSlot(idx);
    }
    return drained;
}

void OpenUSB4::interruptOccurred(OSObject *owner, IOInterruptEventSource * /*src*/, int /*count*/) {
    OpenUSB4 *self = OSDynamicCast(OpenUSB4, owner);
    if (!self || !self->fBar0Base) {
        return;
    }

    self->fIrqCount++;
    if (self->fPhoenix) {
        if (self->ringBlocked() || self->fSleeping) return;
    }
    // Linux nhi_interrupt_work(): REG_RING_NOTIFY_BASE holds three bitfields
    // of hop_count bits each: TX, RX, RX overflow. Read all registers to
    // clear/ack the status (Intel QUIRK_AUTO_CLEAR_INT).
    uint32_t notifyRegs = (31U + 3U * self->fHopCount) / 32U;
    uint32_t notify[4] = {0, 0, 0, 0};
    if (notifyRegs > 4) notifyRegs = 4;
    for (uint32_t r = 0; r < notifyRegs; r++) {
        notify[r] = self->readMMIO32(NHI_REG_RING_NOTIFY_BASE + r * 4U);
        if (self->fPhoenix) self->writeMMIO32(phoenix::clearStatus+4*r,notify[r]);
    }
    self->fTbipLastNotify0 = notify[0];
    self->fTbipLastNotify1 = notify[1];

    auto notifyBit = [&](uint32_t index) -> bool {
        // TX bits: [0 .. hop_count-1], RX bits: [hop_count .. 2*hop_count-1],
        // RX overflow: [2*hop_count .. 3*hop_count-1]
        if (index >= 3U * self->fHopCount) return false;
        uint32_t reg = index / 32U;
        if (reg >= notifyRegs) return false;
        return (notify[reg] & (1U << (index % 32U))) != 0;
    };

    uint32_t hopCount = self->fHopCount;
    uint32_t txBitTbip = 1;                 // NET_TX_RING_HOP
    uint32_t rxBitTbip = hopCount + 1;      // NET_RX_RING_HOP
    bool txNotify = notifyBit(txBitTbip);
    bool rxNotify = notifyBit(rxBitTbip);
    bool rxOverflow = false;
    if (3U * hopCount > 2U * hopCount + 1) {
        rxOverflow = notifyBit(2U * hopCount + 1);
    }

    if (rxNotify) {
        self->fTbipRxIrqCount++;
        self->setProperty("Stage7_TbipRxIrqCount", (uint64_t)self->fTbipRxIrqCount, 32);
    }
    if (txNotify) {
        self->fTbipTxIrqCount++;
        self->setProperty("Stage7_TbipTxIrqCount", (uint64_t)self->fTbipTxIrqCount, 32);
    }
    if (rxOverflow) {
        self->fTbipRxOverflowCount++;
        self->setProperty("Stage7_TbipRxOverflowIrq", "1");
        self->setProperty("Stage7_TbipRxOverflowCount",
                          (uint64_t)self->fTbipRxOverflowCount, 32);
    }

    // Control ring (ring 0) async events (ICM events / XDomain / HPD)
    (void)self->drainRxRing();

    if (self->fNetRingStarted) {
        if (rxNotify || rxOverflow) {
            // Linux __ring_interrupt() with start_poll: mask RX ring interrupt
            // and schedule the NAPI poll (our workloop timer, 0 ms).
            if (rxBitTbip < 64) {
                uint32_t regOff = NHI_REG_RING_INTERRUPT_BASE + (rxBitTbip / 32U) * 4U;
                uint32_t bm = 1U << (rxBitTbip % 32U);
                uint32_t old = self->readMMIO32(regOff);
                if (self->fPhoenix) self->writeMMIO32(phoenix::clearMask,bm);
                else self->writeMMIO32(regOff, old & ~bm);
            }
            if (self->fNetPollTimer) {
                self->fNetPollTimer->setTimeoutMS(0);
            } else {
                (void)self->tbipPoll(rxOverflow ? 256 : 64);
            }
        }
        if (txNotify) {
            // Linux nhi_interrupt_work() processes TX and RX notify bits
            // independently; TX completion must be reclaimed even when the
            // same MSI also carries an RX notification.
            self->tbipReclaimTx();
        }
    }
    self->setProperty("Stage2_IRQ_Count", (uint64_t)self->fIrqCount, 32);
}

void OpenUSB4::hotPlugTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    OpenUSB4 *self = OSDynamicCast(OpenUSB4, owner);
    if (!self || self->fSleeping || !self->fRingsStarted || self->ringBlocked()) {
        return;
    }
    unsigned pciEvents=__atomic_exchange_n(&self->fPciEvent,0u,__ATOMIC_ACQ_REL);
    if (pciEvents && self->fPhoenix && self->fPortCount) {
        self->recordStage("pci-service",int(pciEvents));
        self->fPendingProbeMask|=1;
        if (pciEvents&4) self->fPorts[0].pciReady=false;
    }
    bool diagWasDirty = self->fLinkDiagDirty;
    self->fLinkDiagDirty = false;
    if (self->fIcmMode) {
        // Firmware ICM owns link/tunnel bring-up; skip the SW CM probe/tunnel state machine,
        // and only run read-only downstream reporting/enrichment for System Information.
        self->fPendingProbeMask = 0;
        bool anyIcmDs = false;
        for (uint8_t i = 0; i < self->fPortCount; i++) {
            if (self->fPorts[i].icmDsProbePending) {
                anyIcmDs = true;
                break;
            }
        }
        if (diagWasDirty || anyIcmDs) {
            self->setRx0InterruptMask(false);
            if (self->fIsDiscrete && self->fIcmOps != kUSB4IcmOpsAlpineRidge && diagWasDirty) {
                self->icmReportDownstream("Event");
            }
            for (uint8_t i = 0; i < self->fPortCount; i++) {
                if (self->fPorts[i].icmDsProbePending) {
                    self->fPorts[i].icmDsProbePending = false;
                    if (self->fIcmOps != kUSB4IcmOpsAlpineRidge) {
                        self->enrichIcmDownstreamTbNode(&self->fPorts[i]);
                    }
                }
            }
            if (diagWasDirty) {
                self->publishLinkDiagnostics("Event");
            }
            self->setRx0InterruptMask(true);
        }
        return;
    }
    if (self->fPendingProbeMask == 0 && !diagWasDirty) {
        return;
    }
    uint32_t probeMask = self->fPendingProbeMask;
    if (self->fPhoenix) self->beginTopology();
    self->fPendingProbeMask = 0;

    self->setRx0InterruptMask(false);
    if (diagWasDirty) {
        self->publishLinkDiagnostics("Event");
    }

    if (self->fPhoenix && diagWasDirty && self->fPortCount) probeMask|=1;
    bool needTrainingRetry = false;
    for (uint8_t i = 0; i < self->fPortCount; i++) {
        if (!(probeMask & (1U << i))) {
            continue;
        }
        USB4PortSlot *slot = &self->fPorts[i];
        auto retry=[&](){
            if (slot->hotPlugRetries>=6 || self->fSleeping) return;
            ++slot->hotPlugRetries;
            self->fPendingProbeMask|=1U<<i;
            needTrainingRetry=true;
        };
        if (self->fPhoenix && (self->fDeparted || (!self->fPreservedPCI && !slot->tunnelActive && self->pendingCleanup()))) {
            if (self->fDeparted) {
                self->unplugTunnel(slot);
                if (self->fXdUp) self->xdomainOnDisconnect();
                if (self->fDmaPath.used && !self->restoreDmaPath(false)) {retry();continue;}
                slot->xdomainActive=slot->xdomainProbed=false;
                self->usb4PortSetXDomain(slot,false);
                if (self->fOwnPid) {retry();continue;}
            } else self->tearDownDownstreamPCIe(slot);
            if (self->pendingCleanup()) {retry();continue;}
            self->fDeparted=false;
        }
        if (slot->lane0CapOff == 0) {
            continue;
        }
        uint32_t lc[2] = {0};
        const unsigned generation=self->fPortGeneration;
        if (self->fPhoenix) slot->lastLaneState=0xff;
        if (self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff, 2, lc, 150)) {
            if (generation!=self->fPortGeneration) {retry();continue;}
            uint8_t state = static_cast<uint8_t>((lc[1] >> 26) & 0xfU);
            slot->lastLaneState = state;
            if (self->fPhoenix) {
                self->setProperty("AMDObservedLaneCS1",lc[1],32);
                self->setProperty("AMDDiscovery",state==2 ? (slot->xdomainActive?"peer":slot->tunnelActive?"tunnel":"lane-up") :
                    state==7?"no-usb4-link":state==0?"disabled":"training-or-low-power");
                if (phoenix::disconnected(true,state)) {
                    self->fPeerRequests=self->fPeerSequences=0;
                    if (state==7) self->fBondUncertain=false;
                    slot->hotPlugRetries=0;
                }
            }
            char stKey[32];
            char stVal[64];
            snprintf(stKey, sizeof(stKey), "Stage3_Lane_P%02u_State", slot->lane0Port);
            snprintf(stVal, sizeof(stVal), "%u(%s) spd=%u w=%u",
                     state, usb4LaneStateName(state),
                     (lc[1] >> 16) & 0xfU, (lc[1] >> 20) & 0x3fU);
            self->setProperty(stKey, stVal);

            if (self->fPreservedPCI && phoenix::disconnected(true,state)) {
                self->unplugTunnel(slot);
            } else if (self->fPhoenix && state==2 && slot->tunnelActive) {
                if (!self->routerIdentity(slot,false)) {slot->pciReady=false;retry();continue;}
                slot->hotPlugRetries=0;
                self->serviceProtocols(slot);
                self->checkEnumeration(slot);
                if (diagWasDirty || slot->pciReady) self->refreshChild(slot);
            } else if (state == 2U && !slot->tunnelActive && !slot->xdomainActive) {
                slot->bootResetDone = true;
                if (self->bringUpDownstreamPCIe(slot) || slot->xdomainActive) slot->hotPlugRetries=0;
                else if (self->fPhoenix) retry();
                if (self->fDeparted) retry();
            } else if (phoenix::disconnected(self->fPhoenix,state) && (slot->tunnelActive || slot->xdomainActive || slot->xdomainProbed)) {
                slot->hotPlugRetries = 0;
                if (slot->tunnelActive) {
                    self->unplugTunnel(slot);
                }
                if (slot->xdomainActive || slot->xdomainProbed) {
                    slot->xdomainActive = false;
                    slot->xdomainProbed = false;
                    self->usb4PortSetXDomain(slot, false);
                    if (self->fXdUp && (self->fXdRoute & 0x3fULL) == slot->lane0Port) {
                        self->xdomainOnDisconnect();
                    }
                }
            } else if (state == 1U && !slot->tunnelActive && !slot->xdomainActive && slot->hotPlugRetries < 6) {
                retry();
            }
        } else if (self->fPhoenix) {
            self->setProperty("AMDDiscovery","lane-read-failed");retry();
        }
    }

    self->setRx0InterruptMask(true);

    if (needTrainingRetry && sender) {
        sender->setTimeoutMS(self->fPhoenix?100U<<((self->fPorts[0].hotPlugRetries>3)?3:self->fPorts[0].hotPlugRetries):300);
    }
    if (self->fPhoenix) self->endTopology();
    self->scheduleWatchdog();
}

void OpenUSB4::pollTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    OpenUSB4 *self = OSDynamicCast(OpenUSB4, owner);
    if (self && self->fPhoenix && self->fRestartPending && !self->fSleeping && self->fPhoenixOwned && !self->fControlHeld && !self->ringHeld70) {
        Owner69 owner74(&self->ringOwner69);
        if (!owner74.slot) {if(sender)sender->setTimeoutMS(200);return;}
        self->fRestartPending=false;
        ++self->fRingRestarts;
        if (!self->initControlRings()) {self->recordStage("ring-retry-failed");return;}
        self->stale70=self->fRestartWrites;
        self->setRx0InterruptMask(true);
        if (self->fHotPlugTimer) {self->fPendingProbeMask|=1;self->fHotPlugTimer->setTimeoutMS(100);}
    }
    if (!self || self->fSleeping || !self->fRingsStarted || self->ringBlocked()) {
        return;
    }
    if (self->fPhoenix && self->fNetworkRequested && !self->fNetEnabled && self->inPlane(gIOPowerPlane)) {
        self->fNetEnabled=self->createNetController();
        self->setProperty("AMDNetworkController",self->fNetEnabled);
    }

    uint32_t caught = self->drainRxRing();
    if (caught > 0) {
        self->fPollRxCount += caught;
        self->setProperty("Stage3_Poll_RxCaught", (uint64_t)self->fPollRxCount, 32);
    }

    // One-shot ICM rescan (Linux icm_complete()/icm_rescan_work()): re-send
    // ICM_DRIVER_READY so firmware re-emits the current XDomain/device events.
    // Runs before the fIcmMode branch so it can also recover a failed initial
    // handshake.
    if (self->fIcmRescanPending) {
        self->fIcmRescanPending = false;
        self->icmRescan();
    }

    // Firmware ICM mode: only drain async ICM events (device/XDomain) and never
    // run the SW CM host-router/lane/DPR state machine.
    if (self->fIcmMode) {
        // AR subtree enumerates TBL2/TBL3/TBTU slightly after NHI0 starts, so
        // re-sweep the Alpine Ridge subtree for a bounded number of ticks to
        // strip IOPCIEjectable set by IOPCIFamily from PCIe Slot Capabilities.
        if (self->fIcmOps == kUSB4IcmOpsAlpineRidge && self->fArEjectableSweepLeft > 0) {
            --self->fArEjectableSweepLeft;
            uint32_t n = clearArPciEjectableTree(self->fPCIDevice);
            if (n > 0) {
                uint32_t total = 0;
                OSNumber *prev = OSDynamicCast(OSNumber,
                    self->getProperty("Stage1_AR_PciEjectableCleared"));
                if (prev) {
                    total = prev->unsigned32BitValue();
                }
                self->setProperty("Stage1_AR_PciEjectableCleared",
                    (uint64_t)(total + n), 32);
            }
        }
        if (self->fBootSettling) {
            self->fBootSettling = false;
            self->fBootSettleTicks = 0;
        }
        if (self->fIsDiscrete && self->fIcmOps != kUSB4IcmOpsAlpineRidge) {
            // Cheap read-only safety net if an ICM/USB4 event was missed: reconcile
            // published Depth-1/Depth-2 downstream nodes with live lane state.
            self->setRx0InterruptMask(false);
            self->icmReportDownstream("Watchdog");
            self->setRx0InterruptMask(true);
        }
        self->scheduleWatchdog();
        return;
    }

    // Phase 1: Boot / Post-Wake settlement (one-shot DPR recovery + initial PCIe bring-up)
    if (self->fBootSettling) {
        if (self->fPhoenix && self->fHotPlugTimer && self->fPortCount==1) {
            self->fBootSettling=false;
            self->fPendingProbeMask|=1;
            self->fHotPlugTimer->setTimeoutMS(1);
            self->scheduleWatchdog();
            return;
        }
        bool needFastFollowup = false;
        if (self->fPortCount > 0) {
            self->setRx0InterruptMask(false);
            for (uint8_t i = 0; i < self->fPortCount; i++) {
                USB4PortSlot *slot = &self->fPorts[i];
                if (slot->lane0CapOff == 0) {
                    continue;
                }
                uint32_t lc[2] = {0};
                if (self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff, 2, lc, 100)) {
                    uint8_t state = static_cast<uint8_t>((lc[1] >> 26) & 0xfU);
                    if (!self->fPhoenix && state != 2U && !slot->tunnelActive && !slot->bootResetDone && slot->usb4CapOff != 0) {
                        slot->bootResetDone = true;
                        uint32_t pre18 = 0, pre19 = 0, post18 = 0, post19 = 0;
                        (void)self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_18, 1, &pre18, 120);
                        (void)self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &pre19, 120);
                        bool dprOk = self->usb4PortReset(slot);
                        (void)self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_18, 1, &post18, 120);
                        (void)self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->usb4CapOff + USB4_PORT_CS_19, 1, &post19, 120);
                        char dKey[40], dVal[128];
                        snprintf(dKey, sizeof(dKey), "Stage4_BootDPR_P%02u", slot->lane0Port);
                        snprintf(dVal, sizeof(dVal), "ok=%u pre=(0x%08x,0x%08x) post=(0x%08x,0x%08x)",
                                 dprOk ? 1 : 0, pre18, pre19, post18, post19);
                        self->setProperty(dKey, dVal);
                        needFastFollowup = true;
                    }
                    if (state == 1U && !slot->tunnelActive) {
                        needFastFollowup = true;
                    }
                    if (state != slot->lastLaneState || (state == 2U && !slot->tunnelActive && !slot->xdomainActive && !slot->xdomainProbed)) {
                        slot->lastLaneState = state;
                        char stKey[32];
                        char stVal[64];
                        snprintf(stKey, sizeof(stKey), "Stage3_Lane_P%02u_State", slot->lane0Port);
                        snprintf(stVal, sizeof(stVal), "%u(%s) spd=%u w=%u",
                                 state, usb4LaneStateName(state),
                                 (lc[1] >> 16) & 0xfU, (lc[1] >> 20) & 0x3fU);
                        self->setProperty(stKey, stVal);
                        if (state == 2U && !slot->tunnelActive && !slot->xdomainActive) {
                            slot->bootResetDone = true;
                            if (!self->bringUpDownstreamPCIe(slot) && self->fPhoenix && self->fHotPlugTimer) {
                                self->fPendingProbeMask|=1U<<i;
                                self->fHotPlugTimer->setTimeoutMS(300);
                            }
                        } else if (phoenix::disconnected(self->fPhoenix,state) && (slot->tunnelActive || slot->xdomainActive || slot->xdomainProbed)) {
                            if (slot->tunnelActive) {
                                self->unplugTunnel(slot);
                            }
                            if (slot->xdomainActive || slot->xdomainProbed) {
                                slot->xdomainActive = false;
                                slot->xdomainProbed = false;
                                self->usb4PortSetXDomain(slot, false);
                                if (self->fXdUp && (self->fXdRoute & 0x3fULL) == slot->lane0Port) {
                                    self->xdomainOnDisconnect();
                                }
                            }
                        }
                    }
                }
            }
            self->setRx0InterruptMask(true);
        }

        self->fBootSettleTicks++;
        if (needFastFollowup && self->fBootSettleTicks < 3 && sender) {
            sender->setTimeoutMS(600);
            return;
        }
        self->fBootSettling = false;
        self->scheduleWatchdog();
        return;
    }

    // Phase 2: Steady-State Event-Driven Safety Watchdog
    // Phoenix also checks the lane after idle backoff, in case no MSI arrived.
    // - Active (tunnel up): lightweight 30s lane-alive check under hardware RX0 mask (zero spurious MSI)
    self->fWatchdogTicks++;
    // Recover lost MSI without touching PD, forcing a port reset or waking a sleeping NHI.
    if (self->fPhoenix && self->fPortCount==1 && self->fHotPlugTimer && !self->fPendingProbeMask &&
        !self->fPorts[0].xdomainActive && !self->fNetHeld && !self->fDmaPath.used &&
        (self->fPorts[0].tunnelActive || !self->pendingCleanup())) {
        if (!self->fPorts[0].tunnelActive) {
            if (self->fIdleChecks<8) ++self->fIdleChecks;
            self->setProperty("AMDIdleProbeBackoff",self->fIdleChecks,32);
        }
        self->fPendingProbeMask|=1;
        self->fHotPlugTimer->setTimeoutMS(1);
    }
    self->setProperty("Stage5_WatchdogTicks", (uint64_t)self->fWatchdogTicks, 32);

    bool anyActive = false;
    for (uint8_t i = 0; i < self->fPortCount; i++) {
        if (self->fPorts[i].tunnelActive || self->fPorts[i].xdomainActive) {
            anyActive = true;
            break;
        }
    }

    if (anyActive) {
        self->setRx0InterruptMask(false);
        for (uint8_t i = 0; i < self->fPortCount; i++) {
            USB4PortSlot *slot = &self->fPorts[i];
            if (self->fPhoenix && slot->tunnelActive && self->fHotPlugTimer) continue;
            if ((!slot->tunnelActive && !slot->xdomainActive) || slot->lane0CapOff == 0) {
                continue;
            }
            uint32_t lc[2] = {0};
            if (self->cfgRead(0, kUSB4SpacePort, slot->lane0Port, slot->lane0CapOff, 2, lc, 100)) {
                uint8_t state = static_cast<uint8_t>((lc[1] >> 26) & 0xfU);
                if (phoenix::disconnected(self->fPhoenix,state)) {
                    slot->lastLaneState = state;
                    char stKey[32], stVal[64];
                    snprintf(stKey, sizeof(stKey), "Stage3_Lane_P%02u_State", slot->lane0Port);
                    snprintf(stVal, sizeof(stVal), "%u(%s) spd=%u w=%u",
                             state, usb4LaneStateName(state),
                             (lc[1] >> 16) & 0xfU, (lc[1] >> 20) & 0x3fU);
                    self->setProperty(stKey, stVal);
                    if (slot->tunnelActive) {
                        self->unplugTunnel(slot);
                    }
                    if (slot->xdomainActive || slot->xdomainProbed) {
                        slot->xdomainActive = false;
                        slot->xdomainProbed = false;
                        self->usb4PortSetXDomain(slot, false);
                        if (self->fXdUp && (self->fXdRoute & 0x3fULL) == slot->lane0Port) {
                            self->xdomainOnDisconnect();
                        }
                    }
                }
            }
        }
        self->setRx0InterruptMask(true);
    }

    self->scheduleWatchdog();
}

// Phoenix connection manager.
bool OpenUSB4::phoenixGrant() {
    auto sb=IORegistryEntry::fromPath("IOACPIPlane:/_SB");
    auto acpi=OSDynamicCast(IOACPIPlatformDevice,sb);
    const uint8_t platform[]={0x6e,0xb0,0x11,0x08,0x27,0x4a,0xf9,0x44,0x8d,0x60,0x3c,0xbb,0xc2,0x2e,0x7b,0x48};
    const uint8_t usb[]={0x3a,0xd1,0xa0,0x23,0xab,0x26,0x6c,0x48,0x9c,0x5f,0x0f,0xfa,0x52,0x5a,0x57,0x5a};
    auto negotiate=[&](const uint8_t *uuid,unsigned count,unsigned bits){
        for (int query=1;query>=0;--query) {
            uint32_t data[3]={unsigned(query),0,0};data[count-1]=bits;
            OSObject *in[]={OSData::withBytes(uuid,16),OSNumber::withNumber(1ULL,32),
                            OSNumber::withNumber(uint64_t(count),32),OSData::withBytes(data,count*4)};
            OSObject *result=nullptr;
            bool ok=in[0] && in[1] && in[2] && in[3] &&
                acpi->evaluateObject("_OSC",&result,in,4)==kIOReturnSuccess;
            auto bytes=OSDynamicCast(OSData,result);
            ok=ok && bytes && bytes->getLength()==count*4;
            if(ok) {
                memcpy(data,bytes->getBytesNoCopy(),count*4);
                ok=phoenix::grant(data[0],data[count-1],bits) && (data[0]&1)==unsigned(query);
            }
            for(auto &obj:in) { OSSafeReleaseNULL(obj); }
            OSSafeReleaseNULL(result);
            if(!ok) return false;
        }
        return true;
    };
    UInt32 policy=0;
    bool ok=acpi && acpi->evaluateInteger("U4PC",&policy)==kIOReturnSuccess && policy==15 &&
        negotiate(platform,2,0x40006) && negotiate(usb,3,15);
    OSSafeReleaseNULL(sb);
    return ok;
}

// Observe independent power branches without inserting a cycle into IOPower.
// Observe the actual dock subtree, never infer storage quiescence from a PM ordinal.
bool OpenUSB4::downstream79(bool attach){
    auto root=fPortCount==1?fPorts[0].trpBridge:nullptr;
    auto it=root && !root->isInactive()?IORegistryIterator::iterateOver(root,gIOServicePlane,kIORegistryIterateRecursively):nullptr;
    unsigned controllers=0,media=0,bridges=0,count=0;
    IOService *dock=nullptr;
    while(it && count<512){
        auto obj=it->getNextObject();if(!obj)break;
        ++count;
        auto d=OSDynamicCast(IOService,obj);if(!d)continue;
        if(d->metaCast("AppleUSBXHCITR")){
            ++controllers;
            if(!dock && !d->isInactive()){dock=d;dock->retain();}
        }
        if(d->metaCast("IOMedia") || d->metaCast("IOBlockStorageDriver") || d->metaCast("IOUSBMassStorageUASDriver"))++media;
        if(!strcmp(d->getName(),"SWUS"))++bridges;
    }
    bool valid=it && count<512 && it->isValid() && !root->isInactive();
    OSSafeReleaseNULL(it);
    setProperty("XY79DockControllers",controllers,32);
    setProperty("XY79StorageNodes",media,32);
    setProperty("XY79Drain",!valid?"unknown":media?"unverified":controllers||bridges?"dock":"no-child-observed");
    if(attach && valid && controllers==1 && dock && !watch78[2]){
        watch78[2]=dock;dock=nullptr;
        setProperty("XY79DockEntry",watch78[2]->getRegistryEntryID(),64);
        watch78[2]->registerInterestedDriver(this);
    }
    OSSafeReleaseNULL(dock);
    return valid && !controllers && !media && !bridges;
}
void OpenUSB4::observe78(bool start){
    if(!start){
        for(auto &p:watch78)if(p){p->deRegisterInterestedDriver(this);OSSafeReleaseNULL(p);}
        return;
    }
    if(!fPCIDevice || !fPortCount || !fPorts[0].trpBridge)return;
    auto fn=fPCIDevice->getFunctionNumber();if(fn!=5 && fn!=6)return;
    auto bus=fPCIDevice->getBusNumber();
    auto root=IORegistryEntry::fromPath("IOService:/");
    auto it=root?IORegistryIterator::iterateOver(root,gIOServicePlane,kIORegistryIterateRecursively):nullptr;
    IOPCIDevice *x=nullptr;
    while(it){auto obj=it->getNextObject();if(!obj)break;
        auto d=OSDynamicCast(IOPCIDevice,obj);
        if(!d || d->isInactive() || d->getBusNumber()!=bus || d->getDeviceNumber()!=0 || d->getFunctionNumber()!=fn-2)continue;
        if(d->configRead32(0)!=(fn==5?0x15c01022u:0x15c11022u) || x){OSSafeReleaseNULL(x);break;}
        x=d;x->retain();
    }
    if(!it || !it->isValid())OSSafeReleaseNULL(x);
    OSSafeReleaseNULL(it);OSSafeReleaseNULL(root);
    if(!x)return;
    watch78[0]=fPorts[0].trpBridge;watch78[0]->retain();watch78[1]=x;
    for(auto p:watch78)if(p)p->registerInterestedDriver(this);
    downstream79(true);
    setProperty("XY78Mapping",fn==5?"GP11/XHC3.2":"GP12/XHC4.2");
}
IOReturn OpenUSB4::edge78(unsigned long n,IOService *d,bool done){
    uint64_t t=0;clock_get_uptime(&t);
    if(d && d==watch78[2]){
        setProperty(done?"XY79DockDid":"XY79DockWill",t,64);
        setProperty(done?"XY79DockAfter":"XY79DockBefore",n,32);
    }
    if(d)for(unsigned j=0;j<2;j++)if(d==watch78[j]){
        setProperty(j?(done?"XY78XhcDid":"XY78XhcWill"):(done?"XY78RootDid":"XY78RootWill"),t,64);
        setProperty(j?(done?"XY78XhcAfter":"XY78XhcBefore"):(done?"XY78RootAfter":"XY78RootBefore"),n,32);
    }
    return kIOPMAckImplied;
}
IOReturn OpenUSB4::powerStateWillChangeTo(IOPMPowerFlags f,unsigned long n,IOService *d){
    if(fPhoenix && d && (d==watch78[0] || d==watch78[1] || d==watch78[2]))return edge78(n,d,false);
    return super::powerStateWillChangeTo(f,n,d);
}
IOReturn OpenUSB4::powerStateDidChangeTo(IOPMPowerFlags f,unsigned long n,IOService *d){
    if(fPhoenix && d && (d==watch78[0] || d==watch78[1] || d==watch78[2]))return edge78(n,d,true);
    return super::powerStateDidChangeTo(f,n,d);
}
void OpenUSB4::phoenixBridge() {
    for(auto &slot:fPorts) { OSSafeReleaseNULL(slot.trpBridge); }
    auto root=IORegistryEntry::fromPath("IOService:/");
    auto it=root ? IORegistryIterator::iterateOver(root,gIOServicePlane,kIORegistryIterateRecursively) : nullptr;
    unsigned fn=fPCIDevice->getFunctionNumber();
    while (it) {
        auto obj=it->getNextObject();if (!obj) break;
        auto dev=OSDynamicCast(IOPCIDevice,obj);
        if (!dev || dev->isInactive() || dev->getBusNumber()!=0 || dev->getDeviceNumber()!=phoenix::rootDevice(fn)) continue;
        if (!phoenix::bridge(fn,0,dev->getDeviceNumber(),dev->getFunctionNumber(),dev->configRead32(0),dev->configRead32(8)>>8)) continue;
        if (fPorts[0].trpBridge) { OSSafeReleaseNULL(fPorts[0].trpBridge);break; }
        dev->retain();fPorts[0].trpBridge=dev;
    }
    OSSafeReleaseNULL(it);OSSafeReleaseNULL(root);
    setProperty("Stage4_TRP_Found",fPorts[0].trpBridge ? (fn==5 ? "GP11" : "GP12") : "missing");
}

bool OpenUSB4::phoenixReady() {
    auto p=fPCIDevice;
    if (!p || p->isInactive() || !phoenix::match(p->configRead32(0),
        p->configRead32(8)>>8,p->getDeviceNumber(),p->getFunctionNumber())) return false;
    auto parent=OSDynamicCast(IOPCIDevice,p->getParentEntry(gIODTPlane));
    if (!parent || parent->isInactive() || parent->getBusNumber()!=0 || parent->getDeviceNumber()!=8 ||
        parent->getFunctionNumber()!=3 || parent->configRead16(0)!=USB4_PCI_VENDOR_AMD ||
        (parent->configRead32(8)>>8)!=0x060400 || !p->getBusNumber() ||
        (parent->configRead32(0x18)&0xffff)!=unsigned(p->getBusNumber())<<8 ||
        parent->configRead8(0x1a)<p->getBusNumber()) return false;
    UInt8 off=0;p->findPCICapability(kIOPCIPowerManagementCapability,&off);
    if (off<0x40 || off>0xf8 || (off&3) || phoenix::blocked(p->configRead16(off+4),p->configRead16(4),fBar0Len)) return false;
    uint32_t caps=readMMIO32(NHI_REG_HOP_COUNT);
    if (caps!=3 || readMMIO32(NHI_REG_RING_INTERRUPT_BASE)!=0) return false;
    fHopCount=phoenix::hops(caps);
    for (uint32_t i=0;i<fHopCount;i++) {
        if(!phoenix::ringsIdle(readMMIO32(NHI_REG_TX_OPTIONS_BASE+i*32),readMMIO32(NHI_REG_RX_OPTIONS_BASE+i*32)))return false;
    }
    return readMMIO32(NHI_REG_HOP_COUNT)==caps;
}

void OpenUSB4::phoenixMask() {
    if (!fPhoenixOwned) return;
    for (unsigned i=0;i<NHI_RING_INTERRUPT_REG_COUNT(fHopCount);i++) writeMMIO32(phoenix::clearMask+4*i,~0u);
    (void)readMMIO32(NHI_REG_RING_INTERRUPT_BASE);
}
void OpenUSB4::phoenixClear() {
    if (!fPhoenixOwned) return;
    for (unsigned i=0;i<NHI_RING_NOTIFY_REG_COUNT(fHopCount);i++) writeMMIO32(phoenix::clearStatus+4*i,~0u);
    (void)readMMIO32(NHI_REG_RING_INTERRUPT_BASE);
}
bool OpenUSB4::startPhoenix() {
    if (fControlHeld || fNetHeld) return false;
    setProperty("AMDSourceRevision","R78");
    fRestartPending=false;fRetiredMask[0]=fRetiredMask[1]=0;
    fPeerPublished=fDromAttempted=false;fPeerRate=0;fPeerProperties.reset();
    fIdleChecks=fPeerRequests=fPeerSequences=0;
    fRingRestarts=0;
    fDeparted=false;fRebuilt=false;fScanRetries=0;fNetworkRequested=false;
    __atomic_store_n(&fPciEvent,0u,__ATOMIC_RELEASE);
    fNetEnabled=false;fIcmMode=false;fUseZeroSof=false;fPendingProbeMask=0;
    removeProperty("Stage2_Fail_LastCfgDiag");removeProperty("Stage3_HR_Before");
    fPCIDevice->setProperty("AMDUSB4Stage","map-bar");
    int tunnel=0;
    fPhoenixTunnel=PE_parse_boot_argn("-xyusb4pcie",&tunnel,sizeof(tunnel));
    fPhoenixUSB=PE_parse_boot_argn("-xyusb4usb3",&tunnel,sizeof(tunnel));
    fPhoenixDP=PE_parse_boot_argn("-xyusb4dp",&tunnel,sizeof(tunnel));
    bool network=PE_parse_boot_argn("-xyusb4net",&tunnel,sizeof(tunnel)) &&
        !PE_parse_boot_argn("-openusb4_nonet",&tunnel,sizeof(tunnel));
    unsigned fn=fPCIDevice->getFunctionNumber();
    int option=-1;
    if (PE_parse_boot_argn(fn==5?"xyusb4p1":"xyusb4p2",&option,sizeof(option)) && option<0) return false;
    auto mode=phoenix::selectMode(fn,option,fPhoenixTunnel,fPhoenixUSB,fPhoenixDP,network);
    if (mode==phoenix::Mode::invalid) return false;
    fPhoenixTunnel=mode==phoenix::Mode::pcie || mode==phoenix::Mode::automatic;
    fPhoenixUSB=mode==phoenix::Mode::usb || mode==phoenix::Mode::automatic;
    fPhoenixDP=mode==phoenix::Mode::display || mode==phoenix::Mode::automatic;
    network=(mode==phoenix::Mode::network || mode==phoenix::Mode::automatic) && !PE_parse_boot_argn("-openusb4_nonet",&tunnel,sizeof(tunnel));
    setProperty("AMDMode",uint64_t(mode),8);
    fUSBHost={};fDPHost={};
    fBar0Map=fPCIDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0,kIOMapInhibitCache);
    if (!fBar0Map || fBar0Map->getLength()!=0x80000 || !fBar0Map->getVirtualAddress())return false;
    fBar0Base=reinterpret_cast<volatile uint8_t *>(fBar0Map->getVirtualAddress());fBar0Len=0x80000;
    fPCIDevice->setProperty("AMDUSB4Stage","check-rings");
    if (!phoenixReady())return false;
    fPCIDevice->setProperty("AMDUSB4Stage","osc");
    if (!phoenixGrant())return false;
    fPCIDevice->setProperty("AMDUSB4Stage","recheck-rings");
    if (!phoenixReady())return false;
    setProperty("AMDOSCGranted",true);
    setProperty("AMDControllerFunction",uint64_t(fPCIDevice->getFunctionNumber()),8);
    fPhoenixOwned=true;
    fPhoenixBusMaster=(fPCIDevice->configRead16(4)&4)!=0;
    if(!fPhoenixBusMaster)fPCIDevice->setBusMasterEnable(true);
    if((fPCIDevice->configRead16(4)&7)!=6)return false;
    fPCIDevice->setProperty("AMDUSB4Stage","msi");
    phoenixMask();phoenixClear();
    if(!installInterruptSources() || !fHotPlugTimer || !fPollTimer || !programRing0InterruptVector())return false;
    fPCIDevice->setProperty("AMDUSB4Stage","dma");
    if (!initControlRings())return false;
    fPCIDevice->setProperty("AMDUSB4Stage","host-router");
    if (!enumerateHostRouter()) {
        // Retry only a missing reply, never replay writes after partial enumeration.
        if (!getProperty("Stage2_Fail_LastCfgDiag") || getProperty("Stage3_HR_Before")) return false;
        fUseZeroSof=true;
        if (!enumerateHostRouter()) return false;
    }
    if (fWakeReconcile && fPortCount==1) {
        auto &port=fPorts[0];
        if (fDmaPath.used && !restoreDmaPath(false)) return false;
        if (fOwnPid) usb4PortSetXDomain(&port,false);
        if (fOwnPid || fDmaPath.used) return false;
        if (!fDmaPath.used) fTbipPathTeardownFailed=false;
        if (!fPreservedPCI && pendingCleanup()) {
            uint32_t lane[2]={};
            if (!port.lane0CapOff || !cfgRead(0,kUSB4SpacePort,port.lane0Port,port.lane0CapOff,2,lane,100)) return false;
            unsigned state=(lane[1]>>26)&15;
            auto view=inspectBridge(&port);
            if (view.state!=ChildState::empty || (view.link&0x2000)) return false;
            if (state!=7 && state!=2) return false;
            // After a sleep gap, only a real UID can authorize remote writes.
            bool localOnly=state==7 || !fRouterIdentity;
            if (!localOnly && !routerIdentity(&port,false)) {
                if (!fDeparted) return false;
                localOnly=true;
            }
            if (!phoenixUndo(false,localOnly) || !phoenixProtocolStop(false,localOnly)) return false;
            fDeparted=false;
            recordStage("wake-cleanup-complete");
        }
    }
    const bool firstStart=!fPhoenixPM;
    if (firstStart) {
        fPhoenixPM=true;PMinit();fPCIDevice->joinPMtree(this);
        if (network) changePowerStateTo(0);
        registerPowerDriver(this,gPowerStates,2);
        // Keep the NHI powered on. Without an explicit on-state request IOPM
        // immediately evaluates state 0, calls setPowerState(0) -> phoenixRelease(),
        // which tears down the Thunderbolt/USB4 report nodes published above.
        changePowerStateToPriv(1);
    }
    if (network && fNetLock && fXdTimer && fNetPollTimer && fHostUpPort) {
        fTbipE2eEnabled=!PE_parse_boot_argn("-openusb4_noe2e",&tunnel,sizeof(tunnel));
        tbipComputeStableMac();
        fNetworkRequested=true;
        fNetEnabled=inPlane(gIOPowerPlane) && createNetController();
    }
    setProperty("AMDNetworkController",fNetEnabled);
    watchPci();
    if (!setupInterrupts())return false;
    fPCIDevice->setProperty("AMDUSB4Stage","enumerated");
    setProperty("AMDPCIeRequested",fPhoenixTunnel);
    setProperty("AMDState","host-router-enumerated");
    if (firstStart) registerService();
    return true;
}
void OpenUSB4::phoenixRelease(bool sleep) {
    fNetEnabled=false;
    if (fRingsStarted && fBar0Base && fPCIDevice && !fPCIDevice->isInactive()) {
        fPCIDevice->setProperty("AMDUSB4LastCfg",fLastCfgDiag);
        fPCIDevice->setProperty("AMDUSB4TxCP",uint64_t(readMMIO32(NHI_REG_TX_RING_BASE+8)),32);
        fPCIDevice->setProperty("AMDUSB4RxCP",uint64_t(readMMIO32(NHI_REG_RX_RING_BASE+8)),32);
    }
    teardownInterrupts();
    if (fXdUp || fNetRingStarted) {tbipTearDown(false,sleep);fXdUp=false;clearPeerReport();}
    if (fDmaPath.used && fRingsStarted) restoreDmaPath(sleep);
    if (fOwnPid && fPortCount && fRingsStarted && !fDmaPath.used) usb4PortSetXDomain(&fPorts[0],false,sleep);
    tbipReleaseDmaBuffers();
    for (unsigned i=0;i<fPortCount;i++) {
        auto &port=fPorts[i];
        // The NHI and PCI root are siblings. NHI power-down alone does not
        // establish that downstream disks have drained their I/O.
        if ((sleep && occupied78 && (port.tunnelActive || fPath.written)) || (fPath.written && !fDeparted && (!port.trpBridge || port.trpBridge->isInactive() ||
            trpHasPciChildren(&port) || findLiveTRPChildPciId(&port,nullptr,nullptr,nullptr)))) {
            fPreservedPCI=true;
            setProperty("AMDPath",sleep?"sleep-preserved":"stop-preserved");
        } else if(!fPreservedPCI && (port.tunnelActive || pendingCleanup()) && fRingsStarted && (sleep || !fWakeReconcile || port.tunnelActive)) {
            tearDownDownstreamPCIe(&port,sleep);
            if (pendingCleanup() && !fDeparted && sleep) tearDownDownstreamPCIe(&port,true);
        }
        OSSafeReleaseNULL(fPorts[i].trpBridge);
    }
    teardownHostTbTopology();fPortCount=0;
    stopControlRings();
    if(fPhoenixOwned && !fPhoenixBusMaster && !fPCIDevice->isInactive())fPCIDevice->setBusMasterEnable(false);
    fPhoenixOwned=false;fBar0Base=nullptr;fBar0Len=0;OSSafeReleaseNULL(fBar0Map);
}

bool OpenUSB4::start(IOService *provider) {
    auto pci = OSDynamicCast(IOPCIDevice, provider);
    if (!pci || pci->configRead16(kIOPCIConfigVendorID) != (fPhoenix ? USB4_PCI_VENDOR_AMD : USB4_PCI_VENDOR_INTEL)) return false;
    LOG("start: OpenUSB4 v0.12.0 (SW CM + ICM + Alpine Ridge C)");

    if (!super::start(provider)) {
        return false;
    }

    fPCIDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!fPCIDevice) {
        return false;
    }

    if (!fPCIDevice->open(this)) {
        LOG("start: failed to open IOPCIDevice");
        return false;
    }
    fPCIOpened = true;
    if (fPhoenix) {
        if (startPhoenix()) {
            observe78(true);
            if(fPCIDevice && fPhoenixOwned && fBar0Base && fRingsStarted && !fSleeping)
                if(auto root70=getPMRootDomain())root70->setProperty(fPCIDevice->getFunctionNumber()==5?"XY70Nhi0Busy":"XY70Nhi1Busy",kOSBooleanFalse);
            return true;
        }
        if (fPhoenixPM) {PMstop();fPhoenixPM=false;}
        phoenixRelease();
        pci->close(this);fPCIOpened=false;fPCIDevice=nullptr;
        return false;
    }

    if (const USB4PlatformEntry *plat = usb4FindPlatformByNhi(
            fPCIDevice->configRead16(kIOPCIConfigVendorID),
            fPCIDevice->configRead16(kIOPCIConfigDeviceID))) {
        fIsDiscrete = (plat->flags & kUSB4PlatDiscrete) != 0;
        fIcmOps = plat->icmOps;
        setProperty("Stage1_Platform", plat->modelName);
    }
    setProperty("Stage1_Discrete", fIsDiscrete ? "yes" : "no");
    if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
        uint32_t cleared = clearArPciEjectableChain(fPCIDevice)
                         + clearArPciEjectableTree(fPCIDevice);
        fArEjectableSweepLeft = 20;
        setProperty("Stage1_AR_PciEjectableCleared", (uint64_t)cleared, 32);
        LOG("start: AR removed %u PCI ejectable properties across Alpine Ridge subtree", cleared);
    }

    probePCIConfig();
    probeMMIO();
    probeACPI();

    // Linux nhi_probe(): mask all ring interrupts and drain notify registers
    // before touching firmware or MSI vectors, then nhi_init_msi()
    // (nhi_enable_int_throttling) BEFORE icl_nhi_resume()/tb_ctl_start().
    nhiDisableInterruptsHardware();
    (void)installInterruptSources();

    if (fIsDiscrete) {
        // Discrete Intel Maple Ridge / Alpine Ridge C: never touch integrated
        // TDM0._PS0, USB4 _OSC (would disrupt firmware PCIe hotplug), ICL ForcePower,
        // or ICL LTR registers.
        setProperty("Stage3_OSC_State", "discrete_icm");
        if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
            // Alpine Ridge (NUC8): idempotent BAR0 OSUP re-handshake and informational
            // Stage2_ForcePower tag (power-on comes from OEM \_SB.TBFP in ACPI).
            (void)assertForcePower(true);
        }
    } else {
        // Linux only reads the confirmed Native USB4 Support bit (tb_acpi_is_native)
        // and never actively evaluates the USB4 _OSC UUID on firmware-ICM platforms.
        evalTDM0PS0();
        if (fPlatOscSupport & (1U << 18)) {
            negotiateUSB4OSC(); // SW CM platforms with native USB4 _OSC grant
        } else {
            setProperty("Stage3_OSC_State", "native_usb4_not_granted_icm");
        }
        IOSleep(100); // Allow PMC/IOM firmware handoff

        // Linux icl_nhi_resume(): ForcePower + LTR
        assertForcePower(true);
        configureLTR();
    }

    // 3. Start Control Ring 0, configure Host Router, bring up connected/hotplug PCIe tunnels
    bool hrOk = false;
    if (initControlRings()) {
        if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
            // Discrete Alpine Ridge C ICM path (Linux icm_ar_get_mode +
            // icm_ar_driver_ready): icmInit() waits for NVM_AUTH_DONE, checks
            // OUTMAIL_CMD OPMODE, sends NHI_MAILBOX_ALLOW_ALL_DEVS, handshakes
            // ICM_DRIVER_READY, and retrains any pre-boot UP phy ports.
            // Never fall back to SW CM.
            if (icmInit()) {
                LOG("start: AR ICM firmware ready, enumerating host router (ICM read-only)");
                hrOk = enumerateHostRouterICM();
            } else {
                LOG("start: AR ICM init failed (not falling back to SW CM)");
            }
        } else if (fIsDiscrete) {
            // Discrete Maple Ridge ICM path (Linux icm_tgl_is_supported + icm_ar_get_mode +
            // icm_tr_driver_ready): wait for NVM_AUTH_DONE, read OUTMAIL_CMD OPMODE, allow all
            // devices in FW CM mode, then run read-only ICM enumeration. Never fall back to SW CM.
            uint32_t fwSts = 0;
            bool authOk = waitIcmNvmAuth(3000U, 50U, &fwSts);
            uint32_t opMode = (readMMIO32(NHI_REG_OUTMAIL_CMD) >> 8) & 0xfU;
            setProperty("Stage2_OPMODE", (uint64_t)opMode, 32);
            if (!authOk) {
                setProperty("Stage2_ICM_Mode", "nvm_auth_timeout");
                LOG("start: discrete ICM NVM_AUTH_DONE timeout (fw_sts=0x%08x)", fwSts);
            } else if (opMode == NHI_FW_SAFE_MODE) {
                setProperty("Stage2_ICM_Mode", "safe_mode");
                setProperty("Stage2_Mailbox_AllowAll", "safe_mode");
                LOG("start: discrete controller is in firmware safe mode (opMode=0)");
            } else {
                if (opMode == NHI_FW_CM_MODE) {
                    bool mbOk = nhiMailboxCmd(NHI_MAILBOX_ALLOW_ALL_DEVS, 0);
                    uint32_t inmail = readMMIO32(NHI_REG_INMAIL_CMD);
                    setProperty("Stage2_Mailbox_AllowAll",
                                mbOk ? "ok" : ((inmail & NHI_REG_INMAIL_ERROR) ? "fw_err" : "timeout"));
                }
                if (icmInit()) {
                    LOG("start: discrete ICM firmware ready, enumerating host router (ICM read-only)");
                    hrOk = enumerateHostRouterICM();
                } else {
                    LOG("start: discrete ICM init failed (not falling back to SW CM)");
                }
            }
        } else if (fNativeUsb4Granted) {
            // Pure SW CM path (Lunar Lake / Arrow Lake / Alder Lake with native USB4 _OSC grant).
            // Never probe ICM first here: Lunar Lake sets REG_FW_STS bit 0 (0x800001a1) even in SW CM!
            fIcmMode = false;
            setProperty("Stage2_ICM_Mode", "sw_cm");
            fUseZeroSof = true;
            hrOk = enumerateHostRouter();
            if (!hrOk) {
                LOG("start: SW CM SOF=0 failed, retrying Control Ring 0 with SOF=PDF");
                fUseZeroSof = false;
                hrOk = enumerateHostRouter();
            }
            if (!hrOk && icmDriverReady()) {
                LOG("start: fallback ICM handshake ok, enumerating host router (ICM read-only)");
                fIcmMode = true;
                fUseZeroSof = false;
                hrOk = enumerateHostRouterICM();
            }
        } else {
            // Firmware ICM path (e.g. Tiger Lake when ACPI _OSC does not grant native USB4).
            uint32_t opMode = (readMMIO32(NHI_REG_OUTMAIL_CMD) >> 8) & 0xfU;
            setProperty("Stage2_OPMODE", (uint64_t)opMode, 32);
            if (opMode == NHI_FW_CM_MODE) {
                bool mbOk = nhiMailboxCmd(NHI_MAILBOX_ALLOW_ALL_DEVS, 0);
                uint32_t inmail = readMMIO32(NHI_REG_INMAIL_CMD);
                setProperty("Stage2_Mailbox_AllowAll",
                            mbOk ? "ok" : ((inmail & NHI_REG_INMAIL_ERROR) ? "fw_err" : "timeout"));
            }
            if (icmInit()) {
                LOG("start: ICM firmware ready, enumerating host router (ICM read-only)");
                hrOk = enumerateHostRouterICM();
            } else {
                // Fallback to SW CM if firmware reports ICM disabled
                fUseZeroSof = true;
                hrOk = enumerateHostRouter();
                if (!hrOk) {
                    fUseZeroSof = false;
                    hrOk = enumerateHostRouter();
                }
            }
        }
        if (!hrOk) {
            setProperty("Stage2_Init_Failure", "host_router_timeout");
            LOG("start: host router enumeration failed (ICM + SW CM SOF=0/SOF=PDF)");
        }
    }

    // 4. Enable PCI D3hot power management & register power driver for S0ix / Sleep / Wake recovery
    int noNetArg = 0;
    if (PE_parse_boot_argn("-openusb4_nonet", &noNetArg, sizeof(noNetArg))) {
        fNetEnabled = false;
    }
    int noE2eArg = 0;
    if (PE_parse_boot_argn("-openusb4_noe2e", &noE2eArg, sizeof(noE2eArg))) {
        fTbipE2eEnabled = false;
    }
    IOReturn pciPmRet = fPCIDevice->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
    setProperty("Stage5_PCI_PM_D3", (pciPmRet == kIOReturnSuccess) ? "enabled" : "err");
    PMinit();
    provider->joinPMtree(this);
    if (fNetEnabled) {
        // Keep NHI in D0 while running when TBNetController child joins the power tree
        changePowerStateTo(0);
    }
    registerPowerDriver(this, gPowerStates, 2);
    if (fNetEnabled) {
        changePowerStateToPriv(1);
    }

    registerService();
    if (fNetEnabled) {
        tbipComputeStableMac();
        (void)createNetController();
    } else {
        setProperty("Stage7_NetController", "disabled_boot_arg");
    }

    // Linux tb_domain_add(): release tb->lock only after icm_start() has
    // created the root switch and enumerated ports, then dispatch queued
    // ICM notifications (DEVICE_CONNECTED / XDOMAIN_CONNECTED).
    // v0.9.54 cold-boot panic fix: keep fIcmEventsBlocked set and MSI disabled
    // until TBNetController::start()/attachInterface() has completed. With a
    // cable already attached at power-on, the firmware's pre-trained XDomain
    // handshake can complete within ~2s of boot; releasing the event gate or
    // enabling MSI before the virtual Ethernet interface is ready lets
    // tbipPoll() -> deliverRx() -> allocatePacket() run against a partially
    // initialized IOEthernetController and fault in m_mclfree()/_IOLockLock.
    fIcmEventsBlocked = false;
    if (hrOk) {
        dispatchDeferredIcmEvent();
        (void)drainRxRing();
        setupInterrupts();
    }
    publishStage2Diag("Start_End");
    LOG("start: Stage 5 init complete");
    return true;
}

// A failed D0 transition has no data workloop. Use a separate timer, drained
// synchronously at the next power transition and before releasing the provider.
void OpenUSB4::cancelWakeRetry() {
    if (fWakeRetry) {
        fWakeRetry->cancelTimeout();
        if (fWakeLoop) fWakeLoop->removeEventSource(fWakeRetry);
        OSSafeReleaseNULL(fWakeRetry);
    }
    if(wake79.active()) finish79("cancelled");
    OSSafeReleaseNULL(fWakeLoop);
    fWakeAttempts=0;
}
bool OpenUSB4::arm79(unsigned ms) {
    if (!fWakeLoop) fWakeLoop=IOWorkLoop::workLoop();
    if (!fWakeLoop) return false;
    if (!fWakeRetry) {
        fWakeRetry=IOTimerEventSource::timerEventSource(this,wakeRetryFired);
        if (!fWakeRetry) return false;
        if (fWakeLoop->addEventSource(fWakeRetry)!=kIOReturnSuccess) {OSSafeReleaseNULL(fWakeRetry);return false;}
    }
    return fWakeRetry->setTimeoutMS(ms)==kIOReturnSuccess;
}
void OpenUSB4::finish79(const char *reason) {
    wake79.advance(xy79::starting,xy79::isolated);
    wake79.advance(xy79::topology,xy79::isolated);
    wake79.advance(xy79::publishing,xy79::isolated);
    if (!wake79.finish()) return;
    uint64_t now=0;clock_get_uptime(&now);
    setProperty("XY79AckMs",(now-wakeStart79)/1000000ULL,64);
    setProperty("XY79Ack",wake79.state()==xy79::verified?"verified":reason);
    // IOPM has no negative ACK. A terminal failure keeps the platform veto.
    acknowledgeSetPowerState();
}
void OpenUSB4::wakeRetryFired(OSObject *owner,IOTimerEventSource *timer) {
    auto self=OSDynamicCast(OpenUSB4,owner);
    if (self && self->fWakeRetry==timer && self->wake79.active()) self->step79();
}
void OpenUSB4::step79() {
    if (!fPCIDevice || fPCIDevice->isInactive()) return finish79("detached");
    uint64_t now=0;clock_get_uptime(&now);
    if (now-wakeStart79>=1800000000ULL) return finish79("deadline");
    unsigned delay=20;
    if(wake79.state()==xy79::starting){
        wakePhoenix();
        if(wake79.state()==xy79::starting){
            if(!fSleeping || fWakeAttempts>=3) return finish79("start-failed");
            delay=50u<<fWakeAttempts;
            setProperty("AMDWakeRetries",++fWakeAttempts,32);
        }
    }
    if(wake79.state()==xy79::verified) return finish79("verified");
    if(wake79.state()==xy79::isolated) return finish79("publish-error");
    if(!arm79(delay)) finish79("timer-error");
}

void OpenUSB4::nhiSnapshotSleep() {
    fXY91Saved = false;
    fXY91Armed = false;
    if (!fPCIDevice || fPCIDevice->isInactive()) return;
    UInt8 cap = fPmCapOffset;
    if (cap < 0x40 || cap > 0xf8) {
        UInt8 off = 0;
        if (fPCIDevice->findPCICapability(kIOPCIPowerManagementCapability, &off) &&
            off >= 0x40 && off <= 0xf8) {
            fPmCapOffset = off;
            cap = off;
        } else {
            cap = 0;
        }
    }
    const uint16_t pm = cap ? fPCIDevice->configRead16(static_cast<UInt8>(cap + 4)) : 0xffffu;
    const uint16_t cmd = fPCIDevice->configRead16(kIOPCIConfigCommand);
    const uint32_t b0 = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0);
    const uint32_t b1 = ((b0 & 0x6u) == 0x4u) ? fPCIDevice->configRead32(kIOPCIConfigBaseAddress1) : 0u;
    fXY91Pmcsr = pm;
    fXY91Cmd = cmd;
    fXY91Bar0 = b0;
    fXY91Bar1 = b1;
    fXY91Saved = cap != 0;
    setProperty("XY91SleepPMCSR", pm, 32);
    setProperty("XY91SleepCMD", cmd, 32);
    setProperty("XY91SleepBAR0", b0, 32);
    setProperty("XY91SleepBAR1", b1, 32);
    setProperty("XY91NhiSleep", fXY91Saved ? "snapshot" : "no-pmcap");
}

void OpenUSB4::nhiArmSleep() {
    if (!fXY91Saved || !fPCIDevice || fPCIDevice->isInactive()) return;
    if (fPmCapOffset < 0x40 || fPmCapOffset > 0xf8) {
        setProperty("XY91NhiSleep", "no-pmcap");
        return;
    }
    if ((fXY91Pmcsr & 3u) != 0u) {
        setProperty("XY91NhiSleep", "skip-not-d0");
        return;
    }
    // Match Wujie Pro nhi1_fix=3 ordering before IOPCIFamily evaluates NHI._PS3:
    // mask Memory/BusMaster/IO and disable INTx, then enter D3hot with PME clear.
    const uint16_t newCmd = static_cast<uint16_t>((fXY91Cmd & ~0x0007u) | 0x0400u);
    fPCIDevice->configWrite16(kIOPCIConfigCommand, newCmd);
    fPCIDevice->configWrite16(static_cast<UInt8>(fPmCapOffset + 4), 0x8003u);
    IODelay(5000);
    fXY91Armed = true;
    setProperty("XY91NhiSleep", "pre-d3hot");
    setProperty("XY91SleepPMCSR2", fPCIDevice->configRead16(static_cast<UInt8>(fPmCapOffset + 4)), 32);
    setProperty("XY91SleepCMD2", fPCIDevice->configRead16(kIOPCIConfigCommand), 32);
}

void OpenUSB4::nhiRestoreWake() {
    if (!fXY91Saved) {
        setProperty("XY91NhiWake", "no-snapshot");
        return;
    }
    if (!fPCIDevice || fPCIDevice->isInactive()) {
        fXY91Saved = false;
        fXY91Armed = false;
        setProperty("XY91NhiWake", "detached");
        return;
    }
    if (fPmCapOffset < 0x40 || fPmCapOffset > 0xf8) {
        fXY91Saved = false;
        fXY91Armed = false;
        setProperty("XY91NhiWake", "no-pmcap");
        return;
    }
    const uint16_t pmBefore = fPCIDevice->configRead16(static_cast<UInt8>(fPmCapOffset + 4));
    const uint16_t cmdBefore = fPCIDevice->configRead16(kIOPCIConfigCommand);
    setProperty("XY91WakePMCSR", pmBefore, 32);
    setProperty("XY91WakeCMD0", cmdBefore, 32);
    if (!fXY91Armed && (pmBefore & 3u) == 0u) {
        fXY91Saved = false;
        fXY91Armed = false;
        setProperty("XY91NhiWake", "not-needed");
        return;
    }
    // Wujie Pro nhi1RestoreWake(): D0 first, then restore BAR0/BAR1 and COMMAND.
    fPCIDevice->configWrite16(static_cast<UInt8>(fPmCapOffset + 4), 0x8000u);
    IODelay(2000);
    if ((fXY91Bar0 & ~0xFu) >= 0x100000u) {
        fPCIDevice->configWrite32(kIOPCIConfigBaseAddress0, fXY91Bar0);
        if ((fXY91Bar0 & 0x6u) == 0x4u)
            fPCIDevice->configWrite32(kIOPCIConfigBaseAddress1, fXY91Bar1);
    }
    fPCIDevice->configWrite16(kIOPCIConfigCommand, fXY91Cmd ? fXY91Cmd : 0x0006u);
    IODelay(1000);
    const uint16_t pmAfter = fPCIDevice->configRead16(static_cast<UInt8>(fPmCapOffset + 4));
    const uint16_t cmdAfter = fPCIDevice->configRead16(kIOPCIConfigCommand);
    const uint32_t b0After = fPCIDevice->configRead32(kIOPCIConfigBaseAddress0);
    setProperty("XY91WakePMCSR2", pmAfter, 32);
    setProperty("XY91WakeCMD", cmdAfter, 32);
    setProperty("XY91WakeBAR0", b0After, 32);
    const bool ok = (pmAfter & 3u) == 0u && (cmdAfter & 0x2u) != 0u;
    if (ok) {
        fXY91Saved = false;
        fXY91Armed = false;
        setProperty("XY91NhiWake", "restored");
    } else {
        setProperty("XY91NhiWake", "incomplete");
    }
}

IOReturn OpenUSB4::setPowerState(unsigned long powerStateOrdinal, IOService * /*whatDevice*/) {
    if (fPhoenix) {
        cancelWakeRetry();
        if (!powerStateOrdinal && !fSleeping) {
            uint64_t start66=0;clock_get_uptime(&start66);
            setProperty("XY78NhiSleep",start66,64);fSleepDeadline=start66+850000000ULL;
            __atomic_store_n(&fSleeping,true,__ATOMIC_RELEASE);
            if (auto rd=getPMRootDomain()) if (fPCIDevice) {
                const bool first=fPCIDevice->getFunctionNumber()==5;
                rd->setProperty(first?"XY59NHI0":"XY59NHI1",kOSBooleanFalse);
                rd->setProperty(first?"XY78Empty0":"XY78Empty1",kOSBooleanFalse);
                rd->setProperty(first?"XY72NHI0":"XY72NHI1",uint64_t(0),32);
            }
            // Synchronize with workloop callbacks before taking a topology snapshot.
            teardownInterrupts();
            recordStage("sleep-frozen");
            sleepEntry78=0;occupied78=true;scans78=0;
            setProperty("XY78FirstFailure",uint64_t(0),32);
            if(auto root70=getPMRootDomain())if(fPCIDevice)root70->setProperty(fPCIDevice->getFunctionNumber()==5?"XY70Nhi0Busy":"XY70Nhi1Busy",kOSBooleanTrue);
            for(unsigned i=0;i<50 && __atomic_load_n(&ringOwner69,__ATOMIC_ACQUIRE);++i)IOSleep(1);
            if(__atomic_load_n(&ringOwner69,__ATOMIC_ACQUIRE)){
                setProperty("XY64RouterResult",static_cast<unsigned>(-7),32);
                if(auto rd=getPMRootDomain())if(fPCIDevice)rd->setProperty(fPCIDevice->getFunctionNumber()==5?"XY59NHI0":"XY59NHI1",kOSBooleanFalse);
                ringHeld70=true;return kIOPMAckImplied;
            }
            const unsigned epoch69=__atomic_load_n(&topology69,__ATOMIC_ACQUIRE);
            if(fPortCount==1){
                auto v=inspectBridge(&fPorts[0]);
                occupied78=!downstream79(false) || v.state!=ChildState::empty || v.link==0xffff || (v.link&0x2000);
                if(v.state==ChildState::live)sleepEntry78=v.entry;
                setProperty("XY78SleepEntry",sleepEntry78,64);
                setProperty("XY78SleepLink",unsigned(v.link),32);
                setProperty("XY78SleepChild",unsigned(v.state),32);
                setProperty("XY78Topology",epoch69,32);
            }
            if (fPortCount==1 && fRingsStarted && fPhoenixOwned && !fPendingProbeMask &&
                fPCIDevice && !fPCIDevice->isInactive()) {
                auto &port=fPorts[0];
                uint32_t lane[2]={};
                port.lastLaneState=0xff;
                if (port.lane0CapOff && cfgRead(0,kUSB4SpacePort,port.lane0Port,port.lane0CapOff,2,lane,30,nullptr,true)) {
                    port.lastLaneState=(lane[1]>>26)&15;
                    auto snapshot=inspectBridge(&port);
                    if (!occupied78 && !fPreservedPCI && !__atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE) && port.lastLaneState==7 && snapshot.state==ChildState::empty && !(snapshot.link&0x2000)) {
                        fDeparted=true;
                        fAwaitRemoval=false;
                        if (fXdUp || fNetRingStarted) {tbipTearDown(false,true);fXdUp=false;clearPeerReport();}
                        if (fDmaPath.used) restoreDmaPath(true);
                        if (!fDmaPath.used && fOwnPid) usb4PortSetXDomain(&port,false,true);
                        if (!fOwnPid && !fDmaPath.used && !fNetHeld) port.xdomainActive=port.xdomainProbed=false;
                        tearDownDownstreamPCIe(&port,true);
                        uint32_t fresh[2]={};
                        if (!cfgRead(0,kUSB4SpacePort,port.lane0Port,port.lane0CapOff,2,fresh,30,nullptr,true) ||
                            ((fresh[1]>>26)&15)!=7) port.lastLaneState=0xff;
                    }
                }
            }
            // Finish R13 teardown before asking IOPCIFamily to manage the next transition.
            // No forced PMCSR writes, USB resets, bridge power changes or runtime D3.
            bool empty=false;
            int off=0;
            if (!PE_parse_boot_argn("-xy42nod3",&off,sizeof(off)) && fPhoenixOwned && fPortCount==1 &&
                fPCIDevice && !fPCIDevice->isInactive() && !fPendingProbeMask &&
                phoenix::match(fPCIDevice->configRead32(0),
                    fPCIDevice->configRead32(8)>>8,fPCIDevice->getDeviceNumber(),fPCIDevice->getFunctionNumber())) {
                auto &slot=fPorts[0];
                auto bridge=slot.trpBridge;
                const bool used=slot.tunnelActive || slot.adoptedTunnel || slot.xdomainActive ||
                    slot.dsSwitchNode || fXdUp || fNetRingStarted || fNetHeld || fControlHeld ||
                    fOwnPid || fDmaPath.used || fTbipPathsActive || fTbipPathTeardownFailed || pendingCleanup();
                if (bridge && !bridge->isInactive() && slot.lane0Port==2 && slot.lane1Port==3 && !used) {
                    auto view=inspectBridge(&slot);
                    empty=xy42::empty(slot.lastLaneState,used,bridge->configRead32(0),view.link,view.state!=ChildState::empty);
                }
            }
            auto rd=getPMRootDomain();
            const char *key=fPCIDevice && fPCIDevice->getFunctionNumber()==5?"XY59NHI0":"XY59NHI1";
            if(rd)rd->setProperty(key,kOSBooleanFalse);
            auto type59=rd?rd->copyProperty("IOPMSystemSleepType"):nullptr;
            auto number59=OSDynamicCast(OSNumber,type59);
            const bool deep59=number59 && number59->unsigned32BitValue()==7;
            OSSafeReleaseNULL(type59);
            int ack=0;
            auto elapsed66=[start66](){uint64_t t=0;clock_get_uptime(&t);return static_cast<unsigned>((t-start66)/1000000ull);};
            auto token66=rd?rd->copyProperty("XY66Ticket"):nullptr;
            auto ticket66=OSDynamicCast(OSNumber,token66);
            unsigned id66=ticket66 && rd->getProperty("XY59Request")==kOSBooleanTrue ? ticket66->unsigned32BitValue():0;
            OSSafeReleaseNULL(token66);
            setProperty("XY66RouterCycle",id66,32);
            const bool recovered67=getProperty("XY67RouterRestored")==kOSBooleanTrue;
            setProperty("XY67RouterRestored",kOSBooleanFalse);
            setProperty("XY42PolicyRestored",kOSBooleanFalse);
            setProperty("XY57WakePMCSR",0xffffu,32);
        auto current69=[&](){
            if(fInAsyncPacket || epoch69!=__atomic_load_n(&topology69,__ATOMIC_ACQUIRE) || !rd || !id66 || rd->getProperty("XY59Request")!=kOSBooleanTrue)return false;
            auto obj=rd->copyProperty("XY66Ticket");auto num=OSDynamicCast(OSNumber,obj);
            bool fresh=num && num->unsigned32BitValue()==id66;OSSafeReleaseNULL(obj);
            auto lid=rd->getProperty("AppleClamshellState");
            return fresh && (lid==kOSBooleanTrue || lid==kOSBooleanFalse) && lid==rd->getProperty("XY69Closed");
        };
            if (occupied78 || wake79.state()==xy79::isolated || __atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE) || !downstream79(false)) empty=false;
            setProperty("XY78Downstream",empty?"empty":"unverified-no-grant");
            const bool allowed66=id66 && rd && (rd->getProperty("XY66Maintenance")!=kOSBooleanTrue || recovered67) && current69();
            bool uncertain70=false;
            if(empty && allowed66 && deep59 && rd && rd->getProperty("XY59Request")==kOSBooleanTrue && fRingsStarted && fBar0Base && !fNetRingStarted){
                teardownInterrupts();
                ack=xy51::suspendRouter(
                    [&](unsigned off,unsigned &v){
                        if(uncertain70 || elapsed66()>=650)return false;
                        bool ok=cfgRead(0,kUSB4SpaceSwitch,0,static_cast<uint16_t>(off),1,&v,20,nullptr,true);
                        if(!ok)uncertain70=true;
                        return ok;},
                    [&](unsigned v){
                        if(uncertain70 || elapsed66()>=670 || ((v&1u) && !current69()))return false;
                        bool ok=cfgWrite(0,kUSB4SpaceSwitch,0,5,1,&v,30,true);
                        if(!ok)uncertain70=true;
                        return ok;},
                    [](){IOSleep(1);},elapsed66);
            }
            if(uncertain70){ack=-8;empty=false;}
            if(epoch69!=__atomic_load_n(&topology69,__ATOMIC_ACQUIRE) || fInAsyncPacket || fPendingProbeMask ||
               __atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE)){empty=false;ack=-6;}
            if(rd && fPCIDevice){
                bool first70=fPCIDevice->getFunctionNumber()==5;
                rd->setProperty(first70?"XY78Empty0":"XY78Empty1",empty && allowed66 && !uncertain70 && ack>0?kOSBooleanTrue:kOSBooleanFalse);
                rd->setProperty(first70?"XY70Nhi0Id":"XY70Nhi1Id",id66,32);
                rd->setProperty(first70?"XY70Nhi0Ms":"XY70Nhi1Ms",elapsed66(),32);
                rd->setProperty(first70?"XY70Nhi0Rc":"XY70Nhi1Rc",static_cast<unsigned>(ack),32);
            }
            setProperty("XY66RouterMs",elapsed66(),32);
            setProperty("XY66RouterEmpty",empty);
            setProperty("XY65RouterFunction",static_cast<unsigned>(fPCIDevice?fPCIDevice->getFunctionNumber():255),32);
            setProperty("XY59SLPR",ack>0);
            setProperty("XY64RouterResult",static_cast<unsigned>(ack),32);
            fXY42Idle=false;
            phoenixRelease(true);
            if (deep59) nhiSnapshotSleep();
            if (empty && !fPreservedPCI && !__atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE) && elapsed66()<=850 &&
                !pendingCleanup() && !fOwnPid && !fDmaPath.used && !fNetHeld && !fControlHeld && !fTbipPathTeardownFailed &&
                epoch69==__atomic_load_n(&topology69,__ATOMIC_ACQUIRE) && !fPendingProbeMask &&
                (!deep59 || (allowed66 && ack>0 && current69())) && fXY42Idle && !fRingsStarted && !fNetRingStarted && !fPhoenixOwned && !fPCIDevice->isInactive()) {
                if (deep59) nhiArmSleep();
                const auto rc=fPCIDevice->enablePCIPowerManagement(kPCIPMCSPowerStateD3);
                fXY42D3=rc==kIOReturnSuccess;
                const bool first=fPCIDevice->getFunctionNumber()==5;
                if (rd && xy79::grant(ack>0,current69(),fXY42D3,elapsed66(),__atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE)!=0) &&
                    rd->setProperty(first?"XY66NHI0":"XY66NHI1",id66,32) &&
                    rd->setProperty(first?"XY72NHI0":"XY72NHI1",id66,32) && current69() && elapsed66()<=850 &&
                    !__atomic_load_n(&fPciEvent,__ATOMIC_ACQUIRE))
                    rd->setProperty(key,kOSBooleanTrue);
                setProperty("XY42SleepD3",fXY42D3?"requested":"denied");
            } else setProperty("XY42SleepD3","skipped");
            setProperty("AMDState","sleep");
            recordStage("sleep-end",ack);
        } else if (powerStateOrdinal && fSleeping) {
            clock_get_uptime(&wakeStart79);
            setProperty("XY79Ack","pending");
            wake79.begin();
            if(arm79(1)) return 10000000; // microseconds, IOPM watchdog above local retry budget
            wake79.advance(xy79::starting,xy79::isolated);
            wake79.finish();
            setProperty("XY79Ack","timer-unavailable");
        }
        return kIOPMAckImplied;
    }
    return setIntelPowerState(powerStateOrdinal);
}

bool OpenUSB4::recoverHeldDMA() {
    if (!ringHeld70 && !fControlHeld && !fNetHeld) return true;
    if (__atomic_load_n(&ringOwner69,__ATOMIC_ACQUIRE) || !fPCIDevice || fPCIDevice->isInactive()) return false;
    if (ringHeld70) {
        // A busy owner prevented sleep teardown. The old mapping is still
        // retained. Recheck PCI identity before touching it after D0.
        if (!fBar0Base || !fPhoenixOwned || !phoenix::match(fPCIDevice->configRead32(0),
            fPCIDevice->configRead32(8)>>8,
            fPCIDevice->getDeviceNumber(),fPCIDevice->getFunctionNumber()) || readMMIO32(NHI_REG_HOP_COUNT)!=3) return false;
        fSleepDeadline=0;
        // Never send a stale remote request on a route that crossed sleep.
        fPreservedPCI=fPath.written!=0;
        fDeparted=true;
        phoenixRelease(true);
        ringHeld70=false;
    }
    if (!fControlHeld && !fNetHeld) return true;
    if (fBar0Map || fPhoenixOwned) return false;
    fBar0Map=fPCIDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0,kIOMapInhibitCache);
    if (!fBar0Map || fBar0Map->getLength()!=0x80000 || !fBar0Map->getVirtualAddress()) {
        OSSafeReleaseNULL(fBar0Map);return false;
    }
    fBar0Base=reinterpret_cast<volatile uint8_t *>(fBar0Map->getVirtualAddress());fBar0Len=0x80000;
    // No writes while ownership is uncertain. Both snapshots include every
    // ring, the capability word, interrupt mask, PCI identity and D0/MEM.
    bool idle=phoenixReady();
    if (idle) {IOSleep(10);idle=phoenixReady();}
    if (idle) {
        if (fControlHeld) {fRingsStarted=false;fControlHeld=false;stopControlRings();}
        if (fNetHeld) {fNetHeld=false;fNetRingStarted=false;tbipReleaseDmaBuffers();}
        setProperty("AMDDMAState","reclaimed-after-idle");
    }
    fBar0Base=nullptr;fBar0Len=0;OSSafeReleaseNULL(fBar0Map);
    return idle;
}

void OpenUSB4::wakePhoenix() {
    uint64_t t78=0;clock_get_uptime(&t78);setProperty("XY78NhiWake",t78,64);
            if(auto rd=getPMRootDomain())if(fPCIDevice)rd->setProperty(fPCIDevice->getFunctionNumber()==5?"XY59NHI0":"XY59NHI1",kOSBooleanFalse);
            // Do not map BAR0 until PCI power has actually returned, even if policy restore succeeds.
            if(!fPCIDevice || fPCIDevice->isInactive()){fSleeping=false;setProperty("AMDState","wake-detached");return;}
            nhiRestoreWake();
            fWakeReconcile=true;
            recordStage("wake-attempt",int(fWakeAttempts));
            setProperty("XY67RouterRestored",kOSBooleanFalse);
            bool policy67=!fXY42D3;
            if(fXY42D3) {
                const auto rc=fPCIDevice->enablePCIPowerManagement(kPCIPMCSPowerStateD0);
                policy67=rc==kIOReturnSuccess;setProperty("XY42PolicyRestored",policy67);
                if (!policy67) {setProperty("AMDState","wake-policy-pending");return;}
                fXY42D3=false;
            }
            UInt8 cap=0;unsigned pm=0xffffu,elapsed=0;
            uint64_t began68=0;clock_get_uptime(&began68);
            if(fPCIDevice->findPCICapability(kIOPCIPowerManagementCapability,&cap) && cap>=0x40 && cap<=0xf8){
                for(;;){
                    pm=fPCIDevice->configRead16(static_cast<UInt8>(cap+4));
                    if(fPCIDevice->isInactive() || elapsed>=100 ||
                       (pm!=0xffffu && xy57::memoryReady(pm,fPCIDevice->configRead16(4))))break;
                    IOSleep(2);uint64_t now68=0;clock_get_uptime(&now68);
                    elapsed=static_cast<unsigned>((now68-began68)/1000000ull);
                }
            }
            setProperty("XY57WakePMCSR",pm,32);setProperty("XY57WakeWaitMs",elapsed,32);
            if(fPCIDevice->isInactive() || pm==0xffffu || !xy57::memoryReady(pm,fPCIDevice->configRead16(4))){
                setProperty("AMDState","wake-no-d0-or-memory");return;
            }
            if (!recoverHeldDMA()) {
                setProperty("AMDState","wake-dma-quarantined");return;
            }
            fSleepDeadline=0;
            wake79.advance(xy79::starting,xy79::topology);
            __atomic_store_n(&fSleeping,false,__ATOMIC_RELEASE);
            if (!startPhoenix()) {
                phoenixRelease();__atomic_store_n(&fSleeping,true,__ATOMIC_RELEASE);
                wake79.advance(xy79::topology,xy79::starting);
                setProperty("AMDState","wake-retry");
            }
            else if(policy67 && fPortCount==1 && fPhoenixOwned && fRingsStarted && fHotPlugTimer){
                setProperty("AMDState","wake-awaiting-topology");
                fPendingProbeMask|=1;fHotPlugTimer->setTimeoutMS(1);
            }
    return;
}

IOReturn OpenUSB4::setIntelPowerState(unsigned long powerStateOrdinal) {
    if (powerStateOrdinal == 0) {
        if (!fSleeping) {
            fSleeping = true;
            LOG("setPowerState: entering sleep");
            if (fPollTimer) {
                fPollTimer->cancelTimeout();
            }
            if (fHotPlugTimer) {
                fHotPlugTimer->cancelTimeout();
            }
            if (fInterruptSource) {
                fInterruptSource->disable();
            }
            for (uint8_t i = 0; i < fPortCount; i++) {
                if (fPorts[i].tunnelActive) {
                    tearDownDownstreamPCIe(&fPorts[i]);
                    (void)usb4PortReset(&fPorts[i]);
                } else if (fPorts[i].ltrDirty) {
                    (void)resetEmptyTRPLtr(&fPorts[i], "sleep", true);
                }
                if (fIcmMode && (fPorts[i].icmDsConnected || fPorts[i].dsSwitchNode)) {
                    fPorts[i].icmDsConnected = false;
                    fPorts[i].icmDsProbePending = false;
                    fPorts[i].icmDsRoute = 0;
                    removeDownstreamTbNode(&fPorts[i]);
                }
                if (fPorts[i].xdomainActive || fPorts[i].xdomainProbed) {
                    usb4PortSetXDomain(&fPorts[i], false);
                    fPorts[i].xdomainActive = false;
                    fPorts[i].xdomainProbed = false;
                }
            }
            tbipStop();
            // Linux tb_xdomain_remove()/tbnet_suspend(): drop the pre-sleep
            // XDomain identity so wake can accept a fresh XDOMAIN_CONNECTED or
            // peer LOGIN. Leaving fXdUp == true with stale UUID/route + the
            // "wait forever" login delay makes the connection unrecoverable.
            fXdUp = false;
            fTbipPathsActive = false;
            fTbipLoginWorkArmed = false;
            fTbipAcceptLogin = false;
            fTbipLoginSent = false;
            fTbipLoginReceived = false;
            fTbipLoginPending = false;
            fTbipStartLoginPending = false;
            fTbipTxStallTicks = 0;
            fTbipLoginDelayTicks = 0;
            if (fXdTimer) {
                fXdTimer->cancelTimeout();
            }
            if (fTbRootSwitch) {
                tbSetPowerStateProperty(fTbRootSwitch, 0);
            }
            bool isAr = (fIcmOps == kUSB4IcmOpsAlpineRidge);
            if (fIsDiscrete && !isAr && fIcmMode && fBar0Base) {
                // Linux icm_tr_ops.suspend -> icm_suspend() (Maple Ridge): notify
                // firmware via NHI_MAILBOX_DRV_UNLOADS before stopping rings.
                bool drvUnloadOk = nhiMailboxCmd(NHI_MAILBOX_DRV_UNLOADS, 0);
                setProperty("Stage5_DiscreteSuspend",
                            drvUnloadOk ? "drv_unloads_ok" : "drv_unloads_timeout");
            }
            if (fBar0Base && fRingsStarted) {
                if (fHopCount > 0 && fHopCount <= 64) {
                    uint32_t intRegs = (31U + 2U * fHopCount) / 32U;
                    for (uint32_t r = 0; r < intRegs; r++) {
                        writeMMIO32(NHI_REG_RING_INTERRUPT_BASE + r * 4, 0);
                    }
                }
                writeMMIO32(NHI_REG_TX_OPTIONS_BASE, 0);
                writeMMIO32(NHI_REG_RX_OPTIONS_BASE, 0);
                (void)readMMIO32(NHI_REG_TX_OPTIONS_BASE);
                fRingsStarted = false;
            }
            if (isAr) {
                // Discrete Alpine Ridge (NUC8): TBFP stays asserted in S0 (no AR RTD3,
                // no ICL VS_CAP_*, no TDM0._PS3); enter standard PCI D3hot for S3 sleep.
                uint16_t sleepPmcsr = setPCIPowerStateD3(true);
                publishHexProp("Stage5_Sleep_PMCSR", sleepPmcsr, 16);
                LOG("setPowerState: AR sleep ready (PMCSR=0x%04x)", sleepPmcsr);
            } else if (fIsDiscrete) {
                // Discrete Maple Ridge: do NOT touch VS_CAP_*, TDM0._PS3, or force
                // manual D3hot (let IOPCIFamily manage PCI power state cleanly).
                LOG("setPowerState: discrete sleep ready");
            } else {
                if (fIcmMode) {
                    // Linux pci.c:icl_nhi_suspend_noirq(): on firmware-managed ICM,
                    // send ICL_LC_GO2SX through VS_CAP_19/18 so firmware preserves state.
                    bool lcOk = iclNhiLcMailboxCmd(ICL_LC_GO2SX);
                    setProperty("Stage5_LC_Mailbox", lcOk ? "go2sx_ok" : "go2sx_timeout");
                    if (!lcOk) {
                        bool anyTunnel = fXdUp;
                        for (uint8_t i = 0; i < fPortCount; i++) {
                            if (fPorts[i].tunnelActive) {
                                anyTunnel = true;
                                break;
                            }
                        }
                        if (!anyTunnel && fForcePowerAsserted && fPCIDevice) {
                            assertForcePower(false);
                            IOSleep(10);
                        }
                    }
                } else {
                    // Pure SW CM (Lunar Lake / Arrow Lake / Alder Lake): always drop
                    // ForcePower before D3hot + TDM0._PS3 so PMC reaches deep S0ix.
                    if (fForcePowerAsserted && fPCIDevice) {
                        assertForcePower(false);
                        IOSleep(10);
                    }
                }
                // Enter PCI D3hot (PMCSR[1:0] = 0b11) and notify IOM via TDM0._PS3 so Lunar Lake PMC reaches S0ix!
                uint16_t sleepPmcsr = setPCIPowerStateD3(true);
                publishHexProp("Stage5_Sleep_PMCSR", sleepPmcsr, 16);
                evalTDM0PS3();
                LOG("setPowerState: sleep ready (PMCSR=0x%04x)", sleepPmcsr);
            }
        }
        return kIOPMAckImplied;
    }

    // Wake to powerStateOrdinal == 1
    if (fSleeping) {
        fSleeping = false;
        fWakeCount++;
        LOG("setPowerState: waking up (#%u)", fWakeCount);
        setProperty("Stage5_WakeCount", (uint64_t)fWakeCount, 32);

        // Restore PCI D0 (PMCSR[1:0] = 0b00) before enabling Memory/BusMaster & running _PS0
        uint16_t wakePmcsr = setPCIPowerStateD3(false);
        if (fPCIDevice) {
            fPCIDevice->setMemoryEnable(true);
            fPCIDevice->setBusMasterEnable(true);
        }
        if (fIcmOps == kUSB4IcmOpsAlpineRidge) {
            if (wakePmcsr == 0xffffU || (wakePmcsr & kPCIPMCSPowerStateMask) != kPCIPMCSPowerStateD0) {
                // Re-ensure D0 + Memory/BusMaster if AR was briefly gated after S3 wake
                wakePmcsr = setPCIPowerStateD3(false);
                if (fPCIDevice) {
                    fPCIDevice->setMemoryEnable(true);
                    fPCIDevice->setBusMasterEnable(true);
                }
            }
            publishHexProp("Stage5_Wake_PMCSR", wakePmcsr, 16);
            IOSleep(100);
            // Alpine Ridge (NUC8): idempotent BAR0 OSUP handshake on wake and
            // re-clear any PCI ejectable flags restored across S3; icmInit()
            // below handles NVM_AUTH, ALLOW_ALL_DEVS, DRIVER_READY, and
            // PHY_PORT_CS1 link retrain for connected cables.
            (void)assertForcePower(true);
            (void)clearArPciEjectableChain(fPCIDevice);
            (void)clearArPciEjectableTree(fPCIDevice);
            fArEjectableSweepLeft = 10;
        } else if (fIsDiscrete) {
            publishHexProp("Stage5_Wake_PMCSR", wakePmcsr, 16);
            if (!fPCIDevice || fPCIDevice->configRead16(kIOPCIConfigVendorID) == 0xffffU) {
                LOG("setPowerState: discrete NHI not present on wake");
                setProperty("Stage5_DiscreteWake", "pci_not_present");
                return kIOPMAckImplied;
            }
            uint32_t fwSts = 0;
            (void)waitIcmNvmAuth(3000U, 50U, &fwSts);
            uint32_t opMode = (readMMIO32(NHI_REG_OUTMAIL_CMD) >> 8) & 0xfU;
            setProperty("Stage2_OPMODE", (uint64_t)opMode, 32);
            if (opMode == NHI_FW_CM_MODE) {
                bool mbOk = nhiMailboxCmd(NHI_MAILBOX_ALLOW_ALL_DEVS, 0);
                uint32_t inmail = readMMIO32(NHI_REG_INMAIL_CMD);
                setProperty("Stage2_Mailbox_AllowAll",
                            mbOk ? "ok" : ((inmail & NHI_REG_INMAIL_ERROR) ? "fw_err" : "timeout"));
            }
        } else {
            evalTDM0PS0();
            if (wakePmcsr == 0xffffU || (wakePmcsr & kPCIPMCSPowerStateMask) != kPCIPMCSPowerStateD0) {
                // Re-ensure D0 + Memory/BusMaster if device was gated in D3cold before _PS0
                wakePmcsr = setPCIPowerStateD3(false);
                if (fPCIDevice) {
                    fPCIDevice->setMemoryEnable(true);
                    fPCIDevice->setBusMasterEnable(true);
                }
            }
            publishHexProp("Stage5_Wake_PMCSR", wakePmcsr, 16);

            if (!fIcmMode && (fPlatOscSupport & (1U << 18))) {
                negotiateUSB4OSC();
            }
            IOSleep(100);
            // Linux icl_nhi_resume(): ForcePower + LTR
            assertForcePower(true);
            configureLTR();
        }

        // Ensure IOKit interrupt source stays disabled while reprogramming rings
        // and synchronously polling Host Router config space on wake.
        if (fInterruptSource) {
            fInterruptSource->disable();
        }
        reprogramControlRings();
        bool hrOk = false;
        if (fIsDiscrete || fIcmMode) {
            // Linux icm_complete(): re-send ICM_DRIVER_READY so firmware
            // re-enumerates switches and re-emits DEVICE/XDOMAIN_CONNECTED events.
            hrOk = icmInit();
        } else {
            fUseZeroSof = true;
            hrOk = enumerateHostRouter();
            if (!hrOk) {
                fUseZeroSof = false;
                hrOk = enumerateHostRouter();
            }
        }
        // icmInit() blocked event dispatch while we were re-enumerating the
        // host router; release that gate (Linux icm_complete() unlock point).
        fIcmEventsBlocked = false;
        if (hrOk) {
            if (fIcmMode) {
                dispatchDeferredIcmEvent();
            }
            (void)drainRxRing();
            // Linux tbnet_resume() + tb_xdomain_resume(): restart the XDomain
            // handshake and TBIP login with the pre-sleep identity in case the
            // firmware did not re-emit XDOMAIN_CONNECTED.
            if (fIcmMode && !fXdUp && fXdRoute != 0) {
                xdomainOnConnect(fXdLocalUuid, fXdRemoteUuid, fXdRoute);
                fXdBondingPossible = false; // ICM firmware owns path bonding
                fXdState = 0;
                fXdTargetLinkWidth = 0;
                setProperty("Stage5_WakeXDomain", "rearmed");
            }
        }
        if (fRingsStarted) {
            enableInterruptsHardware();
            if (fInterruptSource) {
                fInterruptSource->enable();
            }
            if (fPollTimer) {
                fPendingProbeMask = 0;
                fBootSettling = !fIcmMode;
                fBootSettleTicks = 0;
                fIcmRescanPending = fIcmMode;
                setProperty("Stage5_PowerMode", fIcmRescanPending ? "icm_rescan" : "boot_settle");
                fPollTimer->setTimeoutMS(fIcmRescanPending ? 500 : 1500);
            }
        }
    }
    return kIOPMAckImplied;
}

void OpenUSB4::stop(IOService *provider) {
    if (fPhoenix) {
        observe78(false);cancelWakeRetry();PMstop();phoenixRelease();
        OSSafeReleaseNULL(fNetController);
        if (fPCIDevice && fPCIOpened) fPCIDevice->close(this);
        fPCIOpened=false;fPCIDevice=nullptr;super::stop(provider);return;
    }
    LOG("stop: tearing down Stage 6");
    setProperty("Stage9_Stop", "enter");

    PMstop();
    setProperty("Stage9_Stop", "pmstop");

    // Alpine Ridge hot-unplug: IOPCIFamily may call stop() after the NHI and
    // its ICM control ring are already gone. Sending LOGOUT / DISCONNECT_XDOMAIN
    // or synchronously terminating child IOServices here blocks the PCI device
    // removal chain (the instance stays busy, leaving PXSX -> TBL1 -> NHI0
    // inactive so re-plugging never re-enumerates). The XDOMAIN_DISCONNECTED
    // handler has already torn down the paths; only do software cleanup here.
    bool arStop = (fIcmOps == kUSB4IcmOpsAlpineRidge);
    if (arStop) {
        tbipTearDown(false);
    } else {
        tbipStop();
    }
    setProperty("Stage9_Stop", "tbip");
    OSSafeReleaseNULL(fNetController);
    setProperty("Stage9_Stop", "netif");

    for (uint8_t i = 0; i < fPortCount; i++) {
        if (fPorts[i].tunnelActive) {
            if (!arStop) {
                tearDownDownstreamPCIe(&fPorts[i]);
                (void)usb4PortReset(&fPorts[i]);
            } else {
                fPorts[i].tunnelActive = false;
                removeDownstreamTbNode(&fPorts[i], true);
            }
        }
    }
    teardownHostTbTopology(arStop);
    setProperty("Stage9_Stop", "topology");
    for (uint8_t i = 0; i < MAX_USB4_PORTS; i++) {
        OSSafeReleaseNULL(fPorts[i].trpBridge);
    }

    teardownInterrupts();
    if (fIsDiscrete && !arStop && fIcmMode && fBar0Base) {
        // Linux icm_stop(): inform discrete Maple Ridge ICM firmware that the driver
        // is unloading before stopping control rings. Skipped on Alpine Ridge where
        // hot-unplug stop() may run after the NHI is already gone from PCI.
        (void)nhiMailboxCmd(NHI_MAILBOX_DRV_UNLOADS, 0);
    }
    stopControlRings();
    setProperty("Stage9_Stop", "rings");
    // v0.9.60: release the retained TBIP DMA buffers only on driver stop,
    // not on every XDomain disconnect/reconnect.
    tbipReleaseDmaBuffers();

    if (fForcePowerAsserted && fPCIDevice) {
        assertForcePower(false);
    }

    fBar0Base = nullptr;
    fBar0Len = 0;
    OSSafeReleaseNULL(fBar0Map);

    if (fPCIDevice && fPCIOpened) {
        fPCIDevice->close(this);
        fPCIOpened = false;
    }
    setProperty("Stage9_Stop", "pci_close");
    fPCIDevice = nullptr;

    super::stop(provider);
    setProperty("Stage9_Stop", "done");
}

void OpenUSB4::free() {
    LOG("free");
    if (fNetLock) {
        IOLockFree(fNetLock);
        fNetLock = nullptr;
    }
    super::free();
}
