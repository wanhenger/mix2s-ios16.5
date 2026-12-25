#include "../src/metal_poster_usage.h"
#include <assert.h>
#include <stdio.h>
int main(void) {
    assert(hm_poster_texture_usage("PosterBoard",2,80,1,4)==5);
    assert(hm_poster_texture_usage("PosterBoard",2,115,1,6)==7);
    assert(hm_poster_texture_usage("PosterBoard",2,80,1,1)==1);
    assert(hm_poster_texture_usage("PosterBoard",2,80,1,0)==0);
    assert(hm_poster_texture_usage("PosterBoard",2,252,1,4)==4);
    assert(hm_poster_texture_usage("PosterBoard",2,253,1,4)==4);
    assert(hm_poster_texture_usage("PosterBoard",2,80,4,4)==4);
    assert(hm_poster_texture_usage("PosterBoard",4,80,1,4)==4);
    assert(hm_poster_texture_usage("PosterBoardOther",2,80,1,4)==4);
    assert(hm_poster_texture_usage("backboardd",2,80,1,4)==4);
    assert(hm_poster_texture_usage(0,2,80,1,4)==4);
    puts("PASS PosterBoard blur targets: sampled color usage, depth/MSAA and other clients preserved");
}
