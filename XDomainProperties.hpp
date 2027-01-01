#pragma once

// Host-order XDP property block. Keys and text are big-endian within each word.
struct XDomainProperties {
    static constexpr unsigned limit=500;
    uint32_t data[limit];
    unsigned count=0, total=0, generation=0;
    unsigned attempts=0, delay=0;
    bool waiting=false, complete=false, applied=false, failed=false;

    void reset() {
        count=total=generation=attempts=delay=0;
        waiting=complete=applied=failed=false;
    }

    bool append(unsigned offset,unsigned size,unsigned gen,const void *page,unsigned words) {
        if (!waiting || offset!=count || size<2 || size>limit || offset>=size ||
            !words || words>45 || words>size-offset ||
            (offset && (total!=size || generation!=gen))) return false;
        total=size; generation=gen;
        memcpy(data+offset,page,words*4);
        count+=words;
        attempts=delay=0; waiting=false;
        complete=count==total;
        return true;
    }

    struct Identity {
        uint32_t vendor=0,device=0,revision=0;
        bool hasVendor=false,hasDevice=false,hasRevision=false;
        char vendorName[128]={},deviceName[128]={};
    };

    static void text(char *out,const uint32_t *src,unsigned words) {
        unsigned n=0;
        for (; n<words*4 && n<127; ++n) {
            unsigned char c=uint8_t(src[n/4]>>(24-8*(n%4)));
            if (!c) break;
            out[n]=(c<32 || c==127)?' ':char(c);
        }
        // Never end a truncated name in the middle of a UTF-8 code point.
        if (n==127) {
            unsigned start=n-1;
            while (start && (out[start]&0xc0)==0x80) --start;
            unsigned lead=uint8_t(out[start]);
            if (lead>=128 && n-start<(lead<224?2u:lead<240?3u:4u)) n=start;
        }
        out[n]=0;
    }

    bool parse(Identity &id) const {
        if (!complete || count<2 || data[0]!=0x55584401 || data[1]>count-2 || (data[1]&3)) return false;
        const unsigned end=2+data[1];
        for (unsigned i=2;i<end;i+=4) {
            const unsigned type=data[i+2]>>24, len=data[i+2]&0xffff, value=data[i+3];
            const bool vendor=data[i]==0x76656e64 && data[i+1]==0x6f726964; // vendorid
            const bool device=data[i]==0x64657669 && data[i+1]==0x63656964; // deviceid
            const bool revision=data[i]==0x64657669 && data[i+1]==0x63657276; // devicerv
            if (type==0x76) {
                if (len!=1) return false;
                if (vendor) {id.vendor=value;id.hasVendor=true;}
                if (device) {id.device=value;id.hasDevice=true;}
                if (revision) {id.revision=value;id.hasRevision=true;}
            } else if (type==0x74 && (vendor || device)) {
                if (!len || value<end || value>=count || len>count-value) return false;
                text(vendor?id.vendorName:id.deviceName,data+value,len);
            }
        }
        return id.hasVendor || id.hasDevice || id.hasRevision || id.vendorName[0] || id.deviceName[0];
    }
};
