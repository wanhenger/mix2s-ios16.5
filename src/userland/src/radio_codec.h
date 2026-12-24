/* QMI envelopes and 3GPP SMS PDUs. Bounds checked; no OS dependencies.
 * QMI fields follow libqmi; SMS TPDU follows 3GPP TS 23.040/23.038.
 * Outbound: UCS-2, one segment (70 BMP characters). Inbound: GSM7/UCS-2,
 * including UDH offsets and concatenation metadata. Preserve raw PDUs too. */
#ifndef HAKIOS_RADIO_CODEC_H
#define HAKIOS_RADIO_CODEC_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>
static inline uint16_t rc_u16(const uint8_t *p){return p[0]|(uint16_t)p[1]<<8;}
static inline uint32_t rc_u32(const uint8_t *p){return rc_u16(p)|(uint32_t)rc_u16(p+2)<<16;}
static inline void rc_put16(uint8_t *p,unsigned v){p[0]=(uint8_t)v;p[1]=(uint8_t)(v>>8);}
static inline bool rc_frame(const uint8_t *p,size_t n){
    uint8_t seen[256]={0};
    if(!p || n<7 || n>2048 || (p[0]!=0 && p[0]!=2 && p[0]!=4) || rc_u16(p+5)!=n-7)return false;
    for(size_t i=7;i<n;){if(n-i<3)return false;unsigned t=p[i],l=rc_u16(p+i+1);i+=3;
        if(seen[t] || l>n-i)return false;seen[t]=1;i+=l;}return true;
}
static inline const uint8_t *rc_tlv(const uint8_t *p,size_t n,unsigned type,size_t *length){
    *length=0;if(!rc_frame(p,n))return NULL;
    for(size_t i=7;i<n;){unsigned t=p[i],l=rc_u16(p+i+1);i+=3;if(t==type){*length=l;return p+i;}i+=l;}return NULL;
}
static inline size_t rc_field(uint8_t *p,size_t cap,unsigned type,const void *v,size_t n){
    if(n>65535 || cap<3 || n>cap-3)return 0;p[0]=(uint8_t)type;rc_put16(p+1,(unsigned)n);if(n)memcpy(p+3,v,n);return n+3;
}
static inline bool rc_number(const char *s){
    if(!s)return false;if(*s=='+')s++;size_t n=0;
    for(;*s;s++,n++)if(*s<'0' || *s>'9' || n>=20)return false;return n>0;
}
/* Strict UTF-8 -> UCS-2: reject overlong encodings, surrogates and emoji. */
static inline size_t rc_submit(const char *number,const char *text,uint8_t *out,size_t cap){
    if(!rc_number(number) || !text || !*text || cap<176)return 0;
    uint8_t body[140];size_t used=0;
    const uint8_t *s=(const uint8_t *)text;
    while(*s){unsigned c=*s++;
        if(c>=0xc2 && c<=0xdf){if((*s&0xc0)!=0x80)return 0;c=((c&31)<<6)|(*s++&63);}
        else if(c>=0xe0 && c<=0xef){unsigned lead=c;
            if(!s[0] || !s[1] || (s[0]&0xc0)!=0x80 || (s[1]&0xc0)!=0x80 || (lead==0xe0 && s[0]<0xa0) || (lead==0xed && s[0]>=0xa0))return 0;
            c=((c&15)<<12)|((s[0]&63)<<6)|(s[1]&63);s+=2;}
        else if(c>=128)return 0;
        if(used+2>sizeof(body))return 0;body[used++]=(uint8_t)(c>>8);body[used++]=(uint8_t)c;
    }
    size_t digits=strlen(number)-(number[0]=='+'),i=0;
    out[i++]=0; /* SIM/default SMSC */
    out[i++]=1; /* SMS-SUBMIT, no validity period, no automatic retry */
    out[i++]=0;out[i++]=(uint8_t)digits;out[i++]=number[0]=='+'?0x91:0x81;
    const char *d=number+(number[0]=='+');
    for(size_t j=0;j<digits;j+=2)out[i++]=(uint8_t)((d[j]-'0')|((j+1<digits?d[j+1]-'0':15)<<4));
    out[i++]=0;out[i++]=8;out[i++]=(uint8_t)used;memcpy(out+i,body,used);return i+used;
}
struct rc_sms {char number[40],text[640];unsigned reference,parts,part,alphabet;uint8_t timestamp[7];};
static const uint16_t rc_gsm[128]={
    0x40,0xa3,0x24,0xa5,0xe8,0xe9,0xf9,0xec,0xf2,0xc7,10,0xd8,0xf8,13,0xc5,0xe5,
    0x394,0x5f,0x3a6,0x393,0x39b,0x3a9,0x3a0,0x3a8,0x3a3,0x398,0x39e,0,0xc6,0xe6,0xdf,0xc9,
    32,33,34,35,0xa4,37,38,39,40,41,42,43,44,45,46,47,
    48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,
    0xa1,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,
    80,81,82,83,84,85,86,87,88,89,90,0xc4,0xd6,0xd1,0xdc,0xa7,
    0xbf,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,
    112,113,114,115,116,117,118,119,120,121,122,0xe4,0xf6,0xf1,0xfc,0xe0};
