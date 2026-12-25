#ifndef POLARIS_IPA_FW_H
#define POLARIS_IPA_FW_H
#include "polaris_ipa.h"
struct polaris_ipa_image {
    const uint8_t *metadata;
    size_t metadata_bytes;
    const uint8_t *segment[3];
    size_t segment_bytes[3];
};
extern const struct polaris_ipa_image polaris_ipa_image;
bool polaris_ipa_firmware_start(struct polaris_ipa_state *,const struct polaris_ipa_image *);
void polaris_ipa_firmware_stop(struct polaris_ipa_state *);
#endif
