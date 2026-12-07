#include "snapshot_guard.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    uint8_t data[256]={0};const void *payload=NULL;size_t size=0;
    const char *id="test-game/coop/v1";
    for(unsigned i=0;i<128;++i)data[SNES_SNAPSHOT_GUARD_PREFIX+i]=(uint8_t)i;
    size_t n=snes_snapshot_guard_finish(data,sizeof(data),128,id);
    assert(n==128+SNES_SNAPSHOT_GUARD_OVERHEAD);
    assert(snes_snapshot_guard_finish(NULL,0,128,id)==n);
    assert(snes_snapshot_guard_open(data,n,id,&payload,&size));
    assert(size==128 && payload==data+SNES_SNAPSHOT_GUARD_PREFIX);
    assert(!snes_snapshot_guard_open(data,n,NULL,&payload,&size));
    assert(!snes_snapshot_guard_open(data,n,"different/mode",&payload,&size));
    for(size_t i=0;i<n;++i) {
        data[i]^=1;assert(!snes_snapshot_guard_open(data,n,id,&payload,&size));data[i]^=1;
    }
    for(size_t i=0;i<n;++i)assert(!snes_snapshot_guard_open(data,i,id,&payload,&size));
    assert(!snes_snapshot_guard_open(data,n+1,id,&payload,&size));
    const uint8_t old[]={1,2,3,4};
    assert(snes_snapshot_guard_open(old,sizeof(old),NULL,&payload,&size));
    assert(payload==old && size==sizeof(old));
    assert(!snes_snapshot_guard_open(old,sizeof(old),id,&payload,&size));
    assert(!snes_snapshot_guard_finish(data,4,128,id));
    assert(!snes_snapshot_guard_finish(NULL,0,SIZE_MAX,id));
    assert(!snes_snapshot_guard_identity_valid("12345678901234567890123456789012"));
    /* Local envelope (rewind ring): identity, size and header checked, no CRC,
     * and never accepted by the ordinary opener that files and peers use. The
     * local opener still checks the CRC of an envelope that carries one. */
    assert(snes_snapshot_guard_open_local(data,n,id,&payload,&size));
    data[n-1]^=1;assert(!snes_snapshot_guard_open_local(data,n,id,&payload,&size));data[n-1]^=1;
    size_t l=snes_snapshot_guard_finish_local(data,sizeof(data),128,id);
    assert(l==n && snes_snapshot_guard_finish_local(NULL,0,128,id)==n);
    assert(snes_snapshot_guard_open_local(data,l,id,&payload,&size));
    assert(size==128 && payload==data+SNES_SNAPSHOT_GUARD_PREFIX);
    for(unsigned i=0;i<128;++i)assert(((const uint8_t *)payload)[i]==(uint8_t)i);
    assert(!snes_snapshot_guard_open(data,l,id,&payload,&size));
    assert(!snes_snapshot_guard_open(data,l,NULL,&payload,&size));
    assert(!snes_snapshot_guard_open_local(data,l,"different/mode",&payload,&size));
    assert(!snes_snapshot_guard_open_local(data,l,NULL,&payload,&size));
    for(size_t i=0;i<SNES_SNAPSHOT_GUARD_PREFIX;++i) {
        data[i]^=1;assert(!snes_snapshot_guard_open_local(data,l,id,&payload,&size));data[i]^=1;
    }
    for(size_t i=0;i<l;++i)assert(!snes_snapshot_guard_open_local(data,i,id,&payload,&size));
    assert(!snes_snapshot_guard_open_local(data,l+1,id,&payload,&size));
    assert(!snes_snapshot_guard_finish_local(data,4,128,id));
    puts("snapshot guard: integrity, mode identity, bounds, unguarded compatibility and local envelopes passed");
    return 0;
}
