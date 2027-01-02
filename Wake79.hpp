#pragma once
namespace xy79 {
enum Phase : unsigned { idle, starting, topology, publishing, verified, isolated };
struct Wake {
    unsigned phase=idle;
    unsigned pending=0;
    Phase state() const {return Phase(__atomic_load_n(&phase,__ATOMIC_ACQUIRE));}
    void begin(){__atomic_store_n(&phase,starting,__ATOMIC_RELEASE);__atomic_store_n(&pending,1u,__ATOMIC_RELEASE);}
    bool advance(Phase from,Phase to){unsigned old=from;return __atomic_compare_exchange_n(&phase,&old,unsigned(to),false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);}
    bool finish(){return __atomic_exchange_n(&pending,0u,__ATOMIC_ACQ_REL)!=0;}
    bool active() const {return __atomic_load_n(&pending,__ATOMIC_ACQUIRE)!=0;}
};
inline bool samePath(unsigned long long before,unsigned long long now,bool live,unsigned link){
    return before && before==now && live && link!=0xffff && (link&0x2000);
}
inline bool grant(bool slpr,bool fresh,bool d3,unsigned ms,bool event){return slpr && fresh && d3 && ms<=850 && !event;}
}
