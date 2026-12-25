#include "../src/metal_ci_lookup.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    assert(hm_ci_lookup_copy(0x32433038,30,1024,1,1024,1,2048,4096,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,1024,1,1024,1,2048,2047,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,1024,1,1024,1,2047,4096,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,1025,1,1024,1,4096,4096,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,1024,2,1024,2,2048,4096,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,1024,1,1024,1,2048,4096,3));
    assert(!hm_ci_lookup_copy(0x32433038,25,1024,1,1024,1,2048,4096,1));
    assert(!hm_ci_lookup_copy(0x31433068,30,1024,1,1024,1,2048,4096,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,SIZE_MAX,1,SIZE_MAX,1,SIZE_MAX,SIZE_MAX,1));
    assert(!hm_ci_lookup_copy(0x32433038,30,0,1,1024,1,2048,4096,1));
    puts("PASS Core Image lookup table: format, bounds, read-only usage and overflow");
}
