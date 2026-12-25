/* QMI UIM Card Status TLV (libqmi 1.36.0). Pure, bounded parsing.
 * Do not expose IMSI/ICCID; AID is used only to identify a SIM application.
 */
#ifndef POLARIS_UIM_H
#define POLARIS_UIM_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
struct polaris_uim_choice {
    uint16_t primary_gw;
    uint8_t slot, application, state, pin, aid_length, aid[32];
    unsigned candidates, present_cards;
};
static bool polaris_uim_choose(const uint8_t *p,size_t n,struct polaris_uim_choice *out)
{
    if(!p || !out || n<9 || p[8]>8) return false;
    struct polaris_uim_choice result={0};
    result.primary_gw=(uint16_t)(p[0]|(uint16_t)p[1]<<8);
    size_t at=9;
    for(unsigned slot=0;slot<p[8];slot++) {
        if(n-at<6) return false;
        unsigned card=p[at],apps=p[at+5];
        if(card==1) result.present_cards++;
        at+=6;
        for(unsigned app=0;app<apps;app++) {
            if(n-at<7) return false;
            unsigned type=p[at],state=p[at+1],aid=p[at+6];
            if((size_t)14+aid>n-at) return false;
            unsigned pin=p[at+8+aid];
            if(card==1 && (type==1 || type==2) && (state==1 || state==7) && aid>0 && aid<=32) {
                result.candidates++;
                result.slot=(uint8_t)(slot+1); result.application=(uint8_t)app;
                result.state=(uint8_t)state; result.pin=(uint8_t)pin; result.aid_length=(uint8_t)aid;
                for(unsigned j=0;j<aid;j++) result.aid[j]=p[at+7+j];
            }
            at+=14+aid;
        }
    }
    if(at!=n) return false;
    *out=result; return true;
}
/* Do not change an existing subscription, guess among cards, or verify a PIN. */
static bool polaris_uim_can_activate(const struct polaris_uim_choice *p)
{
    return p && p->primary_gw==0xffff && p->present_cards==1 && p->candidates==1 && p->slot>=1 && p->slot<=8 &&
        p->aid_length>0 && p->aid_length<=32 && (p->state==1 || p->state==7) && p->pin!=1 && p->pin!=4 && p->pin!=5;
}
static size_t polaris_uim_activation(const struct polaris_uim_choice *p,uint8_t *out,size_t capacity)
{
    if(!polaris_uim_can_activate(p) || !out || capacity<(size_t)10+p->aid_length) return 0;
    /* Session type primary GW=0, activate=1; one-based logical slot and AID. */
    out[0]=1;out[1]=2;out[2]=0;out[3]=0;out[4]=1;
    out[5]=0x10;out[6]=(uint8_t)(2+p->aid_length);out[7]=0;
    out[8]=p->slot;out[9]=p->aid_length;
    for(unsigned i=0;i<p->aid_length;i++) out[10+i]=p->aid[i];
    return 10+p->aid_length;
}
#endif
