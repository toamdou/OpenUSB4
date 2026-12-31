from pathlib import Path as P
import os,subprocess as sp,tempfile
os.umask(0o077);os.environ['TMPDIR']=os.getcwd();s=P('../OpenUSB4.cpp').read_text();h=P('../OpenUSB4.hpp').read_text()
def fn(p):
 i=s.index(p);return s[i:s.index('\n}',i)+2]+'\n'
c=r'''#include "Phoenix.hpp"
#include "PhoenixProtocol.hpp"
#include <cassert>
#include <map>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#define LOG(...)
#define OSSafeReleaseNULL(x) do{delete (x);(x)=nullptr;}while(0)
#define OSSwapHostToBigInt32 __builtin_bswap32
#define OSSwapBigToHostInt32 __builtin_bswap32
#define IOSleep(x) ((void)0)
#define memoryBarrier() ((void)0)
using UInt64=uint64_t;using UInt32=uint32_t;
enum{kIODMACommandOutputHost64=1,kIOReturnSuccess=0,kIODirectionInOut=1};
void clock_get_uptime(uint64_t*p){*p=100;}void absolutetime_to_nanoseconds(uint64_t n,uint64_t*p){*p=n;}
int allocated=0;
struct IOBufferMemoryDescriptor{size_t len;void*v;size_t getLength(){return len;}void complete(int){}~IOBufferMemoryDescriptor(){--allocated;free(v);}};
struct IODMACommand{enum{kMapped=0};struct Segment64{uint64_t fLength,fIOVMAddr;};IOBufferMemoryDescriptor*m;static IODMACommand*withSpecification(...){return new IODMACommand;}int setMemoryDescriptor(IOBufferMemoryDescriptor*p){m=p;return 0;}int gen64IOVMSegments(UInt64*,Segment64*v,UInt32*){*v={m->len,(uint64_t)m->v};return 0;}void clearMemoryDescriptor(){}};
struct Dev{bool isInactive(){return false;}void enable(){}void disable(){}};
'''+h[h.index('#define CTRL_TX_RING_SIZE'):h.index('#define MAX_USB4_PORTS')]+'''struct OpenUSB4{
'''+h[h.index('unsigned stale70{'):h.index('    void trackRequest')]+r'''
unsigned fHopCount=3,fRingRestarts=0,fSubmitted=0,fPortGeneration=0,fTxHead=0,fTxTail=0,fRxCons=0,fRxNext=0;
uint64_t fSentAt[4]={},fTxRingPhys=0,fRxRingPhys=0,fTxBufPhys=0,fRxBufPhys=0;
Dev d,*fPCIDevice=&d,*fInterruptSource=&d;bool fBar0Base=true,fPhoenix=true,fRingsStarted=false,fControlHeld=false,fXY42Idle=false,fPhoenixOwned=true,fSleeping=false,fDeparted=false,ringHeld70=false,fNetRingStarted=false,fNetHeld=false,fXdUp=false,fUseZeroSof=false;
struct{int used=0;}fDmaPath;int fNetPollTimerDummy=0;struct Timer{void setTimeoutMS(int){}}*fNetPollTimer=nullptr;void tbipReclaimTx(){}void tbipPoll(int){}
IOBufferMemoryDescriptor *fTxRingDescMem=nullptr,*fRxRingDescMem=nullptr,*fTxBufMem=nullptr,*fRxBufMem=nullptr;IODMACommand*fPhoenixMaps[4]={};volatile NHIRingDesc*fRxRing=nullptr,*fTxRing=nullptr;uint8_t*fRxBufVirt=nullptr,*fTxBufVirt=nullptr;
int fault=0;std::map<unsigned,unsigned>regs;
IOBufferMemoryDescriptor*allocDMABuffer(size_t n,uint64_t*,void**out){if(fault==3)return nullptr;++allocated;*out=calloc(n,1);return new IOBufferMemoryDescriptor{n,*out};}
void writeMMIO32(unsigned r,unsigned v){if(r==NHI_REG_TX_OPTIONS_BASE && ((fault==1 && !v)||(fault==2&&v)))return;regs[r]=v;}
unsigned readMMIO32(unsigned r){return regs[r];}void publishHexProp(...){}void setProperty(...){}void recordStage(...){}void nhiDisableInterruptsHardware(){regs[NHI_REG_RING_INTERRUPT_BASE]=0;}bool programRing0InterruptVector(){return fault!=4;}void programRingInterruptVector(int){}void phoenixClear(){}void phoenixMask(){}void dispatchDeferredIcmEvent(){}void repostRxSlot(unsigned){}void handleAsyncPacket(uint8_t pdf,const uint32_t*p,unsigned n){acceptReply(pdf,p,n,4);}unsigned drainRxRing(){return drainOwned();}
'''+''.join(fn(k+' OpenUSB4::'+n+'(').replace('OpenUSB4::','') for k,n in [('bool','initControlRings'),('void','stopControlRings'),('bool','reprogramControlRings'),('bool','ensureControlTxSlot'),('bool','txControlPacket'),('void','trackRequest'),('bool','acceptReply'),('uint32_t','drainOwned'),('bool','recoverSequences'),('void','enableInterruptsHardware'),('void','setRx0InterruptMask')])+r'''};
int main(){for(int mode=0;mode<=5;mode++){OpenUSB4 m;assert(m.initControlRings()&&allocated==4);for(unsigned i=0;i<4;i++)m.trackRequest(0,i<<27,kUSB4PkgRead,4);m.fault=mode;
if(mode==5){auto b=(uint32_t*)m.fRxBufVirt;b[4]=__builtin_bswap32(usb4Crc32c(m.fRxBufVirt,16));m.fRxRing[0].meta=nhiMakeDescMeta(20,kUSB4PkgRead,0,NHI_DESC_FLAG_COMPLETED);}
bool result=m.recoverSequences();m.setRx0InterruptMask(true);printf("mode=%d recovered=%d started=%d held=%d buffers=%d txEnabled=%u irq=%u stale=%u restarts=%u\n",mode,result,m.fRingsStarted,m.fControlHeld,allocated,m.regs[NHI_REG_TX_OPTIONS_BASE]>>31,m.regs[NHI_REG_RING_INTERRUPT_BASE],m.stale70,m.fRingRestarts);
if(mode==5)assert(result&&!m.fRingRestarts&&m.stale70==14);if(mode==1){assert(!result&&m.fControlHeld&&!m.fRingsStarted&&allocated==4);uint32_t reply[4]={};m.handleAsyncPacket(kUSB4PkgRead,reply,4);assert(m.stale70==15 && !m.regs[NHI_REG_RING_INTERRUPT_BASE]);assert(!m.txControlPacket(kUSB4PkgRead,reply,3));puts("held ring rejected TX and late reply");}if(mode>=2&&mode<=4){assert(!result&&!allocated&&!m.fRingsStarted&&m.fRestartPending&&!m.regs[NHI_REG_RING_INTERRUPT_BASE]);m.fault=0;assert(m.initControlRings());}m.fault=0;m.stopControlRings();assert(!allocated);}}
'''
with tempfile.TemporaryDirectory(dir='.') as d:
 f=P(d)/'ring';sp.run(['clang++','-std=c++17','-I..','-x','c++','-','-o',str(f)],input=c,text=True,check=True);v=sp.check_output([str(f)],text=True);P('ring.log').write_text(v);print(v)
