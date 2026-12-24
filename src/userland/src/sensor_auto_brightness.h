/* SPDX-License-Identifier: MIT -- conservative ALS-to-slider policy for Polaris.
 * Native automatic-brightness preference and display power are external inputs.
 */
#ifndef HAKIOS_SENSOR_AUTO_BRIGHTNESS_H
#define HAKIOS_SENSOR_AUTO_BRIGHTNESS_H
#include <math.h>
#include <stdbool.h>
struct hs_auto_brightness {bool initialized;double log_lux,last,offset,manual_until;};
static inline double hs_auto_curve(double lux){
 static const double x[]={0,5,20,100,500,2000,10000,1000000};
 static const double y[]={.06,.13,.23,.38,.60,.80,1,1};
 if(!isfinite(lux)||lux<0||lux>1000000)return NAN;
 for(unsigned k=1;k<sizeof(x)/sizeof(x[0]);k++)if(lux<=x[k]){
  double t=(log1p(lux)-log1p(x[k-1]))/(log1p(x[k])-log1p(x[k-1]));return y[k-1]+t*(y[k]-y[k-1]);
 }
 return 1;
}
static inline void hs_auto_manual(struct hs_auto_brightness *s,double value,double lux,double now){
 double base=hs_auto_curve(lux);if(!isfinite(base)||!isfinite(now)||value<0||value>1||!isfinite(value))return;
 s->offset=fmax(-.5,fmin(.5,value-base));s->manual_until=now+4;s->initialized=false;
}
static inline bool hs_auto_step(struct hs_auto_brightness *s,double lux,double actual,bool enabled,bool visible,double now,double *target){
 if(!enabled||!visible){s->initialized=false;return false;}
 if(!isfinite(hs_auto_curve(lux))||!isfinite(actual)||actual<0||actual>1||!isfinite(now))return false;
 if(now<s->manual_until){s->initialized=false;return false;}
 double level=log1p(lux);
 if(!s->initialized||now<s->last){s->initialized=true;s->last=now;s->log_lux=level;return false;}
 double dt=now-s->last;s->last=now;if(dt<=0)return false;if(dt>2)dt=.5;
 double tau=level>s->log_lux?1.5:4;
 s->log_lux+=(level-s->log_lux)*(1-exp(-dt/tau));
 double wanted=fmax(.06,fmin(1,hs_auto_curve(expm1(s->log_lux))+s->offset));
 double difference=wanted-actual;if(fabs(difference)<.007)return false;
 double limit=(difference>0?.12:.05)*dt;
 *target=actual+fmax(-limit,fmin(limit,difference));return true;
}
#endif
