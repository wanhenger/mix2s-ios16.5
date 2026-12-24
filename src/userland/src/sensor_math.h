/* SPDX-License-Identifier: MIT -- sensor vectors to a right-handed NWU frame. */
#ifndef HAKIOS_SENSOR_MATH_H
#define HAKIOS_SENSOR_MATH_H
#include <stdbool.h>
#include <math.h>
#include <string.h>
#include "../../drivers/audio/hakios.slpi-samples.h"
typedef struct {double x,y,z;} hs_vec;
typedef struct {double v[9];} hs_matrix;
typedef struct {double x,y,z,w;} hs_quaternion;
static inline hs_vec hs_values(const struct slpi_vector_v1 *s){float f[3];memcpy(f,s->axis,12);return(hs_vec){f[0],f[1],f[2]};}
static inline double hs_dot(hs_vec a,hs_vec b){return a.x*b.x+a.y*b.y+a.z*b.z;}
static inline hs_vec hs_scale(hs_vec a,double k){return(hs_vec){a.x*k,a.y*k,a.z*k};}
static inline hs_vec hs_sub(hs_vec a,hs_vec b){return(hs_vec){a.x-b.x,a.y-b.y,a.z-b.z};}
static inline hs_vec hs_cross(hs_vec a,hs_vec b){return(hs_vec){a.y*b.z-a.z*b.y,a.z*b.x-a.x*b.z,a.x*b.y-a.y*b.x};}
static inline bool hs_unit(hs_vec *a){double n=sqrt(hs_dot(*a,*a));if(!isfinite(n)||n<1e-6)return false;*a=hs_scale(*a,1/n);return true;}
static inline bool hs_orientation(hs_vec acceleration,hs_vec magnetic,hs_matrix *matrix){
 hs_vec up=acceleration;if(!hs_unit(&up))return false;
 hs_vec north=hs_sub(magnetic,hs_scale(up,hs_dot(magnetic,up)));if(!hs_unit(&north))return false;
 hs_vec west=hs_cross(up,north);if(!hs_unit(&west))return false;
 *matrix=(hs_matrix){{north.x,north.y,north.z,west.x,west.y,west.z,up.x,up.y,up.z}};
 return true;
}
static inline bool hs_heading(hs_matrix matrix,double *heading){
 hs_vec north={matrix.v[0],matrix.v[1],matrix.v[2]},up={matrix.v[6],matrix.v[7],matrix.v[8]};
 hs_vec forward=hs_sub((hs_vec){0,1,0},hs_scale(up,up.y));
 if(hs_dot(forward,forward)<.01||!hs_unit(&forward))return false;
 hs_vec right=hs_cross(forward,up);
 double degrees=atan2(-hs_dot(north,right),hs_dot(north,forward))*180/M_PI;
 *heading=fmod(degrees+360,360);return isfinite(*heading);
}
static inline bool hs_basis(hs_vec acceleration,hs_vec magnetic,hs_matrix *matrix,double *heading){return hs_orientation(acceleration,magnetic,matrix)&&hs_heading(*matrix,heading);}
static inline hs_matrix hs_multiply(hs_matrix a,hs_matrix b){hs_matrix m={{0}};for(unsigned r=0;r<3;r++)for(unsigned c=0;c<3;c++)for(unsigned k=0;k<3;k++)m.v[3*r+c]+=a.v[3*r+k]*b.v[3*k+c];return m;}
static inline hs_matrix hs_inverse(hs_matrix m){return(hs_matrix){{m.v[0],m.v[3],m.v[6],m.v[1],m.v[4],m.v[7],m.v[2],m.v[5],m.v[8]}};}
static inline hs_matrix hs_yaw(double angle){double c=cos(angle),s=sin(angle);return(hs_matrix){{c,-s,0,s,c,0,0,0,1}};}
static inline hs_quaternion hs_rotation(hs_matrix m){
 hs_quaternion q;double t=m.v[0]+m.v[4]+m.v[8],s;
 if(t>0){s=sqrt(t+1)*2;q=(hs_quaternion){(m.v[7]-m.v[5])/s,(m.v[2]-m.v[6])/s,(m.v[3]-m.v[1])/s,s/4};}
 else if(m.v[0]>m.v[4]&&m.v[0]>m.v[8]){s=sqrt(1+m.v[0]-m.v[4]-m.v[8])*2;q=(hs_quaternion){s/4,(m.v[1]+m.v[3])/s,(m.v[2]+m.v[6])/s,(m.v[7]-m.v[5])/s};}
 else if(m.v[4]>m.v[8]){s=sqrt(1+m.v[4]-m.v[0]-m.v[8])*2;q=(hs_quaternion){(m.v[1]+m.v[3])/s,s/4,(m.v[5]+m.v[7])/s,(m.v[2]-m.v[6])/s};}
 else{s=sqrt(1+m.v[8]-m.v[0]-m.v[4])*2;q=(hs_quaternion){(m.v[2]+m.v[6])/s,(m.v[5]+m.v[7])/s,s/4,(m.v[3]-m.v[1])/s};}
 return q;
}
static inline hs_quaternion hs_q_unit(hs_quaternion q){double n=sqrt(q.x*q.x+q.y*q.y+q.z*q.z+q.w*q.w);if(!isfinite(n)||n<1e-9)return(hs_quaternion){0,0,0,1};return(hs_quaternion){q.x/n,q.y/n,q.z/n,q.w/n};}
static inline hs_matrix hs_q_matrix(hs_quaternion q){q=hs_q_unit(q);double x=q.x,y=q.y,z=q.z,w=q.w;return(hs_matrix){{1-2*(y*y+z*z),2*(x*y-z*w),2*(x*z+y*w),2*(x*y+z*w),1-2*(x*x+z*z),2*(y*z-x*w),2*(x*z-y*w),2*(y*z+x*w),1-2*(x*x+y*y)}};}
static inline hs_quaternion hs_q_blend(hs_quaternion a,hs_quaternion b,double t){if(a.x*b.x+a.y*b.y+a.z*b.z+a.w*b.w<0)b=(hs_quaternion){-b.x,-b.y,-b.z,-b.w};return hs_q_unit((hs_quaternion){a.x+(b.x-a.x)*t,a.y+(b.y-a.y)*t,a.z+(b.z-a.z)*t,a.w+(b.w-a.w)*t});}
static inline hs_quaternion hs_q_step(hs_quaternion q,hs_vec rate,double dt){return hs_q_unit((hs_quaternion){q.x+.5*dt*(q.w*rate.x+q.y*rate.z-q.z*rate.y),q.y+.5*dt*(q.w*rate.y-q.x*rate.z+q.z*rate.x),q.z+.5*dt*(q.w*rate.z+q.x*rate.y-q.y*rate.x),q.w-.5*dt*(q.x*rate.x+q.y*rate.y+q.z*rate.z)});}