static inline unsigned rc_extension(unsigned c){switch(c){case 10:return 12;case 20:return '^';case 40:return '{';case 41:return '}';case 47:return '\\';case 60:return '[';case 61:return '~';case 62:return ']';case 64:return '|';case 101:return 0x20ac;default:return 0xfffd;}}
static inline bool rc_utf8(char *out,size_t cap,size_t *used,unsigned c){
    size_t n=c<128?1:c<2048?2:3;if(*used+n>=cap || c>65535 || (c>=0xd800 && c<=0xdfff))return false;
    if(n==1)out[(*used)++]=(char)c;else if(n==2){out[(*used)++]=(char)(0xc0|(c>>6));out[(*used)++]=(char)(0x80|(c&63));}
    else{out[(*used)++]=(char)(0xe0|(c>>12));out[(*used)++]=(char)(0x80|((c>>6)&63));out[(*used)++]=(char)(0x80|(c&63));}out[*used]=0;return true;
}
static inline unsigned rc_septet(const uint8_t *p,size_t bytes,unsigned index){
    size_t bit=(size_t)index*7,at=bit/8;unsigned shift=(unsigned)(bit%8),v=at<bytes?p[at]:0;
    if(at+1<bytes)v|=(unsigned)p[at+1]<<8;return (v>>shift)&127;
}
/* WMS transfer-route indications contain a bare TPDU. Raw Read and standard
 * AT PDUs include the leading SMSC address. The source selects framing;
 * never inspect the first byte heuristically for a newly received message. */
static inline bool rc_deliver_framed(const uint8_t *p,size_t n,struct rc_sms *m,bool transfer_route){
    if(!p || !m || n<2)return false;memset(m,0,sizeof(*m));m->parts=m->part=1;
    size_t at=transfer_route?0:(size_t)p[0]+1;if(at>=n)return false;unsigned first=p[at++];if((first&3)!=0 || n-at<2)return false;
    unsigned digits=p[at++],toa=p[at++];size_t address_bytes=(digits+1)/2;
    if(digits>32 || address_bytes>n-at)return false;
    size_t used=0;
    if((toa&0x70)==0x50){ /* alphanumeric originator: length is useful semi-octets */
        unsigned septets=digits*4/7;
        for(unsigned j=0;j<septets;j++)if(!rc_utf8(m->number,sizeof(m->number),&used,rc_gsm[rc_septet(p+at,address_bytes,j)]))return false;
    }else{
        if((toa&0x70)==0x10)m->number[used++]='+';
        for(unsigned j=0;j<digits;j++){unsigned d=(p[at+j/2]>>(4*(j%2)))&15;if(d>9)return false;m->number[used++]=(char)('0'+d);}m->number[used]=0;
    }
    at+=address_bytes;if(n-at<10)return false;at++;unsigned dcs=p[at++];memcpy(m->timestamp,p+at,7);at+=7;unsigned udl=p[at++];
    unsigned alphabet;
    if((dcs&0xc0)==0){if(dcs&0x20)return false;alphabet=(dcs>>2)&3;}
    else if((dcs&0xf0)==0xf0)alphabet=(dcs&4)?1:0;
    else if((dcs&0xf0)==0xe0)alphabet=2;
    else if((dcs&0xe0)==0xc0)alphabet=0;else return false;
    if(alphabet!=0 && alphabet!=2)return false;m->alphabet=alphabet;
    size_t bytes=alphabet==0?((size_t)udl*7+7)/8:udl;if(bytes>140 || bytes!=n-at)return false;
    const uint8_t *ud=p+at;size_t header=0;
    if(first&0x40){if(!bytes)return false;header=(size_t)ud[0]+1;if(header>bytes)return false;
        for(size_t i=1;i<header;){if(header-i<2)return false;unsigned id=ud[i++],len=ud[i++];if(len>header-i)return false;
            if(id==0 && len==3){m->reference=ud[i];m->parts=ud[i+1];m->part=ud[i+2];}
            if(id==8 && len==4){m->reference=(unsigned)ud[i]<<8|ud[i+1];m->parts=ud[i+2];m->part=ud[i+3];}i+=len;}
        if(!m->parts || !m->part || m->part>m->parts)return false;
    }
    used=0;
    if(alphabet==2){if((bytes-header)%2)return false;for(size_t i=header;i<bytes;i+=2)if(!rc_utf8(m->text,sizeof(m->text),&used,(unsigned)ud[i]<<8|ud[i+1]))return false;}
    else{unsigned skip=(unsigned)((header*8+6)/7);if(skip>udl)return false;bool escape=false;
        for(unsigned i=skip;i<udl;i++){unsigned c=rc_septet(ud,bytes,i);if(c==27 && !escape){escape=true;continue;}
            unsigned point=escape?rc_extension(c):rc_gsm[c];escape=false;if(!rc_utf8(m->text,sizeof(m->text),&used,point))return false;}if(escape)return false;}
    return true;
}
static inline bool rc_deliver(const uint8_t *p,size_t n,struct rc_sms *m){return rc_deliver_framed(p,n,m,false);}
/* Only for journal entries written by t02, which omitted source framing.
 * Accept a unique valid interpretation; leave conflicting parses untouched. */
static inline bool rc_deliver_legacy(const uint8_t *p,size_t n,struct rc_sms *m,bool *transfer_route){
    struct rc_sms full,bare;
    bool full_ok=rc_deliver_framed(p,n,&full,false),bare_ok=rc_deliver_framed(p,n,&bare,true);
    if(!full_ok && !bare_ok)return false;
    if(full_ok && bare_ok && memcmp(&full,&bare,sizeof(full)))return false;
    *transfer_route=!full_ok;*m=full_ok?full:bare;return true;
}
#endif
