"""Exercise production MCFG parsing and partial network ring activation."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
bridge = (root / 'BridgePrep.cpp').read_text()
network = (root / 'XDomain.cpp').read_text()
parser = bridge[bridge.index('    bool open(const OSData'):bridge.index('    uint32_t pciCfgRead32')]
start = network.index('    if (fPhoenix && !phoenix::networkReady')
verify = network[start:network.index('    setProperty("Stage7_TbipE2E"', start)]
code = r'''
#include "Phoenix.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>
struct OSData {
    uint8_t data[76]{};
    unsigned length=60;
    const void *getBytesNoCopy() const {return data;}
    unsigned getLength() const {return length;}
    void checksum(){
        memcpy(data+4,&length,4); data[9]=0;
        uint8_t sum=0;for(unsigned i=0;i<length;i++)sum+=data[i];
        data[9]=uint8_t(0-sum);
    }
};
struct Config {
    uint64_t base=0;unsigned first=0,last=0;
''' + parser + r'''
};
struct Rings {
    bool fPhoenix=true,fTbipE2eEnabled=false,fNetHeld=false,stuck=false;
    unsigned txOptOff=0,rxOptOff=1,reg[2]={},writes=0;
    unsigned readMMIO32(unsigned n){return reg[n];}
    void writeMMIO32(unsigned n,unsigned v){++writes;if(!stuck)reg[n]=v;}
    void IOSleep(unsigned){}
    void recordStage(const char*,bool){}
    void setProperty(const char*,const char*){}
    bool start(){
''' + verify + r'''
        return true;
    }
};
int main(){
    OSData t;memcpy(t.data,"MCFG",4);t.data[47]=0xe0;t.data[55]=255;t.checksum();
    Config c;assert(c.open(&t,0) && c.last==255 && c.base==0xe0000000);
    assert(!Config{}.open(nullptr,0));
    t.data[9]++;assert(!Config{}.open(&t,0));
    t.data[44]=1;t.checksum();assert(!Config{}.open(&t,0));
    t.data[44]=0;t.data[52]=1;t.checksum();assert(!Config{}.open(&t,0));
    t.data[52]=0;t.length=76;memcpy(t.data+60,t.data+44,16);t.checksum();
    assert(!Config{}.open(&t,0));
    for(unsigned enabled=0;enabled<4;enabled++)for(bool stuck:{false,true}){
        Rings r;r.stuck=stuck;
        for(unsigned i=0;i<2;i++)if(enabled&(1<<i))r.reg[i]=NHI_RING_FLAG_ENABLE;
        assert(r.start()==(enabled==3));
        assert(r.writes==(enabled==3?0:2));
        assert(r.fNetHeld==(stuck && (enabled==1 || enabled==2)));
    }
    Rings lost;lost.stuck=true;lost.reg[1]=~0u;assert(!lost.start() && lost.fNetHeld);
    puts("PASS: MCFG validation, partial network enable, stopped and quarantined DMA");
}
'''
with tempfile.TemporaryDirectory(dir=root / 'tests') as directory:
    exe = Path(directory) / 'hardware'
    subprocess.run(['clang++', '-std=c++17', '-include', 'initializer_list', '-I', str(root),
                    '-x', 'c++', '-', '-o', str(exe)], input=code, text=True, check=True)
    subprocess.run([exe], check=True)
