"""Run production hotplug, bridge selection and sleep cleanup with simulated hardware."""
from pathlib import Path
import tempfile, subprocess

root=Path(__file__).resolve().parent
s=(root/'OpenUSB4.cpp').read_text()
b=(root/'BridgePrep.cpp').read_text()
def part(src,start,end):
    i=src.index(start)
    return src[i:src.index(end,i)]

code=r'''#include "Phoenix.hpp"
#include "PhoenixProtocol.hpp"
#include <cassert>
#include <cstdio>
#include <map>
#include <set>
'''+part(b,'constexpr uint16_t kAmdPci','struct EarlyConfig')+r'''
using IORegistryEntry=int;
std::map<unsigned,unsigned> config;
std::set<unsigned> selected;
unsigned key(unsigned bus,unsigned dev,unsigned fn,unsigned off){return bus<<16|dev<<11|fn<<8|off;}
uint32_t pciCfgRead32(uint8_t bus,uint8_t dev,uint8_t fn,uint8_t off){auto it=config.find(key(bus,dev,fn,off));return it==config.end()?~0u:it->second;}
void injectAmdSwusDT(int*,uint8_t dev,uint8_t fn,BridgePrepStats*){selected.insert(dev*8+fn);}
'''+part(b,'inline uint8_t pciCfgRead8','static bool parseHexU64')+part(b,'unsigned amdPhoenixNhiMask','static void injectAmdSwusDT')+part(b,'void scanBusForAmdUsb4','}; // EarlyConfig')+r'''
enum {kIOPCIProbeOptionNeedsScan=1,kIOPCIProbeOptionDone=2};
struct Bridge {
    bool child=false,window=false;unsigned scans=0;
    bool isInactive(){return false;}
    unsigned configRead32(unsigned off){return off==0?0x14ef1022:off==32 && window?0xb080b060:0xfff0;}
    unsigned configRead16(unsigned off){return off==4?2:0x2000;}
    unsigned kernelRequestProbe(unsigned){++scans;return 0xe00002c1;}
};
struct USB4PortSlot {unsigned lane0CapOff=1,lane0Port=2,lastLaneState=7,hotPlugRetries=0;bool tunnelActive=false,xdomainActive=false,xdomainProbed=false,bootResetDone=false,adoptedTunnel=false,pciReady=false,ds2SwitchNode=false;Bridge *trpBridge=nullptr;};
struct Timer {void setTimeoutMS(unsigned){}};
struct OpenUSB4 {
    unsigned fPeerRequests=0,fPeerSequences=0,fIdleChecks=0;
    struct PciPlan {unsigned generation,lane,host,hc,uc,up,device,dc,reserved,goal;} fPlan{};
    bool fRetryPCI=false,fRollbackPCI=false;
    unsigned fPciRetries=0,fRouterIdentity=1,fIdentityGeneration=0,fChildUp=3;
    enum class ChildState { unknown,empty,removing,live };
    struct BridgeView {ChildState state;unsigned link,entry;bool bound;};
    unsigned fLiveEntry=0,fPreviousEntry=0;
    unsigned fReplyPort[3]={},fReplyRoute2=0;
    void notePortEvent(bool);
    BridgeView inspectBridge(USB4PortSlot *p){return {p->trpBridge->child?ChildState::live:ChildState::empty,0x2000,42,true};}
    void recordStage(const char*,int=0){} void beginTopology(){} void endTopology(){}
    bool routerIdentity(USB4PortSlot*,bool){fIdentityGeneration=fPortGeneration;return true;} void serviceProtocols(USB4PortSlot*){}
    bool releaseBranch(bool,bool){return true;}
    unsigned fPendingProbeMask=1,fPortCount=1,fXdRoute=0,fPortGeneration=0,state=2,attempts=0,removes=0;
    bool fBondUncertain=false,fXdUp=false,fPhoenix=true,fSleeping=false,fDeparted=false,fPreservedPCI=false,ok=true,success=false;
    USB4PortSlot fPorts[1];phoenix::Path fPath={};uint32_t regs[7][2]={};unsigned writes=0;
    void setRx0InterruptMask(bool){} void publishLinkDiagnostics(const char*){} void setProperty(const char*,const char*){}
    unsigned fScanRetries=0;bool fRebuilt=false;Timer timer,*fHotPlugTimer=&timer;
    phoenix::DmaPath fDmaPath={};bool fOwnPid=false;bool restoreDmaPath(bool){return true;}
    struct Protocol {bool used=false;bool pending(){return used;}} fProtocol,fDisplay;
    void setProperty(const char*,bool){} void setProperty(const char*,uint64_t,int){}
    bool trpHasPciChildren(USB4PortSlot *p){return p->trpBridge->child;}
    bool findLiveTRPChildPciId(USB4PortSlot *p,void*,void*,void*){return trpHasPciChildren(p);}
    void removeDownstreamTbNode(USB4PortSlot*){}
    bool phoenixCheckBridge(USB4PortSlot*,bool);void checkEnumeration(USB4PortSlot*);
    void refreshChild(USB4PortSlot*){} void tearDownDownstreamPCIe(USB4PortSlot*){}
    void usb4PortSetXDomain(USB4PortSlot*,bool){} void xdomainOnDisconnect(){} void scheduleWatchdog(){}
    bool pendingCleanup(){return fPath.written;}
    bool cfgRead(unsigned route,unsigned,unsigned,unsigned off,unsigned n,uint32_t *v,unsigned){if(n==1 && off==4)*v=96u<<20;else if(n==1 && off==2)*v=route?kUSB4PortPCIeUp:kUSB4PortPCIeDown;else if(n>1)v[1]=state<<26;return ok;}
    bool cfgRead(unsigned,unsigned space,unsigned port,unsigned off,unsigned n,uint32_t *v,unsigned,void*,bool sleep){
        return cfg(false,space,port,off,n,v,sleep);}
    bool cfgWrite(unsigned,unsigned space,unsigned port,unsigned off,unsigned n,uint32_t *v,unsigned,bool sleep){
        return cfg(true,space,port,off,n,v,sleep);}
    bool cfg(bool w,unsigned space,unsigned port,unsigned off,unsigned n,uint32_t *v,bool sleep){
        if(fSleeping!=sleep)return false;
        for(unsigned i=0;i<7;i++){auto &e=fPath.entries[i];if(e.offset!=off||e.port!=port||((i<4)!=(space==kUSB4SpaceHops)))continue;
            for(unsigned j=0;j<n;j++){if(w)regs[i][j]=v[j];else v[j]=regs[i][j];}writes+=w;return true;}
        return false;}
    bool phoenixPathIO(bool,const phoenix::Path::Entry&,unsigned,uint32_t*,bool=false);
    bool phoenixUndo(bool=false,bool=false);
    bool bringUpDownstreamPCIe(USB4PortSlot *p){++attempts;return p->tunnelActive=success;}
    void unplugTunnel(USB4PortSlot *p){++removes;p->tunnelActive=false;}
    void hot(){auto self=this;Timer timer,*sender=&timer;bool diagWasDirty=false;
'''+part(s,'    if (self->fPendingProbeMask == 0 && !diagWasDirty)','void OpenUSB4::pollTimerFired')+'};\n'+part(s,'void OpenUSB4::notePortEvent','void OpenUSB4::handleAsyncPacket')+part(s,'bool OpenUSB4::phoenixPathIO','bool OpenUSB4::ProtocolIO::')+part(s,'bool OpenUSB4::phoenixUndo','bool OpenUSB4::pciEvent')+part(s,'bool OpenUSB4::phoenixCheckBridge','bool OpenUSB4::routerIdentity')+part(s,'void OpenUSB4::checkEnumeration','// Physical lane events only')+r'''
int main(){
    for(unsigned bus=0;bus<256;bus++)for(unsigned fn=5;fn<=6;fn++)for(unsigned sub : {0xe0051d05u,0x12341022u,0u,~0u})for(unsigned valid=0;valid<2;valid++){
        config.clear();selected.clear();auto n=key(bus,0,fn,0);config[n]=0x16681022+((fn-5)<<16);config[n+8]=valid?0x0c034000:0x0c033000;config[n+44]=sub;
        for(unsigned d=3;d<=5;d++){auto a=key(0,d,0,0);config[a]=0x1022;config[a+12]=0x00800000;a+=256;config[a]=0x14ef1022;config[a+12]=0x10000;config[a+8]=0x06040000;config[a+4]=1u<<20;config[a+0x34]=0x60;config[a+0x60]=0x400010;}
        auto gp=key(0,8,3,0);config[gp]=0x14eb1022;config[gp+8]=0x06040000;config[gp+12]=0x10000;config[gp+24]=(bus<<8)|(bus<<16);
        unsigned expected=valid && bus;
        auto mask=amdPhoenixNhiMask();assert(mask==(expected<<(fn-5)));BridgePrepStats stats={};scanBusForAmdUsb4(nullptr,0,mask,&stats);
        if (bus==255 && valid) assert(mask==(1u<<(fn-5)));
        config[gp+24]=~0u;assert(!amdPhoenixNhiMask());
        config[gp+24]=0x00ffff00;config[gp+8]=0x0c033000;assert(!amdPhoenixNhiMask());
        assert(selected.size()==expected && (!expected || selected.count((fn-2)*8+1)));
    }
    OpenUSB4 a,b;a.ok=false;a.hot();assert(a.fPendingProbeMask && !a.attempts);
    b.hot();assert(b.fPendingProbeMask && b.attempts==1);b.success=true;b.hot();assert(!b.fPendingProbeMask && b.attempts==2);
    a.ok=true;a.success=true;a.hot();assert(a.attempts==1 && !a.fPendingProbeMask);
    for(int i=0;i<100;i++){a.notePortEvent(true);a.notePortEvent(false);a.fPendingProbeMask=1;a.hot();assert(a.fPorts[0].tunnelActive && !a.fPendingProbeMask);}
    assert(a.fPortGeneration==200 && !b.fPortGeneration);
    assert(a.removes==100 && b.removes==0);
    OpenUSB4 train;train.state=1;for(int i=0;i<8;i++)train.hot();assert(train.fPorts[0].hotPlugRetries==6 && !train.fPendingProbeMask);
    OpenUSB4 pm;assert(pm.fPath.activate([&](auto... x){return pm.phoenixPathIO(x...);},2,5,32,48,3,8,32,16,16));
    pm.fSleeping=true;pm.writes=0;assert(!pm.phoenixUndo(false,false) && pm.fPath.written==7 && !pm.writes);
    assert(pm.phoenixUndo(true,false) && !pm.fPath.written && pm.writes==7);
    pm.fSleeping=false;Bridge bridge;auto slot=pm.fPorts;slot->trpBridge=&bridge;slot->tunnelActive=true;
    assert(pm.fPath.activate([&](auto... x){return pm.phoenixPathIO(x...);},2,5,32,48,3,8,32,16,16));
    for(int i=0;i<7;i++)pm.checkEnumeration(slot);
    assert(bridge.scans==6 && !slot->tunnelActive && !pm.fPath.written && pm.fRebuilt && pm.fPendingProbeMask);
    OpenUSB4 mixed; Bridge empty;
    mixed.regs[6][0]=USB4_PORT_CS_19_PC;
    mixed.fPorts[0].trpBridge=&empty;mixed.fPorts[0].tunnelActive=true;mixed.fProtocol.used=true;
    mixed.fPlan={0,2,5,32,48,3,8,32,16,16};
    assert(mixed.fPath.activate([&](auto... x){return mixed.phoenixPathIO(x...);},2,5,32,48,3,8,32,16,16,true));
    for(int i=0;i<7;i++)mixed.checkEnumeration(mixed.fPorts);
    assert(mixed.fRetryPCI && !mixed.fPath.written && mixed.fPorts[0].tunnelActive);
    mixed.checkEnumeration(mixed.fPorts);
    assert(!mixed.fRetryPCI && mixed.fPath.written==6 && mixed.fProtocol.used && empty.scans==7);
    bridge.child=true;slot->tunnelActive=slot->adoptedTunnel=true;
    for(int i=0;i<8;i++)pm.checkEnumeration(slot);
    assert(slot->tunnelActive && !pm.phoenixCheckBridge(slot,false));
    bridge.window=true;assert(pm.phoenixCheckBridge(slot,false));
    pm.fSleeping=true;assert(!pm.phoenixCheckBridge(slot,true) && bridge.scans==12);
    puts("PASS: 4096 bridge cases, bounded retries, two instances, 100 dock swaps, sleep rollback");
}
'''
with tempfile.TemporaryDirectory() as d:
    path=Path(d)/'replay.cpp'
    path.write_text(code)
    for src in (root/'PhoenixTest.cpp',path):
        out=Path(d)/src.stem
        subprocess.run(['clang++','-std=c++17','-I',str(root),str(src),'-o',str(out)],check=True)
        subprocess.run([str(out)],check=True)
