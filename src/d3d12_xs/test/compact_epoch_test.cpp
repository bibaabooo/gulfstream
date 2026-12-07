#include "xs_compact_epoch.h"
#include <cstdio>
#include <limits>
using xs::vram::NoFitEpoch;
int main() {
    NoFitEpoch<4> n;
    unsigned checks=0, failed=0;
    auto expect=[&](bool ok,const char* why){++checks;if(!ok){++failed;printf("FAIL: %s\n",why);}};
    for(unsigned i=0;i<4;++i)expect(!n.skip(i),"initial sources eligible");
    n.start(); n.finish(0,true);
    expect(n.skip(0)&&!n.skip(1),"one exact failed source excluded, other sources eligible");
    n.start(); n.finish(1,false);
    expect(!n.skip(1),"partial/busy/failed host creation does not exclude source");
    n.changed(); expect(!n.skip(0),"real placement/release invalidates old no-fit");
    n.start(); n.changed(); n.finish(2,true);
    expect(!n.skip(2),"layout changed during selection/failure, no stale proof");
    n.start(); n.finish(2,true); n.start(); n.finish(3,true);
    expect(n.skip(2)&&n.skip(3),"multiple dry sources can be excluded independently");
    n.start(); n.finish(~0u,true);
    expect(!n.skip(~0u),"no source has no mark");
    n.layout=std::numeric_limits<uint64_t>::max();n.changed();
    expect(n.layout==1&&!n.skip(0)&&!n.skip(1)&&!n.skip(2)&&!n.skip(3),"epoch wrap cannot revive any old mark");
    using xs::vram::fuller_than;
    expect(fuller_than(8,16,0,8,16,1)&&!fuller_than(8,16,1,8,16,0),"equal fills have a deterministic direction");
    expect(fuller_than(4,8,2,8,16,3)&&!fuller_than(8,16,3,4,8,2),"equal fractions of different capacities");
    expect(fuller_than(9,16,9,8,16,0)&&!fuller_than(7,16,0,8,16,9),"strict fullness precedes tie order");
    printf("compaction no-fit epoch: %u checks, %u failed\n",checks,failed);
    return failed?1:0;
}