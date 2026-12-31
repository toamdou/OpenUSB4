"""Replay decoded TBIP frames through the production login handler."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = (root / 'XDomain.cpp').read_text()
handler = src[src.index('void OpenUSB4::tbipHandlePacket'):src.index('void OpenUSB4::xdomainHandlePacket')]
defines = '\n'.join(line for line in src.splitlines() if line.startswith(
    ('#define TBIP_', '#define NET_PATH_MIN_HOPID', '#define TBNET_LOGIN_RETRIES',
     'static inline uint32_t xdGet32(')))
code = r'''
#include "Phoenix.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#define LOG(...) ((void)0)
''' + defines + r'''
struct OpenUSB4 {
    bool fPhoenix=true,fXdUp=true,fTbipAcceptLogin=true,fTbipLoginWorkArmed=true;
    bool fTbipLoginReceived=false,fTbipLoginSent=false,fTbipLoginPending=false;
    bool fTbipTearDownPending=false,fTbipTearDownRearm=false,fTbipTearDownSendLogout=false;
    unsigned fLoginCommand=12,fLoginSequence=2,fPeerGeneration=4,fPortGeneration=4;
    unsigned fXdTxCount=0,fLocalMaxHop=15,fTbipRemoteTxPath=0,fTbipLoginRetries=1;
    unsigned fColdBootKickTicks=0,fColdBootLoginKicks=0,fTbipPeerMacLen=0;
    uint64_t fXdRoute=2;
    uint8_t fXdLocalUuid[16]={1},fXdRemoteUuid[16]={2},fSwCmLocalUuid[16]={1},fTbipPeerMac[6]={};
    OpenUSB4 *fNetController=this,*fXdTimer=this;
    bool isReady(){return true;}
    void setTimeoutMS(unsigned){}
    void setProperty(const char*,...){}
    void removeProperty(const char*){}
    void xdomainOnConnect(...){assert(false);}
    void tbipSendLoginResponse(...){++fXdTxCount;}
    void tbipSendLogoutResponse(...){}
    void tbipHandlePacket(uint8_t,const uint8_t*,uint32_t);
};
''' + handler + r'''
int main(){
    for(unsigned cmd:{12u,13u,25u})for(unsigned tx=0;tx<4;tx++)for(unsigned rx=0;rx<4;rx++){
        OpenUSB4 m;m.fLoginCommand=cmd;m.fLoginSequence=tx;
        uint32_t p[25]={0x80000000u,2,20u|(1u<<27)};
        p[7]=2;p[11]=1;p[15]=TBIP_LOGIN;p[16]=1;p[17]=1;p[18]=8;
        auto send=[&](unsigned len=100,unsigned pdf=kUSB4PkgXDomainResp){
            m.tbipHandlePacket(pdf,reinterpret_cast<uint8_t*>(p),len);
        };
        send(92);assert(m.fTbipLoginReceived && !m.fTbipLoginSent);
        p[2]=22u|(rx<<27);p[15]=TBIP_LOGIN_RESPONSE;p[16]=cmd;p[17]=0;p[18]=2;p[20]=6;
        for(unsigned i:{1u,7u,11u,16u,17u}){
            p[i]^=1;send();p[i]^=1;assert(!m.fTbipLoginSent && m.fLoginCommand==cmd);
        }
        send(80);send(100,kUSB4PkgXDomainReq);
        m.fPortGeneration++;send();m.fPortGeneration--;
        m.fTbipTearDownPending=true;send();m.fTbipTearDownPending=false;
        assert(!m.fTbipLoginSent && m.fLoginCommand==cmd);
        send();assert(m.fTbipLoginSent && !m.fLoginCommand && m.fTbipPeerMacLen==6);
        m.fTbipLoginSent=false;send();assert(!m.fTbipLoginSent);
    }
    puts("PASS: TBIP commands 12/13/25, all 16 sequence pairs, invalid and replayed replies");
}
'''
with tempfile.TemporaryDirectory(dir=root / 'tests') as directory:
    exe = Path(directory) / 'login'
    subprocess.run(['clang++', '-std=c++17', '-include', 'initializer_list', '-I', str(root),
                    '-x', 'c++', '-', '-o', str(exe)], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
