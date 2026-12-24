/* SPDX-License-Identifier: MIT -- stable device orientation from acceleration.
 * Values follow UIDeviceOrientation; the native system applies rotation lock.
 */
#ifndef HAKIOS_SENSOR_ORIENTATION_H
#define HAKIOS_SENSOR_ORIENTATION_H
#include "sensor_math.h"
struct hs_orientation_state {unsigned current,candidate; double since;};
static inline unsigned hs_device_orientation(struct hs_orientation_state *s,hs_vec a,double now){
 double n=sqrt(hs_dot(a,a));if(!isfinite(now)||!isfinite(n)||n<8||n>12){s->candidate=0;return s->current;}
 hs_vec g=hs_scale(a,-1/n);unsigned next=0;
 if(fabs(g.z)>.88)next=g.z<0?5:6;
 else if(fabs(g.y)>.72&&fabs(g.y)>fabs(g.x)+.12)next=g.y<0?1:2;
 else if(fabs(g.x)>.72&&fabs(g.x)>fabs(g.y)+.12)next=g.x>0?3:4;
 if(!next){s->candidate=0;return s->current;}
 if(s->candidate!=next||now<s->since){s->candidate=next;s->since=now;}
 if(now-s->since>=.3)s->current=next;
 return s->current;
}
#endif
