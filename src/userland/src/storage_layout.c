/* Publish verified geometry before launchd; allocation counters remain live. */
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include "storage_layout.h"
int main(void)
{
    struct hakios_storage_space space;
    if(!hakios_publish_storage_layout() || !hakios_storage_space(&space)) {
        fprintf(stderr,"storage_layout: geometry unavailable errno=%d\n",errno);return 1;
    }
    printf("storage_layout: total=%llu data=%llu available=%llu system_and_firmware=%llu physical=%llu ios_partition=%llu\n",
        (unsigned long long)space.total,(unsigned long long)space.data,
        (unsigned long long)space.available,(unsigned long long)space.system,
        (unsigned long long)space.physical,(unsigned long long)space.partition);
    return 0;
}
