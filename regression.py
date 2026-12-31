"""Offline regression cases against extracted R73 production functions."""
from pathlib import Path
import subprocess,tempfile
root=Path(__file__).resolve().parent
def section(file,start,end):
    text=(root/file).read_text()
    pos=text.index(start)
    return text[pos:text.index(end,pos)]
cpp='OpenUSB4.cpp'
code=r'''
#include "USB4Regs.hpp"
#include <cassert>
#include <cstring>
#define OSSwapBigToHostInt32 __builtin_bswap32
void clock_get_uptime(uint64_t *p){*p=100;}
void absolutetime_to_nanoseconds(uint64_t t,uint64_t *p){*p=t;}
struct USB4PortSlot {unsigned lane0Port=2;};
struct OpenUSB4 {
    unsigned fPeerRequests=0,fPeerSequences=0,fIdleChecks=0;
'''+section('OpenUSB4.hpp','unsigned stale70{','    bool cfgBudget')+r'''
    unsigned fSubmitted=0,fRingRestarts=0,fPortGeneration=0,fIdentityGeneration=0,fPendingProbeMask=0;
    uint64_t fSentAt[4]={},fRouterIdentity=0;
    unsigned fRouterModel=0,fChildUp=1;
    bool fPhoenix=true,fSleeping=false,fPhoenixOwned=true,fRingsStarted=true,fControlHeld=false,ringHeld70=false;
    bool fXdUp=false,fNetHeld=false,fNetRingStarted=false,fDeparted=false,fRebuilt=false,fPreservedPCI=false,fXY42Idle=false;
    struct {unsigned used=0;} fDmaPath;
    unsigned fLiveEntry=0,uid=1;bool idle=true;
    enum class ChildState{unknown,removing,empty};
    struct View{ChildState state;unsigned entry;};
    View inspectBridge(USB4PortSlot*){return {ChildState::empty,0};}
    void recordStage(const char*,unsigned=0){} void setProperty(const char*,uint64_t,int){}
    void drainOwned(){} void stopControlRings(){fRingsStarted=false;fXY42Idle=idle;fControlHeld=!idle;}
    bool initControlRings(){assert(fXY42Idle);stale70=0;return fRingsStarted=true;}
    bool recoverSequences();bool routerIdentity(USB4PortSlot*,bool);
    bool cfgRead(unsigned,unsigned,unsigned,unsigned off,unsigned,uint32_t *v,unsigned,uint8_t *port=nullptr){
        if(!off){*port=3;v[0]=42;v[4]=0x20000000;}else v[1]=uid;
        return true;
    }
};
'''+section(cpp,'void OpenUSB4::trackRequest','void OpenUSB4::notePortEvent')+section(cpp,'bool OpenUSB4::recoverSequences','bool OpenUSB4::cfgRead(')+section(cpp,'bool OpenUSB4::routerIdentity','void OpenUSB4::checkEnumeration')+r'''
int main(){
    OpenUSB4 a;USB4PortSlot slot;
    assert(a.routerIdentity(&slot,true) && a.fChildUp==3);
    for(int i=0;i<7;i++)assert(a.routerIdentity(&slot,false));
    a.uid++;assert(!a.routerIdentity(&slot,false) && a.fDeparted);
    OpenUSB4 b;
    for(unsigned i=0;i<4;i++)b.trackRequest(0,i<<27,kUSB4PkgRead,4);
    assert(b.stale70==15);auto held=b;held.idle=false;
    assert(!held.recoverSequences() && held.stale70==15 && held.fControlHeld);
    auto late=b;uint32_t reply[4]={};assert(!late.acceptReply(kUSB4PkgRead,reply,4,4));
    assert(late.stale70==14 && late.fLateReplies==1);
    auto mixed=b;mixed.fRequests[1].pdf=kUSB4PkgWrite;
    assert(mixed.recoverSequences() && mixed.stale70==2);
    auto writes=b;for(auto &r:writes.fRequests)r.pdf=kUSB4PkgWrite;
    assert(!writes.recoverSequences() && !writes.fRingRestarts && writes.stale70==15);
    assert(b.recoverSequences() && b.fRingRestarts==1 && !b.stale70);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    out=Path(tmp)/'test'
    subprocess.run(['clang++','-std=c++17','-I',str(root),'-x','c++','-','-o',str(out)],input=code,text=True,check=True)
    subprocess.run([out],check=True)
print('PASS: upstream swap, UID change, sequence recovery, held DMA, late reply')
