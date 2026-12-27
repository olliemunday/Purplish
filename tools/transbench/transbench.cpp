// transbench <dyld_shared_cache> [blocks] [rounds]: how long dynarmic takes to translate a block, without running it.
// Steady to about 1%, where a whole boot varies by 5%. Android or Linux, arm64.
//   MODE=64|arm|odd   an arm64 cache; ARM starts; starts at odd places (much vector code). Default: Thumb functions.
//   PCS=<file>        needed with MODE=arm, odd: the first run finds the starts the translator accepts, writes them there
//                     and ends (a minute); later runs read it. MODE=64 the same.
//   DUMP=<file>       writes the code made in the first round. Two builds make the same code if their files differ in
//                     nothing but the one or two host addresses that also differ between two runs of one build.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <set>
#include <vector>
#define protected public
#define private public
#include "dynarmic/backend/arm64/a32_address_space.h"
#undef private
#undef protected
#include <unistd.h>
#include "dynarmic/interface/A32/a32.h"
#include "dynarmic/interface/exclusive_monitor.h"
#include "dynarmic/frontend/A32/a32_location_descriptor.h"
#define protected public
#define private public
#include "dynarmic/backend/arm64/a64_address_space.h"
#undef private
#undef protected
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
using namespace Dynarmic;
static std::vector<uint8_t> img; static const uint32_t base = 0x30000000;
struct Cb final : A32::UserCallbacks {
    std::optional<std::uint32_t> MemoryReadCode(A32::VAddr a) override { uint32_t v=0,o=a-base; if (o+4<=img.size()) memcpy(&v,&img[o],4); return v; }
    uint8_t MemoryRead8(uint32_t) override {return 0;} uint16_t MemoryRead16(uint32_t) override {return 0;}
    uint32_t MemoryRead32(uint32_t) override {return 0;} uint64_t MemoryRead64(uint32_t) override {return 0;}
    void MemoryWrite8(uint32_t,uint8_t) override {} void MemoryWrite16(uint32_t,uint16_t) override {}
    void MemoryWrite32(uint32_t,uint32_t) override {} void MemoryWrite64(uint32_t,uint64_t) override {}
    void InterpreterFallback(uint32_t,size_t) override {} void CallSVC(uint32_t) override {}
    void ExceptionRaised(uint32_t,A32::Exception) override {} void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override {return 1;}
};
static double cpu();
struct Cb64 final : A64::UserCallbacks {
    std::optional<std::uint32_t> MemoryReadCode(uint64_t a) override { uint32_t v=0;uint64_t o=a-base; if (o+4<=img.size()) memcpy(&v,&img[o],4); return v; }
    uint8_t MemoryRead8(uint64_t) override {return 0;} uint16_t MemoryRead16(uint64_t) override {return 0;}
    uint32_t MemoryRead32(uint64_t) override {return 0;} uint64_t MemoryRead64(uint64_t) override {return 0;}
    A64::Vector MemoryRead128(uint64_t) override {return {};}
    void MemoryWrite8(uint64_t,uint8_t) override {} void MemoryWrite16(uint64_t,uint16_t) override {}
    void MemoryWrite32(uint64_t,uint32_t) override {} void MemoryWrite64(uint64_t,uint64_t) override {}
    void MemoryWrite128(uint64_t,A64::Vector) override {}
    void InterpreterFallback(uint64_t,size_t) override {} void CallSVC(uint32_t) override {}
    void ExceptionRaised(uint64_t,A64::Exception) override {} void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override {return 1;} uint64_t GetCNTPCT() override {return 0;}
};
#include <sys/wait.h>
#include <fcntl.h>
#include <signal.h>
// Some starts are not code: the translator asserts on them. Try in a child process, keep what survives.
template<class P,class F> static void probe(std::vector<P>& v,F&& one){
    std::vector<P> ok;
    if(FILE*f=fopen(getenv("PCS"),"rb")){ v.resize(1u<<20); v.resize(fread(v.data(),sizeof(P),v.size(),f)); fclose(f); return; }
    auto rec=[&](auto&& self,size_t a,size_t b)->void{ if(a>=b) return; fflush(stdout); pid_t c=fork(); if(!c){ signal(SIGABRT,SIG_DFL); int n=open("/dev/null",1); dup2(n,2); for(size_t i=a;i<b;i++) one(v[i]); _exit(0);} int st; waitpid(c,&st,0);
        if(st==0){ ok.insert(ok.end(),v.begin()+a,v.begin()+b); return;} if(b-a==1) return; size_t m=(a+b)/2; self(self,a,m); self(self,m,b); };
    for(size_t i=0;i<v.size();i+=64) rec(rec,i,std::min(v.size(),i+64));
    v=ok; FILE*f=fopen(getenv("PCS"),"wb"); fwrite(v.data(),sizeof(P),v.size(),f); fclose(f); _exit(0);
}
static int main64(size_t want,int rounds){
    std::vector<uint64_t> pcs; for(uint32_t o=0;o+64<img.size()&&pcs.size()<want;o+=4){ uint32_t w; memcpy(&w,&img[o],4); if((w&0xffc07fff)==0xa9807bfd||(o%1024==0)) pcs.push_back(base+o); }
    static Cb64 cb; static ExclusiveMonitor mon(4); std::vector<double> r; size_t bytes=0; static uint64_t tp;
    void** pt=(void**)calloc(1u<<24,8);
    for(int k=0;k<rounds;k++){
        A64::UserConfig cfg{}; cfg.callbacks=&cb; cfg.code_cache_size=128u<<20; cfg.page_table=pt; cfg.page_table_address_space_bits=36; cfg.global_monitor=&mon; cfg.processor_id=0;
        cfg.tpidrro_el0=&tp; cfg.tpidr_el0=&tp; cfg.enable_cycle_counting=false; cfg.define_unpredictable_behaviour=true;
        cfg.silently_mirror_page_table=false; cfg.absolute_offset_page_table=true; cfg.detect_misaligned_access_via_page_table=16|32|64|128; cfg.only_detect_misalignment_via_page_table_on_page_boundary=true;
        auto sp=std::make_unique<Backend::Arm64::A64AddressSpace>(cfg);
        if(!k) probe(pcs,[&](uint64_t pc){ sp->GetOrEmit(A64::LocationDescriptor{pc,FP::FPCR{0}},nullptr,true); });
        double t=cpu(); size_t n=0;
        for(uint64_t pc:pcs){ A64::LocationDescriptor d{pc,FP::FPCR{0}}; if(sp->GetOrEmit(d,nullptr,true)) n++; }
        t=cpu()-t; r.push_back(t/n); bytes=sp->code.offset();
        if(!k&&getenv("DUMP")){FILE*o=fopen(getenv("DUMP"),"wb");fwrite(sp->mem.ptr(),1,bytes,o);fclose(o);}
        if(!k) printf("A64 blocks %zu, code %zu bytes\n",n,bytes);
    }
    std::sort(r.begin(),r.end()); printf("us/block: best %.3f median %.3f\n",r[0],r[r.size()/2]); return 0;
}
static double cpu(){timespec t;clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return t.tv_sec*1e6+t.tv_nsec/1e3;}
#include <sys/personality.h>
#include <unistd.h>
int main(int c,char**v){
    if(!(personality(0xffffffff)&ADDR_NO_RANDOMIZE)){personality(ADDR_NO_RANDOMIZE);execv("/proc/self/exe",v);}
    if(getenv("DUMP")) setvbuf(stdout,0,_IONBF,0);
    FILE*f=fopen(v[1],"rb"); if(!f){perror("open");return 1;} fseek(f,0x100000*8,SEEK_SET); img.resize(48u<<20); img.resize(fread(img.data(),1,img.size(),f)); fclose(f);
    size_t want=c>2?atoi(v[2]):40000; int rounds=c>3?atoi(v[3]):5;
    const char* mode=getenv("MODE"); if(mode&&!strcmp(mode,"64")) return main64(want,rounds);
    const bool arm=mode&&!strcmp(mode,"arm"), odd=mode&&!strcmp(mode,"odd");
    std::vector<uint32_t> pcs; if(arm) for(uint32_t o=0;o+64<img.size()&&pcs.size()<want;o+=340*4) pcs.push_back(base+o);
    if(odd) for(uint32_t o=0;o+64<img.size()&&pcs.size()<want;o+=1214) pcs.push_back(base+o);
    if(!arm&&!odd) for(uint32_t o=0;o+64<img.size()&&pcs.size()<want;o+=2){ if(img[o+1]==0xb5&&(img[o]&0x80)&&img[o+3]==0xaf) pcs.push_back(base+o); }
    static auto* pt=(std::array<uint8_t*,1u<<20>*)calloc(1u<<20,8);
    Cb cb; ExclusiveMonitor mon(4); std::vector<double> r; size_t bytes=0;
    for(int k=0;k<rounds;k++){
        A32::UserConfig cfg{}; cfg.callbacks=&cb; cfg.arch_version=A32::ArchVersion::v7; cfg.code_cache_size=128u<<20; cfg.page_table=pt;
        cfg.tagged_offset_page_table=true; cfg.mem_group_reuse=true; cfg.global_monitor=&mon; cfg.processor_id=0; cfg.inline_exclusive_access=true; cfg.inline_exclusive_lse=true;
        cfg.enable_cycle_counting=false; cfg.define_unpredictable_behaviour=true;
        cfg.detect_misaligned_access_via_page_table=16|32|64|128; cfg.only_detect_misalignment_via_page_table_on_page_boundary=true;
        auto sp=std::make_unique<Backend::Arm64::A32AddressSpace>(cfg); 
        size_t pre=sp->code.offset(); if(!k&&(arm||odd)) probe(pcs,[&](uint32_t pc){ sp->GetOrEmit(A32::LocationDescriptor{pc,A32::PSR{arm?0x10u:0x30u},A32::FPSCR{0}},nullptr,true); }); double t=cpu(); size_t n=0;
        for(uint32_t pc:pcs){ A32::LocationDescriptor d{pc,A32::PSR{arm?0x10u:0x30u},A32::FPSCR{0}}; if(sp->GetOrEmit(d,nullptr,true)) n++; }
        t=cpu()-t; r.push_back(t/n); bytes=sp->code.offset();
        if(!k&&getenv("DUMP")){FILE*o=fopen(getenv("DUMP"),"wb");fwrite(sp->mem.ptr(),1,bytes,o);fclose(o);}
        if(!k){ uint64_t h=14695981039346656037ull; auto* w=(const uint32_t*)sp->mem.ptr(); for(size_t i=pre/4;i<bytes/4;i++) h=(h^w[i])*1099511628211ull; printf("hash %016llx from %zu\n",(unsigned long long)h,pre);}
        if(!k) printf("functions %zu, code %zu bytes\n",n,bytes);
    }
    std::sort(r.begin(),r.end()); printf("us/block: best %.3f median %.3f\n",r[0],r[r.size()/2]);
}
