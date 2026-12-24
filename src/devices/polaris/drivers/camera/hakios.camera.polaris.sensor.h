#pragma once
/* CSIPHY v1.0 register data: MiCode dipper-p-oss 760a09a. */
struct phy_setting { uint16_t reg; uint8_t value,kind; };
static const struct phy_setting phy_settings[5][14]={
{
{0x0004,0x0C,0},
{0x002C,0x01,0},
{0x0034,0x0F,0},
{0x001C,0x0A,0},
{0x0014,0x60,0},
{0x0028,0x00,1},
{0x003C,0xB8,0},
{0x0000,0x91,0},
{0x0008,0x00,2},
{0x000c,0x00,1},
{0x0010,0x52,0},
{0x0038,0xFE,0},
{0x0060,0x00,0},
{0x0064,0x7F,0},
},
{
{0x0704,0x0C,0},
{0x072C,0x01,0},
{0x0734,0x0F,0},
{0x071C,0x0A,0},
{0x0714,0x60,0},
{0x0728,0x04,0},
{0x073C,0xB8,0},
{0x0700,0x80,0},
{0x0708,0x14,2},
{0x070C,0xA5,0},
{0x0710,0x52,0},
{0x0738,0x1F,0},
{0x0760,0x00,0},
{0x0764,0x7F,0},
},
{
{0x0204,0x0C,0},
{0x022C,0x01,0},
{0x0234,0x0F,0},
{0x021C,0x0A,0},
{0x0214,0x60,0},
{0x0228,0x00,1},
{0x023C,0xB8,0},
{0x0200,0x91,0},
{0x0208,0x00,2},
{0x020C,0x00,1},
{0x0210,0x52,0},
{0x0238,0xFE,0},
{0x0260,0x00,0},
{0x0264,0x7F,0},
},
{
{0x0404,0x0C,0},
{0x042C,0x01,0},
{0x0434,0x0F,0},
{0x041C,0x0A,0},
{0x0414,0x60,0},
{0x0428,0x00,1},
{0x043C,0xB8,0},
{0x0400,0x91,0},
{0x0408,0x00,2},
{0x040C,0x00,1},
{0x0410,0x52,0},
{0x0438,0xFE,0},
{0x0460,0x00,0},
{0x0464,0x7F,0},
},
{
{0x0604,0x0C,0},
{0x062C,0x01,0},
{0x0634,0x0F,0},
{0x061C,0x0A,0},
{0x0614,0x60,0},
{0x0628,0x00,1},
{0x063C,0xB8,0},
{0x0600,0x91,0},
{0x0608,0x00,2},
{0x060C,0x00,1},
{0x0610,0x52,0},
{0x0638,0xFE,0},
{0x0660,0x00,0},
{0x0664,0x7F,0},
},
};

