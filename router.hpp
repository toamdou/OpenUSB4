#pragma once
namespace xy51 {
template<class Read,class Write,class Wait,class Clock>
int suspendRouter(Read read,Write write,Wait wait,Clock elapsed){
    unsigned before=0,state=0;
    if(!read(5,before)||!read(6,state)||before==~0u||state==~0u||!(state&(1u<<24)))return -1;
    if((before&1) || (state&1)){
        // A previous SLP is not a new acknowledgement. Never clear an unowned request.
        return -2;
    }
    const auto start=elapsed();
    if(start>100)return -5;
    if(!write(before|1u)){
        // Never issue a second SLP. Require exact CS5 readback and fresh SLPR.
        unsigned echo=0;
        if(!read(5,echo) || echo!=(before|1u))return -3;
    }
    for(int i=0;i<500 && elapsed()-start<500;i++){
        if(!read(6,state)||state==~0u){if(i<2){wait();continue;}break;}
        if(elapsed()-start>500)break;
        if(state&1)return i+1;
        wait();
    }
    unsigned current=0;
    if(elapsed()-start<550 && read(5,current) && current==(before|1u) && elapsed()-start<570)write(before);
    return -4;
}
}
