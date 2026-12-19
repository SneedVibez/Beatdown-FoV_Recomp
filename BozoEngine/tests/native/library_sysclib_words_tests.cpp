// SPDX-License-Identifier: MIT
// sysclib's strstr (34), wmemcopy (40) and wmemset (41) as a compiled module imports them.
#include "bozo/native/compiled_libraries.h"
#include <cstdio>
#include <cstring>
#include <stdexcept>
using namespace bozo::native::irx;
namespace {
void check(bool ok){if(!ok)throw std::runtime_error("native library sysclib word routines assertion failed");}
void put(Env &e,uint32_t at,const char *text){for(size_t i=0;i<=std::strlen(text);++i)e.w8(at+uint32_t(i),uint8_t(text[i]));}
uint32_t call(Env &e,uint32_t stub,uint32_t a0,uint32_t a1,uint32_t a2){
    e.cpu.gpr[4]=a0;e.cpu.gpr[5]=a1;e.cpu.gpr[6]=a2;e.cpu.gpr[31]=0x7004;
    check(e.call(stub,0x7004));return e.cpu.gpr[2];
}
void run(Env &e){
    const auto caller=e.cpu.gpr[31];
    // strstr: found, at the start, absent, the empty needle.
    put(e,0x7100,"-vol:12 -pan:3");put(e,0x7140,"-pan");put(e,0x7150,"-vol");put(e,0x7160,"-rev");put(e,0x7170,"");
    check(call(e,0x7380,0x7100,0x7140,0)==0x7108);
    check(call(e,0x7380,0x7100,0x7150,0)==0x7100);
    check(call(e,0x7380,0x7100,0x7160,0)==0);
    check(call(e,0x7380,0x7100,0x7170,0)==0x7100);
    // wmemcopy: bytes / 4 words, nothing past them.
    for(uint32_t i=0;i<16;++i){e.w32(0x7200+4*i,0x11110000u+i);e.w32(0x7280+4*i,0xcdcdcdcdu);}
    check(call(e,0x7388,0x7280,0x7200,0x1b)==0x7280);
    for(uint32_t i=0;i<16;++i)check(e.r32(0x7280+4*i)==(i<6?0x11110000u+i:0xcdcdcdcdu));
    // wmemset: the value in every word, nothing past them.
    check(call(e,0x7390,0x7280,0x5a5a0001u,0x10)==0x7280);
    for(uint32_t i=0;i<16;++i)check(e.r32(0x7280+4*i)==(i<4?0x5a5a0001u:i<6?0x11110000u+i:0xcdcdcdcdu));
    e.cpu.pc=caller;
}
const Entry entries[]={{0x7000,run}};
const Registration registration("sysclib-words",0x1416,0x7000,0x400,entries,1);
}
int main(){try{
    bozo::libs::Libraries libraries;CompiledLibraries host(libraries,0x10000);
    host.addImage({"sysclib-words",0x1416,0x7000,0x7000,0,std::vector<uint8_t>(0x400),
                   {{0x7380,"sysclib",34},{0x7388,"sysclib",40},{0x7390,"sysclib",41}},{},false});
    check(host.startImage("sysclib-words")==1);
    std::puts("native library sysclib strstr/wmemcopy/wmemset passed");return 0;
}catch(const std::exception &e){std::fprintf(stderr,"%s\n",e.what());return 1;}}