/* Bias estimation requires a quiet interval. Orientation follows gyro motion
 * with slow absolute correction, and holds when calibrated gyro/accel are quiet.
 * Raw kernel samples and persisted factory calibration are never modified. */
struct hs_filter {
 bool initialized,calibrated,holding,heading_valid;
 double quiet_seconds,hold_seconds,heading;
 unsigned quiet_count,moving_count;
 hs_vec accel,magnetic,previous_accel,bias,corrected,quiet_mean,quiet_m2,quiet_up,quiet_north;
 hs_quaternion quaternion;
 hs_matrix matrix;
};
static inline hs_vec hs_mix(hs_vec a,hs_vec b,double t){return(hs_vec){a.x+(b.x-a.x)*t,a.y+(b.y-a.y)*t,a.z+(b.z-a.z)*t};}
static inline double hs_angle(hs_vec a,hs_vec b){if(!hs_unit(&a)||!hs_unit(&b))return M_PI;return acos(fmin(1,fmax(-1,hs_dot(a,b))));}
static inline bool hs_filter_update(struct hs_filter *f,hs_vec gyro,hs_vec acceleration,hs_vec magnetic,double dt){
 hs_matrix absolute;
 if(!hs_orientation(acceleration,magnetic,&absolute)||!isfinite(hs_dot(gyro,gyro)))return false;
 if(!f->initialized||!isfinite(dt)||dt<=0||dt>.25){
  f->initialized=true;f->accel=acceleration;f->magnetic=magnetic;f->previous_accel=acceleration;
  f->matrix=absolute;f->quaternion=hs_rotation(absolute);f->quiet_seconds=f->hold_seconds=0;f->quiet_count=0;f->holding=false;
  f->corrected=hs_sub(gyro,f->bias);f->heading_valid=hs_heading(absolute,&f->heading);return true;
 }
 hs_vec corrected=hs_sub(gyro,f->bias);double speed=sqrt(hs_dot(corrected,corrected)),an=sqrt(hs_dot(acceleration,acceleration));
 bool candidate=speed<(f->calibrated?.006:.08)&&an>8.5&&an<11.2&&sqrt(hs_dot(hs_sub(acceleration,f->previous_accel),hs_sub(acceleration,f->previous_accel)))<.15;
 f->previous_accel=acceleration;double tau=candidate?.4:.08;
 f->accel=hs_mix(f->accel,acceleration,1-exp(-dt/tau));f->magnetic=hs_mix(f->magnetic,magnetic,1-exp(-dt/tau));
 if(!hs_orientation(f->accel,f->magnetic,&absolute))return false;
 hs_vec up={absolute.v[6],absolute.v[7],absolute.v[8]},north={absolute.v[0],absolute.v[1],absolute.v[2]};
 if(!f->calibrated&&f->quiet_count&&(hs_angle(up,f->quiet_up)>.012||hs_angle(north,f->quiet_north)>.035))candidate=false;
 if(candidate){
  if(!f->quiet_count){f->quiet_mean=(hs_vec){0};f->quiet_m2=(hs_vec){0};f->quiet_up=up;f->quiet_north=north;}
  if(f->quiet_count<10000){unsigned n=++f->quiet_count;hs_vec delta=hs_sub(gyro,f->quiet_mean);f->quiet_mean=hs_mix(f->quiet_mean,gyro,1.0/n);hs_vec next=hs_sub(gyro,f->quiet_mean);f->quiet_m2.x+=delta.x*next.x;f->quiet_m2.y+=delta.y*next.y;f->quiet_m2.z+=delta.z*next.z;}
  f->quiet_seconds+=dt;
  if(!f->calibrated&&f->quiet_seconds>=3&&f->quiet_count>20){double variance=(f->quiet_m2.x+f->quiet_m2.y+f->quiet_m2.z)/(f->quiet_count-1);
   if(variance<.000012){f->bias=f->quiet_mean;f->calibrated=true;f->quaternion=hs_rotation(absolute);f->hold_seconds=.6;f->holding=true;}
  }else if(f->calibrated&&f->quiet_seconds>3)f->bias=hs_mix(f->bias,gyro,1-exp(-dt/60));
 }else{f->quiet_seconds=0;f->quiet_count=0;}
 corrected=hs_sub(gyro,f->bias);speed=sqrt(hs_dot(corrected,corrected));
 hs_vec held_up={f->matrix.v[6],f->matrix.v[7],f->matrix.v[8]};
 bool still=f->calibrated&&speed<.004&&hs_angle(up,held_up)<.015;
 if(still){f->hold_seconds+=dt;f->moving_count=0;if(f->hold_seconds>.6)f->holding=true;}
 else{f->hold_seconds=0;if(speed>.006||hs_angle(up,held_up)>.015){if(++f->moving_count>=2)f->holding=false;}}
 if(!f->holding){f->quaternion=hs_q_step(f->quaternion,corrected,dt);f->quaternion=hs_q_blend(f->quaternion,hs_rotation(absolute),1-exp(-dt/5));}
 f->matrix=hs_q_matrix(f->quaternion);double heading;
 if(hs_heading(f->matrix,&heading)){f->heading=heading;f->heading_valid=true;}
 if(f->calibrated){if(fabs(corrected.x)<.0015)corrected.x=0;if(fabs(corrected.y)<.0015)corrected.y=0;if(fabs(corrected.z)<.0015)corrected.z=0;}
 f->corrected=corrected;return true;
}
#endif
