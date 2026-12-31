from pathlib import Path as P
import subprocess as sp,os,tempfile
os.environ['TMPDIR']=os.getcwd();os.umask(0o077)
def base(n):
 f=P('../'+n+'.py');m={'__file__':str(f)};exec(f.read_text().split('with tempfile.TemporaryDirectory')[0],m);return m['code'].split('int main()')[0]
t=P('../PhoenixTest.cpp').read_text();dp=t[:t.index('static void protocols')].replace("&& r.off==38)","&& r.route && r.off==38)")+r'''
struct Lost:Mock {unsigned drop=0,releases=0;bool operator()(bool w,phoenix::Reg r,uint32_t *v){if(calls+1!=fail && w && r.off==26 && (*v&65535)==18)++releases;bool ok=Mock::operator()(w,r,v);return ok && !(drop==calls && w);}};
int main(){using namespace phoenix;
for(int post=0;post<2;post++){unsigned count=0,triggered=0;for(unsigned k=0;k<=count;k++){Lost m;Protocol p={};assert(p.start(m,{6,32},{7,32},1,2,48,true,true));unsigned start=m.calls;if(k)(post?m.drop:m.fail)=start+k;bool ok=p.stop(m);if(!k)count=m.calls-start;if(!ok)triggered++;for(int j=0;!ok&&j<100;j++)ok=p.stop(m);assert(ok&&!m.allocated&&!p.pending()&&m.releases<=1);}printf("DP post=%d stop=%u faults triggered=%u persistent=0 duplicate RELEASE=0\n",post,count,triggered);}
Mock m;Protocol p={};m.at({0,6,36})|=1u<<28;assert(p.start(m,{6,32},{7,32},1,2,48,true,true,8,0,false,true));m.at({0,6,40})=0xc000000a;assert(!p.serviceDP(m)&&p.dpWaiting&&p.pending()&&(m.at({0,6,34})&1024));m.delayedDR=true;assert(p.serviceDP(m)&&!(m.at({0,6,34})&1024)&&p.dpUnits==10);assert(p.stop(m));puts("DR delayed beyond first window: held CA then completed");}
'''
cb=base('replay').replace('unsigned writes=0;', 'unsigned writes=0;bool failUndo=false,failCredit=false;').replace('if(fSleeping!=sleep)return false;', 'if(w && failUndo){failUndo=false;return false;}if(fSleeping!=sleep)return false;').replace('if(n==1 && off==4)*v=96u<<20;', 'if(n==1 && off==4 && failCredit){failCredit=false;return false;}if(n==1 && off==4)*v=96u<<20;')+r'''
int main(){for(int mode=0;mode<4;mode++){OpenUSB4 m;Bridge b;auto p=m.fPorts;p->trpBridge=&b;p->tunnelActive=true;m.fProtocol.used=true;m.fPlan={0,2,5,32,48,3,8,32,16,16};m.regs[6][0]=USB4_PORT_CS_19_PC;
assert(m.fPath.activate([&](auto... x){return m.phoenixPathIO(x...);},2,5,32,48,3,8,32,16,16,true));
for(int i=0;i<6;i++)m.hot();assert(b.scans==6);m.failUndo=mode==1;m.hot();assert(m.fRollbackPCI==(mode==1));m.failCredit=mode==2;if(mode==3)m.notePortEvent(false);m.hot();printf("mode=%d after 8 callbacks rollback=%d retry=%d PCI writes retained=%u scans=%u pending=%u\n",mode,m.fRollbackPCI,m.fRetryPCI,m.fPath.written,b.scans,m.fPendingProbeMask);
if(!mode)assert(m.fPath.written==6&&b.scans==7);
for(int n=0;n<100;n++){if(m.fPath.written==6 && b.scans>6)b.child=b.window=true;m.fPendingProbeMask=1;m.hot();}assert(m.fProtocol.used && p->tunnelActive);printf("+100 watchdog callbacks: ready=%d scans=%u path=%u retry=%d\n",p->pciReady,b.scans,m.fPath.written,m.fRetryPCI);assert(p->pciReady && b.scans==7);}}
'''
seq=base('regression').replace('unsigned fSubmitted=0','uint8_t fCfgSeq=0;'+P('../OpenUSB4.hpp').read_text().split('bool ringHeld70{false};')[1].split('    bool     fRingsStarted;')[0]+'unsigned fSubmitted=0').replace('stale70=0;return fRingsStarted=true;', 'stale70=0;fReplyPort[0]=fReplyPort[1]=fReplyPort[2]=0;return fRingsStarted=true;')+r'''
int main(){OpenUSB4 m;uint8_t seq;auto req=[&](){assert(m.next70(seq));m.trackRequest(2, (seq<<27)|(kUSB4SpacePort<<25)|(2<<19)|(1<<13)|4,kUSB4PkgRead,4);};for(int i=0;i<4;i++)req();auto old=m.fRequests[0];assert(!m.next70(seq)&&m.recoverSequences());req();assert(seq==0);uint32_t packet[]={0,__builtin_bswap32(2),__builtin_bswap32(old.address),__builtin_bswap32(123)};assert(!m.acceptReply(kUSB4PkgRead,packet,4,seq));puts("ambiguous old reply rejected");}
'''
# Persistent failure must stop doing credit reads even when watchdog callbacks continue.
permanent=cb.replace('bool failUndo=false','unsigned reads=0;bool failUndo=false').replace('if(n==1 && off==4 && failCredit){failCredit=false;', 'if(n==1 && off==4 && failCredit){++reads;').replace('assert(p->pciReady && b.scans==7);','if(mode==2){assert(m.reads==8 && m.fPciRetries==4 && !p->pciReady);puts("permanent credit failure bounded");}')
undo=cb.replace('bool failUndo=false','unsigned failures=0;bool failUndo=false').replace('failUndo=false;return false;', '++failures;return false;').replace('assert(p->pciReady && b.scans==7);','if(mode==1){assert(m.failures==5 && m.fPciRetries==4 && m.fRollbackPCI && !p->pciReady);puts("permanent cleanup failure bounded");}')
# Exercise the actual wire selection, not just the retired-tag rejection path.
source=P('../OpenUSB4.cpp').read_text().split('bool OpenUSB4::cfgRead(')[1]
wire=source[source.index('    uint8_t seq=0;'):source.index('    uint32_t reqBe[3];')]
probe=seq.split('int main()')[0].replace('bool recoverSequences();','bool recoverSequences();unsigned choose(uint8_t port,uint16_t offset){uint64_t route=2;uint8_t space=kUSB4SpacePort,dwordCount=1;auto inTime69=[](){return true;};'+wire+'assert(skip==1 && requested==1 && dwordCount==2);return addrWord;}')+seq[seq.index('int main()'):seq.index('req();assert(seq==0)')]+r'''
for(unsigned i=0;i<100;i++){
    auto address=m.choose(2+i%2,4);assert((address&8191)==3 && ((address>>13)&63)==2);
    unsigned sn=(address>>27)&3;m.trackRequest(2,address,kUSB4PkgRead,5);
    uint32_t packet[]={0,__builtin_bswap32(2),__builtin_bswap32(m.fRetired[0][sn].address),0,0};
    assert(!m.acceptReply(kUSB4PkgRead,packet,4,sn));
    packet[2]=__builtin_bswap32(address);assert(m.acceptReply(kUSB4PkgRead,packet,5,sn));
}
puts("100 new requests accepted, 100 old replies rejected");}
'''
results=[]
for n,c in [('dp',dp),('cb',cb),('seq',seq),('permanent',permanent),('probe',probe),('undo',undo)]:
 with tempfile.TemporaryDirectory(dir='.') as d:
  f=P(d)/n;sp.run(['clang++','-std=c++17','-include','cstdio','-I..','-x','c++','-','-o',str(f)],input=c,text=True,check=True);v=sp.check_output([str(f)],text=True);results.append(v);print(v,end='')
