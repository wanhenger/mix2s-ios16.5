#include "../src/lock_widget_scope.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    assert(lw_accessory_size(61.5,61.5));
    assert(lw_accessory_size(141,61.5));
    assert(lw_accessory_size(312,36));
    assert(!lw_accessory_size(141,141));
    assert(!lw_accessory_size(320,300));
    assert(!lw_accessory_size(0,61.5));
    assert(!lw_accessory_size(141,-1));
    assert(!lw_accessory_size(NAN,61.5));
    assert(!lw_accessory_size(61.5,INFINITY));
    puts("PASS lock accessory sizes; home widgets and invalid metrics excluded");
}
