#include "../printsphere_schedule.h"
#include <cassert>
#include <cstdio>
using printsphere::DisplaySchedule;
struct Mock {uint32_t age_ms(unsigned slot)const{return slot==1?age:UINT32_MAX;}uint32_t age=UINT32_MAX;};
int main(){
 DisplaySchedule s;
 unsigned count=0;
 for(unsigned i=0;i<1000;i++)count+=s.service(i,0,false,true);
 assert(count==125);
 assert(s.service(1000,1,false,true));
 assert(s.service(1001,2,false,true));
 assert(s.service(1002,2,true,true));
 assert(!s.service(1051,2,false,false));
 assert(s.service(1052,2,false,false));
 Mock lan;Mock *ptr=&lan;
 uint32_t base=UINT32_MAX-5011;
 assert(s.allow_camera(base,ptr));
 assert(s.allow_camera(base+8999,lan));
 assert(!s.allow_camera(base+14000,lan));
 assert(!s.allow_camera(base+17499,lan));
 assert(s.allow_camera(base+17500,lan));
 assert(!s.allow_camera(base+26500,lan));
 lan.age=90;
 assert(s.allow_camera(base+26600,lan));
 s.reset_camera();assert(s.allow_camera(base+26601,lan));
 puts("PASS service priority, idle gating, clock rollover, actual radio release, early telemetry, page reset");
}
