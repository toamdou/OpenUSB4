// BridgePrep.cpp - Pre-IOPCIConfigurator DeviceTree preparation for discrete
// Intel Maple Ridge (JHL8540 / JHL8340) controllers and AMD Phoenix USB4
// root ports (1022:14ef GPxx -> SWUS, mirroring the Intel RP -> UPSB shape).

#include "BridgePrep.hpp"
#include "Phoenix.hpp"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/acpi/IOACPIPlatformDevice.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>

#define super IOService
OSDefineMetaClassAndStructors(OpenUSB4BridgePrep, IOService)

namespace {

constexpr uint16_t kMapleRidge4CBridgeDid = 0x1136U;
constexpr uint16_t kMapleRidge2CBridgeDid = 0x1133U;
constexpr uint16_t kMapleRidge4CXhciDid   = 0x1138U;
constexpr uint16_t kMapleRidge2CXhciDid   = 0x1135U;

// AMD Phoenix USB4: NHI functions (1022:1668 fn5 / 1022:1669 fn6) and their
// 1022:14ef PCIe root ports. SWUS (Titan Ridge upstream switch port, dev 0
// behind the root port) is the UPSB analog and receives PCI-Thunderbolt.
constexpr uint16_t kAmdPciVendorId       = 0x1022U;
constexpr uint16_t kAmdUsb4BridgeDid    = 0x14efU;
constexpr uint32_t kPciBridgeClassCode  = 0x060400U;

constexpr uint8_t  kMaxBridgeDepth        = 5U;

struct PciHop {
    uint8_t dev;
    uint8_t fn;
};

struct BridgePrepStats {
    uint32_t foundMapleRidge;
    uint32_t injected;
    uint32_t skippedExisting;
    uint8_t  lastRpDev;
    uint8_t  lastRpFn;
    uint16_t lastUpsbDid;
    int8_t   lastXhciDsb;
    uint32_t foundAmd;
    uint32_t injectedAmd;
    uint32_t skippedAmdExisting;
    uint8_t  lastAmdRpDev;
    uint8_t  lastAmdRpFn;
};

// Each probe maps one ECAM bus at a time. No shared CF8/CFC selector or
// fallback to legacy port I/O when firmware does not describe this segment.
struct EarlyConfig {
    uint64_t base=0;
    unsigned first=0,last=0,current=256;
    IOMemoryMap *window=nullptr;
    ~EarlyConfig() {OSSafeReleaseNULL(window);}
    bool open(const OSData *table,unsigned root) {
        if (!table) return false;
        auto bytes=static_cast<const uint8_t *>(table->getBytesNoCopy());
        auto size=table->getLength();
        if (!bytes || size<60 || (size-44)%16 || memcmp(bytes,"MCFG",4)) return false;
        uint32_t length=0;memcpy(&length,bytes+4,4);
        if (length!=size) return false;
        uint8_t sum=0;for(unsigned i=0;i<size;++i) sum+=bytes[i];
        if (sum) return false;
        for (unsigned i=44;i<size;i+=16) {
            if (bytes[i+8] || bytes[i+9] || root<bytes[i+10] || root>bytes[i+11]) continue;
            if (base) return false;
            memcpy(&base,bytes+i,8);first=bytes[i+10];last=bytes[i+11];
            if (!base || (base&0xfffff) || base>~0ull-0x10000000ull) return false;
        }
        return base!=0;
    }
    uint32_t pciCfgRead32(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t reg) {
        if (bus<first || bus>last || dev>=32 || fn>=8 || (reg&3)) return ~0u;
        if (current!=bus) {
            OSSafeReleaseNULL(window);current=bus;
            auto md=IOMemoryDescriptor::withAddressRange(base+(uint64_t(bus)<<20),1u<<20,kIODirectionIn,nullptr);
            if (!md) return ~0u;
            window=md->map(kIOMapInhibitCache|kIOMapReadOnly);md->release();
        }
        if (!window || !window->getVirtualAddress() || window->getLength()!=(1u<<20)) return ~0u;
        auto addr=window->getVirtualAddress()+(unsigned(dev)<<15)+(unsigned(fn)<<12)+reg;
        return *reinterpret_cast<volatile const uint32_t *>(addr);
    }

inline uint8_t pciCfgRead8(uint8_t bus, uint8_t dev, uint8_t fn, uint8_t reg) {
    uint32_t v = pciCfgRead32(bus, dev, fn, reg & 0xfcU);
    return static_cast<uint8_t>((v >> ((reg & 3U) * 8U)) & 0xffU);
}

// Returns PCIe Capability Device/Port Type (0x0..0xf), or 0xff if no PCIe cap.
uint8_t findPciePortType(uint8_t bus, uint8_t dev, uint8_t fn) {
    uint32_t cmdSts = pciCfgRead32(bus, dev, fn, 0x04);
    if (!(cmdSts & (1U << 20))) { // PCI Status bit 4: Capabilities List
        return 0xffU;
    }
    uint8_t ptr = pciCfgRead8(bus, dev, fn, 0x34) & 0xfcU;
    for (uint8_t i = 0; i < 48 && ptr >= 0x40; i++) {
        uint32_t cap = pciCfgRead32(bus, dev, fn, ptr);
        uint8_t capId = static_cast<uint8_t>(cap & 0xffU);
        if (capId == 0x10U) { // PCI Express Capability
            return static_cast<uint8_t>((cap >> 20) & 0xfU);
        }
        uint8_t next = static_cast<uint8_t>((cap >> 8) & 0xfcU);
        if (next == ptr) {
            break;
        }
        ptr = next;
    }
    return 0xffU;
}

static bool parseHexU64(const char *s, uint64_t *outVal) {
    if (!s || !outVal) {
        return false;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    uint64_t val = 0;
    bool any = false;
    while (*s) {
        char c = *s++;
        uint8_t d;
        if (c >= '0' && c <= '9') {
            d = static_cast<uint8_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = static_cast<uint8_t>(10 + (c - 'a'));
        } else if (c >= 'A' && c <= 'F') {
            d = static_cast<uint8_t>(10 + (c - 'A'));
        } else {
            break;
        }
        val = (val << 4) | d;
        any = true;
    }
    if (!any) {
        return false;
    }
    *outVal = val;
    return true;
}

// Mirrors IOPCIConfigurator::matchDTEntry() matching against gIODTPlane children.
static IORegistryEntry *findDTChildByDevFn(IORegistryEntry *parent, uint8_t dev, uint8_t fn) {
    if (!parent || !gIODTPlane) {
        return nullptr;
    }
    OSIterator *iter = parent->getChildIterator(gIODTPlane);
    if (!iter) {
        return nullptr;
    }
    IORegistryEntry *found = nullptr;
    while (IORegistryEntry *child = OSDynamicCast(IORegistryEntry, iter->getNextObject())) {
        if (child->inPlane(gIOServicePlane)) {
            continue;
        }
        const OSSymbol *loc = child->copyLocation();
        if (!loc) {
            loc = child->copyLocation(gIODTPlane);
        }
        if (loc) {
            uint64_t devfn = 0;
            if (parseHexU64(loc->getCStringNoCopy(), &devfn)) {
                uint32_t d = static_cast<uint32_t>((devfn >> 16) & 0x1fULL);
                uint32_t f = static_cast<uint32_t>(devfn & 0x7ULL);
                bool fnAll = ((devfn & 0xffffULL) == 0xffffULL);
                if (d == dev && (fnAll || f == fn)) {
                    found = child;
                    loc->release();
                    break;
                }
            }
            loc->release();
        }
    }
    iter->release();
    return found;
}

static IORegistryEntry *createDTChild(IORegistryEntry *parent, const char *name,
                                      uint8_t dev, uint8_t fn) {
    if (!parent || !name || !gIODTPlane) {
        return nullptr;
    }
    OSDictionary *props = OSDictionary::withCapacity(4);
    if (!props) {
        return nullptr;
    }
    IORegistryEntry *entry = OSTypeAlloc(IORegistryEntry);
    if (!entry || !entry->init(props)) {
        OSSafeReleaseNULL(entry);
        props->release();
        return nullptr;
    }
    props->release();

    entry->setName(name);
    char locBuf[16];
    uint32_t adr = (static_cast<uint32_t>(dev & 0x1fU) << 16)
                 | static_cast<uint32_t>(fn & 0x7U);
    snprintf(locBuf, sizeof(locBuf), "%x", adr);
    entry->setLocation(locBuf);

    if (!entry->attachToParent(parent, gIODTPlane)) {
        entry->release();
        return nullptr;
    }
    // Parent in gIODTPlane now retains entry; drop our creation ref so
    // IOPCIConfigurator's nub->init(dtEntry, gIODTPlane) frees it on replacement.
    entry->release();
    return entry;
}

int8_t findMapleRidgeXhciDsb(uint8_t upsbSecBus, uint8_t upsbSubBus) {
    for (uint8_t d = 0; d < 32; d++) {
        uint32_t vd = pciCfgRead32(upsbSecBus, d, 0, 0x00);
        if ((vd & 0xffffU) == 0xffffU) {
            continue;
        }
        uint8_t hdr = pciCfgRead8(upsbSecBus, d, 0, 0x0e);
        if ((hdr & 0x7fU) != 0x01U) {
            continue;
        }
        uint32_t busReg = pciCfgRead32(upsbSecBus, d, 0, 0x18);
        uint8_t dsbSec = static_cast<uint8_t>((busReg >> 8) & 0xffU);
        if (dsbSec <= upsbSecBus || dsbSec > upsbSubBus) {
            continue;
        }
        uint32_t childVd = pciCfgRead32(dsbSec, 0, 0, 0x00);
        uint16_t cVid = static_cast<uint16_t>(childVd & 0xffffU);
        uint16_t cDid = static_cast<uint16_t>((childVd >> 16) & 0xffffU);
        if (cVid == 0xffffU) {
            continue;
        }
        uint32_t classCode = pciCfgRead32(dsbSec, 0, 0, 0x08) >> 8;
        if ((cVid == USB4_PCI_VENDOR_INTEL &&
             (cDid == kMapleRidge4CXhciDid || cDid == kMapleRidge2CXhciDid)) ||
            classCode == 0x0c0330U) {
            return static_cast<int8_t>(d);
        }
    }
    return -1;
}

static void injectMapleRidgeDT(IORegistryEntry *acpiRoot, const PciHop *path,
                               uint8_t pathLen, uint16_t upsbDid, int8_t xhciDsbDev,
                               BridgePrepStats *stats) {
    if (!acpiRoot || !path || pathLen < 2 || !stats) {
        return;
    }

    stats->foundMapleRidge++;
    stats->lastRpDev   = path[0].dev;
    stats->lastRpFn    = path[0].fn;
    stats->lastUpsbDid = upsbDid;
    stats->lastXhciDsb = xhciDsbDev;

    // Walk/create parent bridge chain down to the parent of UPSB (typically RPxx).
    IORegistryEntry *cur = acpiRoot;
    for (uint8_t i = 0; i < pathLen - 1; i++) {
        IORegistryEntry *next = findDTChildByDevFn(cur, path[i].dev, path[i].fn);
        if (!next) {
            char nameBuf[16];
            snprintf(nameBuf, sizeof(nameBuf), "RP%02X", path[i].dev);
            next = createDTChild(cur, nameBuf, path[i].dev, path[i].fn);
            if (!next) {
                return;
            }
        }
        cur = next;
    }

    // If BIOS or a user SSDT already supplies "PCI-Thunderbolt" anywhere under
    // this root port, leave it completely untouched.
    if (OSObject *existing = cur->copyProperty("PCI-Thunderbolt", gIODTPlane,
                                               kIORegistryIterateRecursively)) {
        existing->release();
        stats->skippedExisting++;
        IOLog("OpenUSB4BridgePrep: RP(%02x.%u) already has PCI-Thunderbolt in DT, skipping\n",
              path[0].dev, path[0].fn);
        return;
    }

    // Reuse an existing child at UPSB's (dev, fn) (e.g., generic BIOS PXSX@0)
    // or create UPSB@0 so IOPCIConfigurator::matchDTEntry() binds it directly.
    uint8_t upsbDev = path[pathLen - 1].dev;
    uint8_t upsbFn  = path[pathLen - 1].fn;
    IORegistryEntry *upsb = findDTChildByDevFn(cur, upsbDev, upsbFn);
    if (!upsb) {
        upsb = createDTChild(cur, "UPSB", upsbDev, upsbFn);
        if (!upsb) {
            return;
        }
    }

    if (OSNumber *one = OSNumber::withNumber(1ULL, 32)) {
        upsb->setProperty("PCI-Thunderbolt", one);
        one->release();
    }
    if (!upsb->getProperty("built-in")) {
        uint8_t zeroByte = 0;
        if (OSData *bi = OSData::withBytes(&zeroByte, 1)) {
            upsb->setProperty("built-in", bi);
            bi->release();
        }
    }

    // Mark the internal xHCI DSB as non-hotplug (kPCIStaticShared) so
    // IOPCIConfigurator does not waste hot-plug Bus/MMIO windows on xHCI
    // and marks the host bridge as USB-C/TB (_isUSBCSystem = true).
    if (xhciDsbDev >= 0) {
        uint8_t d = static_cast<uint8_t>(xhciDsbDev);
        IORegistryEntry *dsb = findDTChildByDevFn(upsb, d, 0);
        if (!dsb) {
            char dsbName[16];
            snprintf(dsbName, sizeof(dsbName), "DSB%u", d);
            dsb = createDTChild(upsb, dsbName, d, 0);
        }
        if (dsb && !dsb->getProperty("PCIHotplugCapable")) {
            if (OSNumber *zero = OSNumber::withNumber(0ULL, 32)) {
                dsb->setProperty("PCIHotplugCapable", zero);
                zero->release();
            }
        }
    }

    stats->injected++;
    IOLog("OpenUSB4BridgePrep: injected PCI-Thunderbolt for Maple Ridge (8086:%04x) "
          "under RP(%02x.%u), xhci_dsb=%d\n",
          upsbDid, path[0].dev, path[0].fn, static_cast<int>(xhciDsbDev));
}

void scanBusForMapleRidge(IORegistryEntry *acpiRoot, uint8_t bus,
                                 PciHop *path, uint8_t depth,
                                 bool *visitedBus, BridgePrepStats *stats) {
    if (visitedBus[bus] || depth >= kMaxBridgeDepth) {
        return;
    }
    visitedBus[bus] = true;

    for (uint8_t dev = 0; dev < 32; dev++) {
        uint32_t vd0 = pciCfgRead32(bus, dev, 0, 0x00);
        if ((vd0 & 0xffffU) == 0xffffU) {
            continue;
        }
        uint8_t hdr0 = pciCfgRead8(bus, dev, 0, 0x0e);
        uint8_t maxFn = (hdr0 & 0x80U) ? 8U : 1U;

        for (uint8_t fn = 0; fn < maxFn; fn++) {
            uint32_t vd = (fn == 0) ? vd0 : pciCfgRead32(bus, dev, fn, 0x00);
            uint16_t vid = static_cast<uint16_t>(vd & 0xffffU);
            if (vid == 0xffffU) {
                continue;
            }
            uint8_t hdr = (fn == 0) ? hdr0 : pciCfgRead8(bus, dev, fn, 0x0e);
            if ((hdr & 0x7fU) != 0x01U) { // Type 1 PCI-to-PCI bridge only
                continue;
            }

            uint16_t did = static_cast<uint16_t>((vd >> 16) & 0xffffU);
            uint32_t busReg = pciCfgRead32(bus, dev, fn, 0x18);
            uint8_t secBus = static_cast<uint8_t>((busReg >> 8) & 0xffU);
            uint8_t subBus = static_cast<uint8_t>((busReg >> 16) & 0xffU);

            path[depth].dev = dev;
            path[depth].fn  = fn;

            if (depth >= 1 &&
                vid == USB4_PCI_VENDOR_INTEL &&
                (did == kMapleRidge4CBridgeDid || did == kMapleRidge2CBridgeDid) &&
                findPciePortType(bus, dev, fn) == 0x5U) {
                int8_t xhciDsb = (secBus > bus && secBus <= subBus)
                               ? findMapleRidgeXhciDsb(secBus, subBus)
                               : -1;
                injectMapleRidgeDT(acpiRoot, path, static_cast<uint8_t>(depth + 1),
                                   did, xhciDsb, stats);
                continue; // Do not descend below UPSB
            }

            if (secBus > bus && secBus <= subBus && (depth + 1U) < kMaxBridgeDepth) {
                scanBusForMapleRidge(acpiRoot, secBus, path,
                                     static_cast<uint8_t>(depth + 1U),
                                     visitedBus, stats);
            }
        }
    }
}

unsigned amdPhoenixNhiMask() {
    unsigned present=0;
    // The NHI functions must be siblings under the Phoenix 00:08.3 bridge.
    const auto id=pciCfgRead32(0,8,3,0);
    const auto buses=pciCfgRead32(0,8,3,0x18);
    const unsigned bus=(buses>>8)&255;
    if ((id&0xffff)!=kAmdPciVendorId || !bus || buses==~0u || (buses&255) || bus>((buses>>16)&255) ||
        (pciCfgRead32(0,8,3,8)>>8)!=kPciBridgeClassCode || ((pciCfgRead32(0,8,3,12)>>16)&127)!=1) return 0;
    {
        for (uint8_t fn = 5; fn <= 6; fn++) {
            uint32_t vd = pciCfgRead32(static_cast<uint8_t>(bus), 0, fn, 0x00);
            if ((vd & 0xffffu) != kAmdPciVendorId) continue;
            const auto cls = pciCfgRead32(static_cast<uint8_t>(bus), 0, fn, 0x08) >> 8;
            if (!phoenix::match(vd, cls, 0, fn)) continue;
            present |= 1u << (fn-5);
        }
    }
    return present;
}

static void injectAmdSwusDT(IORegistryEntry *acpiRoot, uint8_t rpDev, uint8_t rpFn,
                            BridgePrepStats *stats) {
    if (!acpiRoot || !stats) {
        return;
    }

    IORegistryEntry *rp = findDTChildByDevFn(acpiRoot, rpDev, rpFn);
    if (!rp) {
        char nameBuf[16];
        snprintf(nameBuf, sizeof(nameBuf), "GP%02X", rpDev);
        rp = createDTChild(acpiRoot, nameBuf, rpDev, rpFn);
        if (!rp) {
            return;
        }
    }

    stats->foundAmd++;
    stats->lastAmdRpDev = rpDev;
    stats->lastAmdRpFn  = rpFn;

    // BIOS or a user SSDT already supplying "PCI-Thunderbolt" anywhere under
    // this root port wins; leave it completely untouched.
    if (OSObject *existing = rp->copyProperty("PCI-Thunderbolt", gIODTPlane,
                                               kIORegistryIterateRecursively)) {
        existing->release();
        stats->skippedAmdExisting++;
        IOLog("OpenUSB4BridgePrep: GP(%02x.%u) already has PCI-Thunderbolt in DT, skipping\n",
              rpDev, rpFn);
        return;
    }

    // SWUS is the Titan Ridge upstream switch port at (0,0) behind the root
    // port (per SSDT24 on P916F; created here when ACPI provides no DT
    // entry). Marking it makes IOPCIConfigurator classify GPxx as
    // TunnelRootParent and SWUS as TunnelRoot, exactly like Intel
    // RP -> UPSB, so the xHCI DSB behind SWUS becomes static instead of
    // inheriting ordinary hot-plug classification.
    IORegistryEntry *swus = findDTChildByDevFn(rp, 0, 0);
    if (!swus) {
        swus = createDTChild(rp, "SWUS", 0, 0);
        if (!swus) {
            return;
        }
    }

    if (OSNumber *one = OSNumber::withNumber(1ULL, 32)) {
        swus->setProperty("PCI-Thunderbolt", one);
        one->release();
    }
    if (!swus->getProperty("built-in")) {
        uint8_t zeroByte = 0;
        if (OSData *bi = OSData::withBytes(&zeroByte, 1)) {
            swus->setProperty("built-in", bi);
            bi->release();
        }
    }

    stats->injectedAmd++;
    IOLog("OpenUSB4BridgePrep: injected PCI-Thunderbolt for AMD Phoenix SWUS "
          "under GP(%02x.%u)\n",
          rpDev, rpFn);
}

void scanBusForAmdUsb4(IORegistryEntry *acpiRoot, uint8_t bus,unsigned present,
                              BridgePrepStats *stats) {
    // The Titan Ridge device behind GPxx only appears after OpenUSB4
    // activates the PCIe tunnel, so SWUS cannot be probed via config space
    // here. Detect the always-present 1022:14ef root port and work purely
    // from the DT/ACPI shape instead.
    for (uint8_t dev = 0; dev < 32; dev++) {
        uint32_t vd0 = pciCfgRead32(bus, dev, 0, 0x00);
        if ((vd0 & 0xffffU) == 0xffffU) {
            continue;
        }
        uint8_t hdr0 = pciCfgRead8(bus, dev, 0, 0x0e);
        uint8_t maxFn = (hdr0 & 0x80U) ? 8U : 1U;

        for (uint8_t fn = 0; fn < maxFn; fn++) {
            uint32_t vd = (fn == 0) ? vd0 : pciCfgRead32(bus, dev, fn, 0x00);
            uint16_t vid = static_cast<uint16_t>(vd & 0xffffU);
            uint16_t did = static_cast<uint16_t>((vd >> 16) & 0xffffU);
            if (vid != kAmdPciVendorId || did != kAmdUsb4BridgeDid) {
                continue;
            }
            uint8_t hdr = (fn == 0) ? hdr0 : pciCfgRead8(bus, dev, fn, 0x0e);
            if ((hdr & 0x7fU) != 0x01U) { // Type 1 PCI-to-PCI bridge only
                continue;
            }
            if ((pciCfgRead32(bus, dev, fn, 0x08) >> 8) != kPciBridgeClassCode) {
                continue;
            }
            if (findPciePortType(bus, dev, fn) != 0x4U) { // PCIe Root Port
                continue;
            }
            if (bus==0 && fn==1 && (dev==3 || dev==4) && (present & (1u<<(dev-3))))
                injectAmdSwusDT(acpiRoot, dev, fn, stats);
        }
    }
}

}; // EarlyConfig
} // namespace

IOService *OpenUSB4BridgePrep::probe(IOService *provider, SInt32 * /*score*/) {
    if (!provider) {
        return nullptr;
    }

    int dummy = 0;
    if (PE_parse_boot_argn("-openusb4_off", &dummy, sizeof(dummy)) ||
        PE_parse_boot_argn("-lnlusb4_off", &dummy, sizeof(dummy)) ||
        PE_parse_boot_argn("-openusb4_nobridge", &dummy, sizeof(dummy))) {
        provider->setProperty("OpenUSB4_BridgePrep", "disabled_bootarg");
        return nullptr;
    }

    IOACPIPlatformDevice *acpiRoot = OSDynamicCast(IOACPIPlatformDevice, provider);
    if (!acpiRoot) {
        return nullptr;
    }

    if (provider->getProperty("OpenUSB4_BridgePrep")) {
        return nullptr; // Already ran on this host bridge
    }
    if (provider->getProperty("IOPCIConfigured")) {
        provider->setProperty("OpenUSB4_BridgePrep", "skipped_post_pci");
        return nullptr;
    }

    UInt32 seg = 0;
    if (acpiRoot->evaluateInteger("_SEG", &seg) == kIOReturnSuccess && seg != 0) {
        provider->setProperty("OpenUSB4_BridgePrep", "skipped_nonzero_seg");
        return nullptr;
    }

    UInt32 bbn = 0;
    if (acpiRoot->evaluateInteger("_BBN", &bbn) != kIOReturnSuccess) {
        bbn = 0;
    }
    if (bbn > 255) {
        provider->setProperty("OpenUSB4_BridgePrep", "skipped_bad_bbn");
        return nullptr;
    }

    bool visitedBus[256] = {};
    PciHop path[kMaxBridgeDepth] = {};
    BridgePrepStats stats = {};
    stats.lastXhciDsb = -1;

    EarlyConfig config;
    if (!config.open(acpiRoot->getACPITableData("MCFG"),bbn)) {
        provider->setProperty("OpenUSB4_BridgePrep","skipped_invalid_ecam");return nullptr;
    }
    config.scanBusForMapleRidge(provider, static_cast<uint8_t>(bbn), path, 0, visitedBus, &stats);
    if (!bbn && PE_parse_boot_argn("-xyusb4cm",&dummy,sizeof(dummy))) {
        if (auto present=config.amdPhoenixNhiMask()) config.scanBusForAmdUsb4(provider,0,present,&stats);
    }

    char diag[224];
    if (stats.foundMapleRidge == 0 && stats.foundAmd == 0) {
        snprintf(diag, sizeof(diag), "ok_no_maple_ridge (pre_pci=1 bbn=%u)",
                 static_cast<unsigned>(bbn));
    } else {
        snprintf(diag, sizeof(diag),
                 "found=%u injected=%u skipped_existing=%u last_rp=%02x.%u upsb=0x%04x xhci_dsb=%d amd_found=%u amd_injected=%u amd_skipped=%u last_gp=%02x.%u (pre_pci=1)",
                 stats.foundMapleRidge, stats.injected, stats.skippedExisting,
                 stats.lastRpDev, stats.lastRpFn, stats.lastUpsbDid,
                 static_cast<int>(stats.lastXhciDsb),
                 stats.foundAmd, stats.injectedAmd, stats.skippedAmdExisting,
                 stats.lastAmdRpDev, stats.lastAmdRpFn);
    }
    provider->setProperty("OpenUSB4_BridgePrep", diag);

    // Always decline so AppleACPIPCI (score 5000) claims and configures PC00 normally.
    return nullptr;
}
