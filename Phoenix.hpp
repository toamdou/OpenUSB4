#pragma once
#include "USB4Regs.hpp"
namespace phoenix {
// Only undo writable fields that this attempt changed. Hardware owns the live width.
struct BondJournal {
    struct Edit {uint64_t route;uint8_t port,cap;uint32_t before,after,mask;} edits[5];
    unsigned count;
    bool save(uint64_t route,uint8_t port,uint8_t cap,uint32_t before,uint32_t after) {
        const auto mask=(before^after)&(USB4_LANE_CS_1_TARGET_WIDTH_MASK|USB4_LANE_CS_1_LB);
        if (!mask) return true;
        if (count>=5) return false;
        edits[count++]={route,port,cap,before,after,mask};return true;
    }
    template<class IO> bool restore(IO io) {
        while (count) {
            const auto &e=edits[count-1];uint32_t live=0;
            if (!io(false,e.route,e.port,e.cap,live)) return false;
            if ((live^e.before)&e.mask) {
                if ((live^e.after)&e.mask) return false;
                live=(live&~e.mask)|(e.before&e.mask);
                if (!io(true,e.route,e.port,e.cap,live) || !io(false,e.route,e.port,e.cap,live) ||
                    ((live^e.before)&e.mask)) return false;
            }
            --count;
        }
        return true;
    }
};
inline bool validPeer(const uint8_t *peer,const uint8_t *local) {
    unsigned any=0,all=255,diff=0;
    for (unsigned i=0;i<16;i++) {any|=peer[i];all&=peer[i];diff|=peer[i]^local[i];}
    return any && all!=255 && diff;
}
// TBIP command_id correlates requests. Peers can use their own 2-bit XDomain
// sequence counter. Route, UUIDs and port generation are checked by the caller.
inline const char *loginReject(unsigned len,unsigned status,unsigned cmd,unsigned pending) {
    if (len<84) return "short_login_reply";
    if (!pending) return "no_pending_login";
    if (cmd!=pending) return "login_command_mismatch";
    if (status) return "login_peer_error";
    return nullptr;
}
inline unsigned idleDelay(unsigned checks) {return checks<3?2000:checks<6?5000:10000;}
inline bool networkReady(uint32_t tx,uint32_t rx,bool e2e) {
    const uint32_t mask=NHI_RING_FLAG_ENABLE|NHI_RING_FLAG_RAW|NHI_RING_FLAG_E2E_FC;
    return (tx&mask)==NHI_RING_FLAG_ENABLE && (rx&mask)==(NHI_RING_FLAG_ENABLE|(e2e?NHI_RING_FLAG_E2E_FC:0u)) &&
        (!e2e || ((rx>>12)&0x7ffu)==1);
}
inline bool disconnected(bool amd,unsigned state) {
    // CL0s, CL1, CL2 and training are not proof of unplug.
    return amd ? (state==0 || state==7) : state!=2;
}
inline bool rescanOffline(uint32_t id,uint16_t status,bool children,bool sleeping) {
    return !sleeping && children && id==0x14ef1022 && status!=0xffff && !(status&(1u<<13));
}
inline bool memoryWindow(uint32_t reg,uint32_t baseHi=0,uint32_t limitHi=0) {
    if (reg==~0u) return false;
    auto base=(uint64_t(baseHi)<<32) | (uint64_t(reg & 0xfff0)<<16);
    auto limit=(uint64_t(limitHi)<<32) | (reg&0xfff00000u) | 0xfffffu;
    return base!=0 && base<=limit;
}
// One physical receptacle per P916F NHI. Program sinks before sources.
struct Path {
    struct Entry {
        unsigned route, port, offset, output, credits;
        uint32_t saved[2];
    } entries[7];
    unsigned written;
    template<class IO> bool restore(IO io,bool departed=false) {
        while (written) {
            unsigned i=written-1;
            auto &e=entries[i];
            // A route can already name the replacement dock.
            if (!(departed && e.route)) {
                uint32_t back[2]={};
                if (!io(true,e,i,e.saved) || !io(false,e,i,back) || back[0]==~0u ||
                    !matches(i,back,e.saved)) return false;
            }
            --written;
        }
        return true;
    }
    static bool matches(unsigned i,const uint32_t *back,const uint32_t *expected) {
        unsigned mask=i<4 ? 0x80ffffffu : i==6 ? USB4_PORT_CS_19_PC : USB4_ADP_PCIE_CS_0_PE;
        return !((back[0]^expected[0])&mask) && (i>=4 || !((back[1]^expected[1])&0x0f00070fu));
    }
    template<class IO> bool activate(IO io,unsigned lane,unsigned host,unsigned hc,unsigned uc,
                                     unsigned up,unsigned device,unsigned dc,unsigned hcr,unsigned dcr,bool shared=false) {
        if (written || !lane || !host || !hc || !uc || !up || !device || !dc ||
            lane==host || up==device || !hcr || !dcr || hcr>127 || dcr>127) return false;
        constexpr unsigned off=2*USB4_PCI_HOPID;
        entries[0]={lane,up,off,device,dcr,{}};
        entries[1]={0,host,off,lane,0,{}};
        entries[2]={0,lane,off,host,hcr,{}};
        entries[3]={lane,device,off,up,0,{}};
        entries[4]={lane,device,dc,0,0,{}};
        entries[5]={0,host,hc,0,0,{}};
        entries[6]={0,lane,uc+USB4_PORT_CS_19,0,0,{}};
        for (unsigned i=0;i<7;i++) {
            auto &e=entries[i];
            if (!io(false,e,i,e.saved) || e.saved[0]==~0u ||
                (i==6 ? bool(e.saved[0]&USB4_PORT_CS_19_PC)!=shared : bool(e.saved[0]>>31))) return false;
        }
        for (unsigned i=0;i<(shared?6u:7u);i++) {
            auto &e=entries[i];
            uint32_t v[]={e.saved[0],e.saved[1]}, check[2]={};
            if (i<4) usb4BuildHopEntry(v,USB4_PCI_HOPID,uint8_t(e.output),true,e.credits!=0,uint8_t(e.credits),true,!e.credits);
            else v[0]|=i==6 ? USB4_PORT_CS_19_PC : USB4_ADP_PCIE_CS_0_PE;
            // A lost response can still mean the write reached the router.
            written=i+1;
            if (!io(true,e,i,v) || !io(false,e,i,check) || check[0]==~0u || !matches(i,check,v)) return false;
        }
        return true;
    }
};
// Local XDomain hops need their own journal. A lost write response must
// leave enough information for teardown even before the login completes.
struct DmaPath {
    struct Hop {unsigned port,offset;uint32_t saved[2];} hops[2];
    unsigned used;
    template<class IO> bool program(IO io,unsigned port,unsigned id,unsigned next,unsigned out,unsigned credits) {
        if (used>=2 || !port || !out || !id || id>2047 || !next || next>2047 || credits>127) return false;
        auto &h=hops[used];h={port,id*2,{}};
        if (!io(false,h,h.saved) || (h.saved[0]>>31) || h.saved[1]==~0u) return false;
        uint32_t v[2]={h.saved[0],h.saved[1]},back[2]={};
        usb4BuildHopEntryEx(v,uint16_t(next),uint8_t(out),true,credits!=0,uint8_t(credits),
                            USB4_DMA_PRIORITY,USB4_DMA_WEIGHT,credits!=0,!credits);
        ++used;
        return io(true,h,v) && io(false,h,back) && Path::matches(0,back,v);
    }
    template<class IO> bool restore(IO io) {
        while (used) {
            auto &h=hops[used-1];uint32_t back[2]={};
            if (!io(true,h,h.saved) || !io(false,h,back) || !Path::matches(0,back,h.saved)) return false;
            --used;
        }
        return true;
    }
};
// P916F SSDT24._DSD: both bridges have the same DID, so match by location.
inline unsigned rootDevice(unsigned fn) { return fn==5 ? 3 : fn==6 ? 4 : 0; }
inline bool bridge(unsigned fn,unsigned bus,unsigned dev,unsigned func,uint32_t id,unsigned cls) {
    return rootDevice(fn) && !bus && dev==rootDevice(fn) && func==1 && id==0x14ef1022 && cls==0x060400;
}
inline bool grant(unsigned status,unsigned value,unsigned required) {
    return !(status & ~1U) && (value & required)==required;
}
inline bool ringsIdle(unsigned tx,unsigned rx) { return !((tx | rx) & NHI_RING_FLAG_ENABLE); }
inline unsigned dmaMode(unsigned misc) { return (misc & ~(1u<<2)) | (1u<<17); }
constexpr unsigned clearStatus=0x37808, clearMask=0x38208;
inline const USB4PlatformEntry *match(uint32_t id, uint32_t cls, unsigned dev, unsigned fn) {
    auto p = usb4FindPlatformByNhi(id & 0xffff, id >> 16);
    if (!p || !(p->flags & kUSB4PlatPhoenix) || cls != 0x0c0340 || dev != 0 ||
        !((p->nhiDid == 0x1668 && fn == 5) || (p->nhiDid == 0x1669 && fn == 6))) return nullptr;
    return p;
}
inline const char *blocked(unsigned pm, unsigned cmd, uint64_t length) {
    if (pm >= 0xffff) return "pm-unavailable";
    if (pm & 3) return "not-D0";
    if (cmd == 0xffff || !(cmd & 2)) return "memory-disabled";
    if (length < NHI_REG_HOP_COUNT + 4) return "short-BAR0";
    return nullptr;
}
// Linux v6.14 nhi_probe uses bits 9:0. Preserve the raw value for comparison.
inline unsigned hops(uint32_t cap) { return cap & 0x3ff; }
inline unsigned version(uint32_t cap) { return (cap >> 16) & 255; }
inline bool valid(uint32_t cap) { return hops(cap) && version(cap) != 255; }
}
