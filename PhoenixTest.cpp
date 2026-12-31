#include "Phoenix.hpp"
#include "PhoenixProtocol.hpp"
#include "idle.hpp"
#include "router.hpp"
#include <cassert>
#include <map>
struct Mock {
    std::map<unsigned,uint32_t> regs;
    unsigned calls=0,fail=0;
    bool allocated=false,stall=false,submitted=false;
    bool delayedDR=false;
    void delay() { if (delayedDR && (at({0,6,34})&1024)) at({0,6,40})&=~(1u<<31); }
    uint32_t &at(phoenix::Reg r) {
        return regs[(unsigned(r.route)<<24)|(unsigned(r.port)<<18)|(unsigned(r.space)<<16)|r.off];
    }
    bool operator()(bool write,phoenix::Reg r,uint32_t *v) {
        submitted=false;
        if (++calls==fail) return false;
        submitted=write;
        for(unsigned i=0;i<r.count;i++,r.off++) {
            if (!write) {v[i]=at(r);continue;}
            at(r)=v[i];
            if (r.space==kUSB4SpaceSwitch && r.off==26) {
                at(r)&=0xffff;
                if (at(r)==17) allocated=true;
                if (at(r)==18) allocated=false;
            }
            if (r.space==kUSB4SpacePort && r.off==38) at(r)&=~(1u<<25);
            if (!r.route && r.port==6 && r.off==34 && !stall) at({0,6,33})=v[i]&(1u<<31);
        }
        return true;
    }
    Mock() {
        for (auto r:{phoenix::Reg{0,6,5},phoenix::Reg{0,1,5},phoenix::Reg{1,7,5},phoenix::Reg{1,2,5}})
            at(r)=15|(15<<11);
        at({0,1,4})=at({1,2,4})=64<<20;
        at({1,7,34})=64;
        at({0,6,36})=at({1,7,36})=0x2300;
        at({0,6,39})=1u<<31;
    }
};
static void protocols(bool dp) {
    auto start=[&](phoenix::Protocol &p,Mock &m){return p.start(m,{6,32},{7,32},1,2,48,dp,true);};
    Mock good;phoenix::Protocol path={};
    assert(start(path,good));
    const unsigned calls=good.calls;
    assert(good.at({0,6,16,kUSB4SpaceHops})>>31);
    assert((good.at({1,2,18,kUSB4SpaceHops})>>31)==unsigned(dp));
    assert(good.allocated==dp);
    assert(path.stop(good) && !good.allocated && !path.used);
    for (unsigned fail=1;fail<=good.calls-calls;fail++) {
        Mock m;phoenix::Protocol p={};
        assert(start(p,m));
        m.fail=m.calls+fail;
        assert(!p.stop(m) && p.pending());
        assert(p.stop(m) && !p.pending() && !m.allocated);
    }
    assert(!good.at({0,6,16,kUSB4SpaceHops}) && !good.at({1,2,18,kUSB4SpaceHops}));
    for(unsigned fail=1;fail<=calls;fail++) {
        Mock m;m.fail=fail;phoenix::Protocol p={};
        assert(!start(p,m));
        p.stop(m);
        assert(!(m.at({0,6,32})>>31) && !(m.at({1,7,32})>>31));
        assert(!m.at({0,6,16,kUSB4SpaceHops}) && !m.at({1,2,18,kUSB4SpaceHops}));
        assert(!m.allocated);
    }
    Mock busy;busy.at({1,2,16,kUSB4SpaceHops})=1u<<31;
    assert(!start(path,busy));path.stop(busy);
    assert(busy.at({1,2,16,kUSB4SpaceHops})==1u<<31);
    Mock timeout;timeout.stall=true;timeout.at({0,6,39})=0;
    assert(!start(path,timeout));path.stop(timeout);
}
static void dock() {
    using namespace phoenix;
    assert(usb4Cmuv(0x20,0)==16 && usb4Cmuv(0x40,0)==32 && usb4Cmuv(0x10,0x5700)==0x57);
    Mock sink; Protocol dpOnly={};dpOnly.host={6,32};dpOnly.dpLimit=32;
    sink.at({0,6,34})=1u<<20;sink.at({0,6,40})=0xc0000008u;sink.delayedDR=true;
    assert(dpOnly.serviceDP(sink) && dpOnly.dpUnits==8 && !(sink.at({0,6,34})&1024));
    assert(primaryLane(true,2,0xc0) && !primaryLane(true,3,0));
    assert(primaryLane(false,3,0) && !primaryLane(false,2,0));
    assert(available(64<<20|12,33)==17 && !available(46<<20|12,33));
    for (unsigned fault=0,limit=0;fault<=limit;fault++) {
        Mock m; Protocol usb={},dp={}; Path pci={};
        m.at({0,6,5})=8|(8<<11);m.at({1,7,5})=8|(8<<11);
        m.at({0,8,5})=9|(8<<11);m.at({1,9,5})=8|(9<<11);
        m.at({0,8,36})=m.at({1,9,36})=0x2300;
        m.at({0,8,39})=1u<<31;m.at({1,9,34})=64;
        assert(usb.start(m,{6,32},{7,32},1,2,48,false,true,9));
        unsigned base=m.calls;
        if(fault) m.fail=base+fault;
        assert(dp.start(m,{8,32},{9,32},1,2,48,true,true,10,32,true)==!fault);
        if(!fault) {
            limit=m.calls-base;
            auto io=[&](bool w,const Path::Entry &e,unsigned i,uint32_t *v){
                return m(w,{uint8_t(e.route),uint8_t(e.port),uint16_t(e.offset),
                       uint8_t(i<4?kUSB4SpaceHops:kUSB4SpacePort),uint8_t(i<4?2:1)},v);
            };
            assert(pci.activate(io,1,5,32,48,2,3,32,29,17,true));
            for(unsigned id=8;id<=11;id++) assert(m.at({1,2,uint16_t(id*2),kUSB4SpaceHops})>>31);
            assert((m.at({0,8,18,kUSB4SpaceHops})&2047)==11);
            assert(pci.restore(io));
        }
        assert(dp.stop(m) && !m.allocated);
        assert(m.at({0,1,18,kUSB4SpaceHops})>>31);
        assert(m.at({0,1,48+USB4_PORT_CS_19})&USB4_PORT_CS_19_PC);
        assert(usb.stop(m));
        assert(!m.at({0,1,48+USB4_PORT_CS_19}));
        for(unsigned id=8;id<=11;id++) assert(!m.at({1,2,uint16_t(id*2),kUSB4SpaceHops}));
    }
}
int main() {
    for (unsigned fault=0;fault<11;fault++) {
        phoenix::DmaPath d={};unsigned step=0;uint32_t regs[2][2]={{27,2},{8,1}};
        auto io=[&](bool write,const phoenix::DmaPath::Hop &h,uint32_t *v){
            auto &r=regs[h.port-1];
            for(int i=0;i<2;i++) {if(write) r[i]=v[i];else v[i]=r[i];}
            return step++!=fault;
        };
        bool ok=d.program(io,1,8,1,2,16) && d.program(io,2,1,8,1,0);
        assert(ok==(fault>=6));
        if(!d.restore(io)) assert(d.used && d.restore(io));
        assert(!d.used && regs[0][0]==27 && regs[0][1]==2 && regs[1][0]==8 && regs[1][1]==1);
    }
    assert(!usb4VersionIsUsb4(0x10) && usb4VersionIsUsb4(0x20));
    assert(!xy42::empty(2,0,0x14ef1022,0,false));
    assert(!xy42::empty(7,1,0x14ef1022,0,false));
    assert(!xy42::empty(7,0,0x14ef1022,0,true));
    assert(xy42::empty(7,0,0x14ef1022,0,false));
    for (unsigned mode=0;mode<3;mode++) {
        unsigned elapsed=0,writes=0;
        int rc=xy51::suspendRouter([&](unsigned reg,unsigned &v){
            v=reg==5?0:(1u<<24)|unsigned(mode==1 || (mode==0 && writes));return true;
        },[&](unsigned){++writes;return true;},[&](){++elapsed;},[&](){return elapsed;});
        assert((rc>0)==(mode==0));
        if(mode==1) assert(!writes);
    }
    for (int fault=0;fault<18;fault++) {
        phoenix::Path path={};uint32_t regs[7][2]={};
        bool restoring=false;int calls=0;
        auto io=[&](bool write,const phoenix::Path::Entry &e,unsigned i,uint32_t *words){
            if (restoring && fault==17) assert(!e.route);
            if (restoring && calls++==fault && fault<14) return false;
            for(unsigned k=0;k<(i<4?2u:1u);k++) {
                if(write) regs[i][k]=words[k];else words[k]=regs[i][k];
            }
            if (!restoring && write && !i && fault>=14 && fault<=16)
                regs[0][fault==15]^=fault==14?1u<<17:fault==15?1u<<24:1u;
            return true;
        };
        assert(path.activate(io,2,5,32,48,3,8,32,16,16)==(fault<14 || fault==17));
        restoring=true;
        if(fault<14) assert(!path.restore(io) && path.written==7-unsigned(fault)/2);
        assert(path.restore(io,fault==17) && !path.written);
    }
    for(unsigned s=0;s<16;s++) {
        assert(phoenix::disconnected(true,s)==(s==0 || s==7));
        assert(phoenix::disconnected(false,s)==(s!=2));
    }
    assert(phoenix::rescanOffline(0x14ef1022,0,true,false));
    assert(!phoenix::rescanOffline(0x14ef1022,0x2000,true,false));
    assert(!phoenix::rescanOffline(0x14ef1022,0xffff,true,false));
    assert(!phoenix::rescanOffline(0xffffffff,0,true,false));
    assert(!phoenix::rescanOffline(0x14ef1022,0,false,false));
    assert(!phoenix::rescanOffline(0x14ef1022,0,true,true));
    dock();
    protocols(false);protocols(true);
    using namespace phoenix;
    assert(selectMode(5,2,0,0,0,0)==Mode::usb && selectMode(6,3,0,0,0,0)==Mode::display);
    assert(selectMode(5,4,0,0,0,0)==Mode::network && selectMode(5,5,0,0,0,0)==Mode::automatic && selectMode(6,6,0,0,0,0)==Mode::invalid);
    assert(selectMode(6,-1,1,0,1,0)==Mode::invalid && selectMode(6,-1,0,0,0,1)==Mode::network);
    assert(irqMask(false)==8 && irqMask(true)==26);
    uint8_t local[16]={1},remote[16]={2},invalid[16]={};
    assert(validPeer(remote,local) && !validPeer(local,local) && !validPeer(invalid,local));
    for (auto &v:invalid) v=255;
    assert(!validPeer(invalid,local));
    assert(!loginReject(100,0,7,7) && !loginReject(84,0,7,7));
    assert(loginReject(83,0,7,7) && loginReject(100,1,7,7));
    assert(loginReject(100,0,6,7) && loginReject(100,0,0,0));
    const auto en=NHI_RING_FLAG_ENABLE,fc=NHI_RING_FLAG_E2E_FC;
    assert(networkReady(en,en,false) && networkReady(en,en|fc|4096,true));
    assert(!networkReady(0,en,false) && !networkReady(en,~0u,true) && !networkReady(en,en,true));
    assert(!networkReady(en,en|fc|8192,true) && !networkReady(en|NHI_RING_FLAG_RAW,en,false));
    assert(idleDelay(0)==2000 && idleDelay(4)==5000 && idleDelay(100)==10000);
    BondJournal journal{};uint32_t live=0x8030;
    assert(journal.save(2,3,32,0x10,0x30) && journal.save(2,3,32,0x30,live));
    auto io=[&](bool w,uint64_t,uint8_t,uint8_t,uint32_t &v){if(w)live=v;else v=live;return true;};
    live|=1u<<26;
    assert(journal.restore(io) && live==((1u<<26)|0x10) && !journal.count);
    assert(netRoute(1,1,false) && !netRoute(1,1,true) && !netRoute(0x101,1,false) && !netRoute(0,0,false));
    assert(!memoryWindow(0x0000fff0) && !memoryWindow(0x0001fff1,~0u,0));
    assert(memoryWindow(0xb080b060) && memoryWindow(0x10011001,1,1));
    assert(ringsIdle(0x40000000,0x40000000));
    for (int failure=-1; failure<21; ++failure) {
        Path p={};
        uint32_t regs[7][2]={};
        int step=0;
        auto io=[&](bool write,const Path::Entry &e,unsigned i,uint32_t *words){
            assert(i<7 && e.port && e.offset);
            for (unsigned k=0;k<(i<4?2u:1u);k++) {
                if (write) regs[i][k]=words[k]; else words[k]=regs[i][k];
            }
            return step++!=failure;
        };
        assert(p.activate(io,1,8,32,56,1,9,32,12,16)==(failure<0));
        if (failure<0) {
            assert(p.written==7 && (regs[6][0]&USB4_PORT_CS_19_PC));
            assert(p.entries[0].route==1 && p.entries[2].route==0);
            for(unsigned i=0;i<6;i++) assert(regs[i][0]>>31);
        }
        assert(p.restore(io));
        for(auto &r:regs) assert(!r[0] && !r[1]);
        regs[4][0]=1u<<31;
        assert(!p.activate(io,1,8,32,56,1,9,32,12,16) && !p.written);
    }
    for (unsigned i=0;i<2;i++) {
        unsigned id=0x16681022+(i<<16);
        assert(bridge(5+i,0,3+i,1,0x14ef1022,0x060400));
        assert(!bridge(5+i,0,4-i,1,0x14ef1022,0x060400));
        assert(!bridge(5+i,1,3+i,1,0x14ef1022,0x060400));
        assert(match(id,0xc0340,0,5+i));
        assert(!match(id,0xc0340,0,6-i));
        assert(!match(id,0xc0330,0,5+i));
        assert(!match(id,0xc0340,1,5+i));
        assert(!match(id ^ 1u,0xc0340,0,5+i));
    }
    assert(!match(0x162e1022,0xc0340,0,5));
    assert(grant(0,15,4) && !grant(0,3,4) && !grant(16,15,4));
    assert(ringsIdle(0,0) && !ringsIdle(~0u,0) && !ringsIdle(0,1u<<31));
    assert(dmaMode(4)==(1u<<17));
    assert(!usb4LookupHostRouterName(0x8086,0x1668));
    assert(usb4LookupHostRouterName(0x8086,0x15d9));
    constexpr unsigned len=NHI_REG_HOP_COUNT+4;
    for (unsigned pm=1;pm<=3;pm++) assert(blocked(pm,2,len));
    assert(blocked(0xffff,2,len) && blocked(0,0,len) && blocked(0,2,len-1));
    assert(!blocked(0,2,len) && blocked(0,0xffff,len));
    assert(!valid(0) && !valid(~0u) && !valid(0xff0001));
    assert(valid(0x400010) && hops(0x400010)==16 && version(0x400010)==64);
}