static vm_offset_t sensor_phy;
static bool sensor_phy_running;
static bool sensor_phy_up(const struct sensor_plan *plan) {
    sensor_phy=map_block("sensor CSIPHY",0xac65000UL+path_phy_index*0x1000,0x1000);
    if(!sensor_phy || (plan->lanes!=2 && plan->lanes!=4)) return false;
    wr(sensor_phy+0x814,0);spin_us(5000);
    wr(sensor_phy+0x818,0);wr(sensor_phy+0x81c,0);
    wr(sensor_phy+0x800,1);spin_us(1000);wr(sensor_phy+0x800,0);
    sensor_phy_running=true;
    unsigned enable=0x80,mask=2;
    for(unsigned i=0;i<plan->lanes;i++) { enable|=1u<<(i*2);mask|=1u<<(i?i+1:0); }
    wr(sensor_phy+0x814,enable);wr(sensor_phy+0x818,1);wr(sensor_phy+0x81c,2);
    wr(sensor_phy+0x800,1);spin_us(1000);wr(sensor_phy+0x800,0);
    for(unsigned lane=0;lane<5;lane++) if(mask&(1u<<lane))
        for(unsigned i=0;i<14;i++) {
            const struct phy_setting *p=&phy_settings[lane][i];
            if(p->kind==1) continue;
            if(!blk_put(sensor_phy,"CSIPHY",p->reg,p->kind==2?plan->settle:p->value,true)) return false;
        }
    const unsigned masks[]={0xff,0xff,0xfb,0xff,0x7f,0xff,0xff,0xef,0xff,0xff,0xff};
    for(unsigned i=0;i<11;i++) {wr(sensor_phy+0x82c+4*i,masks[i]);wr(sensor_phy+0x858+4*i,0xff);}
    wr(sensor_phy+0x828,1);wr(sensor_phy+0x828,0);
    say("camera-polaris: CSIPHY%u lanes=%u enable=%#x settle=%u ready\n",path_phy_index,plan->lanes,enable,plan->settle);
    return true;
}
static void sensor_phy_down(void) {
    if(!sensor_phy_running) return;
    wr(sensor_phy+0x814,0);spin_us(5000);
    wr(sensor_phy+0x818,0);wr(sensor_phy+0x81c,0);wr(sensor_phy+0x800,1);spin_us(1000);wr(sensor_phy+0x800,0);
    sensor_phy_running=false;
}
static void sensor_phy_status(void) {
    for(unsigned i=0;i<11;i++) say("camera-polaris: CSIPHY%u irq%u=%#x\n",path_phy_index,i,rd(sensor_phy+0x8b0+i*4));
}
static void test_sensor_frames(void) {
    const struct module *modules[]={&front,&rear};
    requested=2;
    for(unsigned sensor=0;sensor<2 && !stopping;sensor++) {
        const struct module *m=modules[sensor];
        struct sensor_plan plan={0};
        const uint8_t *data=sensor?imx363_table:ov5675_table;
        unsigned size=sensor?sizeof(imx363_table):sizeof(ov5675_table);
        if(!decode_plan(m,data,size,sensor?rear_capture_mode:0,&plan)) return;
        unsigned stride=RAW10_STRIDE(plan.width),frame_size=stride*plan.height;
        path_sensor_mode=true;path_phy_index=sensor?0:2;
        say("camera-polaris: %s real frame test pending\n",m->name);wait_ms(2000);
        bool ready=frames_alloc(plan.width,plan.height,stride,1) && sensor_up(&session,m) && identify(m) &&
            program_standby(m,&plan) && path_clocks_up();
        say("camera-polaris: %s sensor and path clocks ready=%d\n",m->name,ready);
        if(ready) {
            csid=map_block("CSID lite170",CSID_PHYS,0x1000);
            ife=map_block("IFE lite170",IFE_PHYS,0x4000);
            smmu=map_block("apps SMMU",SMMU_PHYS,0x1000);
            ready=csid && ife && smmu && smmu_up() && csid_reset() &&
                csid_config(path_phy_index,plan.lanes,plan.lanes==2?0x10:0x3210,0,plan.width,plan.height,false) &&
                ife_config(FRAME_ADDRESSES+CAM_HEADER_BYTES,frame_size,frame_size) && sensor_phy_up(&plan);
        }
        uint8_t stream=1;
        ready=ready && cci_transfer(m,0x100,&stream,1,false);
        say("camera-polaris: %s streaming requested=%d\n",m->name,ready);
        unsigned done=0;
        if(ready) for(unsigned ms=0;ms<3000 && !stopping;ms+=2) {
            wait_ms(2);
            if(rd(ife+BUS_IRQ_STATUS1)&1) {
                done++;
                wr(ife+BUS_IRQ_CLEAR1,1);wr(ife+BUS_IRQ_GLOBAL_CLEAR,1);
                if(done==3) break;
                wr(ife+WM0_IMAGE_ADDR,FRAME_ADDRESSES+CAM_HEADER_BYTES);
            }
        }
        stream=0;(void)cci_transfer(m,0x100,&stream,1,false);spin_us(10000);
        if(ready) {show_paths(m->name);sensor_phy_status();}
        sensor_phy_down();
        path_down();bool restored=sensor_down(&session);
        if(frames) {
            for(vm_offset_t p=frames;p<frames+frames_bytes;p+=64) __asm__ volatile("dc civac, %0"::"r"(p));
            __asm__ volatile("dsb sy");
            struct cam_header *h=(struct cam_header *)frames;
            h->frames=done?1:0;h->bayer=sensor?0:3;strlcpy(h->sensor,m->name,sizeof(h->sensor));
            const uint8_t *p=(const uint8_t *)(frames+CAM_HEADER_BYTES);
            unsigned changed=0;for(unsigned i=0;i<frame_size;i++)changed+=p[i]!=0;
            say("camera-polaris: %s REAL RAW10 frames=%u nonzero=%u restored=%d first=%02x/%02x/%02x/%02x\n",m->name,done,changed,restored,p[0],p[1],p[2],p[3]);
            for(vm_offset_t p=frames;p<frames+CAM_HEADER_BYTES;p+=64) __asm__ volatile("dc cvac, %0"::"r"(p));
            __asm__ volatile("dsb sy");
        }
        if(!restored) break;
    }
}

