#ifndef POLARIS_IPA_PATH_H
#define POLARIS_IPA_PATH_H
#include "polaris_ipa.h"
struct polaris_ipa_path {
    uintptr_t dma,smmu,cb,ipa,gsi,gsi_inter;
    uint64_t physical;
    uint32_t attempted,smmu_owned,smmu_ready,gsi_enabled,channel_allocated,event_allocated,channel_started;
    uint32_t commands,events,next,event_next,roundtrip_ok,cleaned,retained,last_error;
    uint32_t failure,detail[4];
    uint32_t restore_register,restore_expected,restore_actual;
    uint64_t last_transfer,fault_address;
    uint32_t event_code,event_channel,event_type,fault_status,fault_syndrome;
    uint32_t tables_ready,table_regions_verified;
    uint32_t rx_ready,rx_allocated[2],rx_events[2],rx_started[2],rx_posted[2],rx_completed[2],rx_event_next[2];
    uint32_t tx_ready,tx_event_allocated,tx_allocated,tx_started;
    uint32_t old_smr[2],old_s2cr[2],old_cb[10],old_cbar,old_cba2r;
    uint32_t diag_samples,diag_fault_bits;
    /* RX10 counters only. They do not imply that WDA or IMS is ready. */
    uint32_t map_skipped,map_invalid,map_frames,map_commands,map_other,map_v4,map_v6,map_bytes,map_fragment;
    uint32_t tx_posted,tx_completed,tx_event_next,rx_packets,rx_bad;
};
bool polaris_ipa_path_start(struct polaris_ipa_path *,const struct polaris_ipa_state *);
void polaris_ipa_path_quiesce(struct polaris_ipa_path *);
void polaris_ipa_path_release(struct polaris_ipa_path *,bool);
void polaris_ipa_path_poll(struct polaris_ipa_path *);
bool polaris_ipa_path_single_rx(const struct polaris_ipa_path *);
unsigned polaris_ipa_path_receive(struct polaris_ipa_path *,void (*)(uint8_t,const uint8_t *,size_t));
bool polaris_ipa_path_transmit(struct polaris_ipa_path *,uint8_t,const void *,size_t);
#endif
