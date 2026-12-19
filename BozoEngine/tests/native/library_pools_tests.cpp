// SPDX-License-Identifier: MIT
// Variable and fixed memory pools (thvpool, thfpool), RotateThreadReadyQueue, sceSifGetNextRequest, toupper, tolower
// and strchr in the native library host. ABI and error values follow PS2SDK's thvpool, thfpool, thbase, sifcmd,
// sysclib and kerr headers.
#include "bozo/native/compiled_libraries.h"
#include "bozo/ee/dispatcher.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace bozo::native::irx;
namespace {
void check(bool v,const char *what){if(!v)throw std::runtime_error(std::string("native pools: ")+what);}
template<class F>void rejects(F f,const char *message){bool yes=false;try{f();}catch(const std::runtime_error &e){yes=std::strstr(e.what(),message)!=nullptr;}check(yes,message);}
struct TestHost:bozo::ee::Host {
    bozo::libs::Libraries libraries;
    void libraryCall(bozo::ee::Dispatcher &,R5900Context *,uint32_t)override{throw std::runtime_error("unexpected EE library call");}
    void vu0Microprogram(bozo::ee::Dispatcher &,R5900Context *,uint32_t)override{throw std::runtime_error("unexpected VU");}
    void ioRead(bozo::ee::Dispatcher &,R5900Context *,uint32_t,uint32_t,uint64_t[2])override{throw std::runtime_error("unexpected device read");}
    void ioWrite(bozo::ee::Dispatcher &,R5900Context *,uint32_t,uint32_t,const uint64_t[2])override{throw std::runtime_error("unexpected device write");}
    void fault(bozo::ee::Dispatcher &,R5900Context *,const std::string &s)override{throw std::runtime_error(s);}
};
constexpr uint32_t entry=0xc000,params=0xc100,info=0xc140,text=0xc180,heapStart=0x10000,heapEnd=0x180000;
constexpr uint32_t createVpl=0xc300,deleteVpl=0xc308,allocVpl=0xc310,pAllocVpl=0xc318,freeVpl=0xc320,referVpl=0xc328,
    createFpl=0xc330,deleteFpl=0xc338,allocFpl=0xc340,pAllocFpl=0xc348,freeFpl=0xc350,referFpl=0xc358,
    largest=0xc360,rotate=0xc368,nextRequest=0xc370,upper=0xc378,lower=0xc380,strchrCall=0xc388;
void unused(Env &){throw std::runtime_error("unbound fixture entry");}
const Entry entries[]={{entry,unused}};
const Registration registration("pools",1,0xc000,0x400,entries,1);
uint32_t call(Env &e,uint32_t function,uint32_t a=0,uint32_t b=0,uint32_t c=0,uint32_t d=0){
    e.cpu.gpr[4]=a;e.cpu.gpr[5]=b;e.cpu.gpr[6]=c;e.cpu.gpr[7]=d;e.cpu.gpr[31]=0xc004;
    check(e.call(function,0xc004),"unexpected yield");return e.cpu.gpr[2];
}
struct Fixture {
    TestHost eeHost;bozo::ee::Dispatcher dispatcher{eeHost};CompiledLibraries host{eeHost.libraries,heapStart};
    Fixture(){
        eeHost.libraries.attach(dispatcher);
        Image image{"pools",1,0xc000,entry,0x12340,std::vector<uint8_t>(0x400)};
        image.imports={{createVpl,"thvpool",4},{deleteVpl,"thvpool",5},{allocVpl,"thvpool",6},{pAllocVpl,"thvpool",7},
            {freeVpl,"thvpool",9},{referVpl,"thvpool",11},{createFpl,"thfpool",4},{deleteFpl,"thfpool",5},
            {allocFpl,"thfpool",6},{pAllocFpl,"thfpool",7},{freeFpl,"thfpool",9},{referFpl,"thfpool",11},
            {largest,"sysmem",7},{rotate,"thbase",16},{nextRequest,"sifcmd",20},{upper,"sysclib",6},{lower,"sysclib",7},
            {strchrCall,"sysclib",21}};
        host.addImage(std::move(image));
        host.bindNative(entry,[this](Env &e){const auto ret=e.cpu.gpr[31];
            constexpr uint32_t whole=heapEnd-heapStart;
            // A variable pool of 0x1000 bytes: its region comes from the heap.
            e.w32(params,0);e.w32(params+4,0);e.w32(params+8,0x1000);
            const uint32_t vpl=call(e,createVpl,params);
            check(int32_t(vpl)>0,"variable pool created");
            check(call(e,largest)==whole-0x1000,"the pool's region is taken from the heap");
            const uint32_t a=call(e,allocVpl,vpl,0x800),b=call(e,pAllocVpl,vpl,0x800);
            check(a && b && b>=a+0x800 && b+0x800<=a+0x1000,"two blocks inside the pool's region");
            check(call(e,pAllocVpl,vpl,0x10)==uint32_t(-400),"a full pool fails a poll with KE_NO_MEMORY");
            rejects([&]{call(e,allocVpl,vpl,0x10);},"pool 1 is exhausted");
            check(call(e,pAllocVpl,vpl,0x2000)==uint32_t(-427),"a request larger than the pool is KE_ILLEGAL_MEMSIZE");
            check(call(e,freeVpl,vpl,a)==0,"a block freed");
            check(call(e,freeVpl,vpl,a)==uint32_t(-426),"a block freed twice is KE_ILLEGAL_MEMBLOCK");
            check(call(e,pAllocVpl,vpl,0x400)==a,"freed space is reused first fit");
            check(call(e,referVpl,vpl,info)==0 && e.r32(info+8)==0x1000 && e.r32(info+12)==0x400,"variable pool status");
            check(call(e,pAllocFpl,vpl)==uint32_t(-412),"a variable pool id is not a fixed pool");
            check(call(e,deleteVpl,vpl)==0 && call(e,largest)==whole,"deleting returns the region to the heap");
            check(call(e,pAllocVpl,vpl,0x10)==uint32_t(-411),"a deleted pool is KE_UNKNOWN_VPLID");
            // A fixed pool of three 0x24-byte blocks (rounded to 0x30).
            e.w32(params+8,0x24);e.w32(params+12,3);
            const uint32_t fpl=call(e,createFpl,params);
            check(int32_t(fpl)>0,"fixed pool created");
            const uint32_t x=call(e,allocFpl,fpl),y=call(e,pAllocFpl,fpl),z=call(e,pAllocFpl,fpl);
            check(x && y==x+0x30 && z==y+0x30,"blocks are the rounded size apart");
            check(call(e,pAllocFpl,fpl)==uint32_t(-400),"an empty fixed pool fails a poll");
            check(call(e,freeFpl,fpl,y)==0 && call(e,pAllocFpl,fpl)==y,"a freed block is handed out again");
            check(call(e,referFpl,fpl,info)==0 && e.r32(info+8)==0x30 && e.r32(info+12)==3 && e.r32(info+16)==0,"fixed pool status");
            check(call(e,deleteFpl,fpl)==0,"fixed pool deleted");
            e.w32(params+12,0);
            check(call(e,createFpl,params)==uint32_t(-427),"a fixed pool of no blocks is refused");
            // Other calls.
            check(call(e,rotate,0x20)==0,"RotateThreadReadyQueue");
            check(call(e,nextRequest,0xc1c0)==0,"no request is ever queued");
            check(call(e,upper,'q')=='Q' && call(e,upper,'5')=='5' && call(e,lower,'Q')=='q',"toupper and tolower");
            const char s[]="ab:cd";for(unsigned i=0;i<sizeof s;++i)e.w8(text+i,uint8_t(s[i]));
            check(call(e,strchrCall,text,':')==text+2 && call(e,strchrCall,text,'z')==0 &&
                  call(e,strchrCall,text,0)==text+5,"strchr");
            e.cpu.gpr[2]=1;e.cpu.pc=ret;
        });
    }
    void run(){check(host.startImage("pools")==1,"completed native entry");}
};
}
int main(){try{
    Fixture fixture;fixture.run();
    std::puts("native memory pools and thread, SIF and sysclib helpers passed");return 0;
}catch(const std::exception &e){std::fprintf(stderr,"%s\n",e.what());return 1;}}
