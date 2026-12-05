// SPDX-License-Identifier: BSD-3-Clause
// Release-only FPS/runtime integration derived from the ReXGlue Horizon SDK.
// No stack sampling, CPU reports, profiling counters or diagnostic libnx timers.
#include <switch.h>
#include <atomic>
#include <cstdio>
#ifdef P2_NVK_AB_DIAG
#include <cstring>
#endif
#include <malloc.h>
#include "../project/src/native/staging_reuse_stats.h"
#include "../project/src/native/frame_pacing_window.h"
extern "C" bool P2LightFrameReportEnabled(void);
extern "C" bool P2CpuIdleReportEnabled(void);
#include <rex/ui/switch_apm.h>
#include <rex/ui/switch_saltynx.h>
#include <rex/ui/switch_sysclk.h>
extern "C" {
#ifdef P2_NVK_AB_DIAG
extern char _start[];
#endif
const char* RexSwitchLogDir(void);
Result __real_threadCreate(Thread*,ThreadFunc,void*,void*,size_t,int,int);
Result __real_threadClose(Thread*);
Result __real_nvFenceWait(NvFence*,s32);
Result __real_nvGpuChannelKickoff(NvGpuChannel*);
Result __real_nvMapCreate(NvMap*,void*,u32,u32,NvKind,bool);
Result __real_nvAddressSpaceAllocFixed(NvAddressSpace*,bool,u64,iova_t);
Result __real_nvioctlNvhostAsGpu_MapBufferEx(u32,u32,u32,u32,u32,u64,u64,u64,u64*);
void __real_armDCacheClean(void*,size_t);
Result __real_nwindowQueueBuffer(NWindow*,s32,const NvMultiFence*);
Result __real_bqDequeueBuffer(Binder*,bool,u32,u32,s32,u32,s32*,NvMultiFence*);
void __real_svcSleepThread(s64);
}
extern "C" void p2_applet_memory_stats(uint64_t*,uint64_t*,uint64_t*,uint64_t*,int*);
namespace {
std::atomic<u64> g_counters[1]{};
std::atomic<uint32_t> g_resolution{(1280u<<16)|720u};
Thread g_thread;
p2::native::FramePacingWindow g_pacing;
std::atomic<u64> g_last_present_tick{0};
u64 g_report_tick=0,g_report_presents=0;
// PERF pass 80 (p2_cpu_idle_report, off by default): CPU load per core in the release build. The kernel
// only reports the idle time of the core the caller runs on (InfoType_IdleTickCount, subtype -1), so this
// worker visits each core of the process mask once per 10 s window, then restores its own mask. Game
// threads are not touched.
u64 g_idle_last[4]={},g_idle_tick=0;
bool g_idle_have=false;
void WriteCpuIdle(u64 now,u64 freq){
  if(!P2CpuIdleReportEnabled())return;
  u64 process_mask=0;
  if(R_FAILED(svcGetInfo(&process_mask,InfoType_CoreMask,CUR_PROCESS_HANDLE,0)))return;
  s32 own_pref=0;u64 own_mask=0;
  if(R_FAILED(svcGetThreadCoreMask(&own_pref,&own_mask,CUR_THREAD_HANDLE)))return;
  u64 idle[4]={};bool ok[4]={};
  for(int c=0;c<4;++c){
    if(!(process_mask&(1ull<<c)))continue;
    if(R_FAILED(svcSetThreadCoreMask(CUR_THREAD_HANDLE,c,1ull<<c)))continue;
    __real_svcSleepThread(0);  // reschedule onto core c
    if(svcGetCurrentProcessorNumber()!=u32(c))continue;
    ok[c]=R_SUCCEEDED(svcGetInfo(&idle[c],InfoType_IdleTickCount,INVALID_HANDLE,UINT64_MAX));
  }
  svcSetThreadCoreMask(CUR_THREAD_HANDLE,own_pref,own_mask);
  const u64 tick=armGetSystemTick();
  if(g_idle_have&&tick>g_idle_tick){
    const double window=double(tick-g_idle_tick);
    char path[1024];std::snprintf(path,sizeof(path),"%scpu_idle.csv",RexSwitchLogDir());
    if(FILE* f=std::fopen(path,"a")){
      if(std::ftell(f)==0)std::fprintf(f,"tick_s,window_s,busy0_pct,busy1_pct,busy2_pct,busy3_pct,busy_total_pct\n");
      std::fprintf(f,"%.3f,%.3f",double(now)/double(freq),window/double(freq));
      double total=0;
      for(int c=0;c<4;++c){
        if(ok[c]&&g_idle_last[c]&&idle[c]>=g_idle_last[c]){
          double busy=100.0-double(idle[c]-g_idle_last[c])*100.0/window;
          if(busy<0)busy=0;
          total+=busy;std::fprintf(f,",%.1f",busy);
        }else std::fprintf(f,",-1");
      }
      std::fprintf(f,",%.1f\n",total);
      std::fclose(f);
    }
  }
  for(int c=0;c<4;++c)g_idle_last[c]=ok[c]?idle[c]:0;
  g_idle_tick=tick;g_idle_have=true;
}
void WriteLightReport(u64 now,u64 freq) {
  if(!P2LightFrameReportEnabled()) return;
  const u64 presents=g_counters[0].load(std::memory_order_relaxed);
  if(!g_report_tick){g_pacing.Take();g_report_tick=now;g_report_presents=presents;return;}
  if(now-g_report_tick<10*freq)return;
  WriteCpuIdle(now,freq);
  const double seconds=double(now-g_report_tick)/double(freq);
  const auto frame=g_pacing.Take();
  const auto& staging=p2::native::staging_reuse_counters;
  char path[1024];std::snprintf(path,sizeof(path),"%sframe_pacing.csv",RexSwitchLogDir());
  // The existing 1-Hz FPS worker writes one small row every ten seconds.
  // No formatting, file access or thread suspension on the ring/game thread.
  if(FILE* f=std::fopen(path,"a")){
    if(std::ftell(f)==0)std::fprintf(f,"tick_s,window_s,presents,fps,intervals,p95_bucket_ms,p99_bucket_ms,max_gap_ms,gaps_gt50,gaps_gt100,gaps_ge1000,staging_created_total,staging_reused_total,staging_returned_total,idle_KiB,pool_budget_MiB\n");
    std::fprintf(f,"%.3f,%.3f,%llu,%.3f,%llu,%u,%u,%.3f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
      double(now)/double(freq),seconds,(unsigned long long)(presents-g_report_presents),
      double(presents-g_report_presents)/seconds,(unsigned long long)frame.count,
      frame.p95_ms,frame.p99_ms,double(frame.max_us)/1000.0,
      (unsigned long long)frame.gt50,(unsigned long long)frame.gt100,(unsigned long long)frame.ge1000,
      (unsigned long long)staging.created.load(std::memory_order_relaxed),
      (unsigned long long)staging.reused.load(std::memory_order_relaxed),
      (unsigned long long)staging.returned.load(std::memory_order_relaxed),
      (unsigned long long)(staging.idle_bytes.load(std::memory_order_relaxed)/1024),
      (unsigned long long)(staging.budget_bytes.load(std::memory_order_relaxed)/(1024*1024)));
    std::fclose(f);
  }
  const auto& streams = p2::native::stream_lifetime_counters;
  u64 used=0,limit=0;
  const Result used_rc=svcGetInfo(&used,InfoType_UsedMemorySize,CUR_PROCESS_HANDLE,0);
  const Result limit_rc=svcGetInfo(&limit,InfoType_TotalMemorySize,CUR_PROCESS_HANDLE,0);
  const auto heap=mallinfo();
  // PERF pass 31: how much of each physical pool (application, applet, system, system non-secure) is
  // used while the game runs, to know whether the applet pool really has memory to spare before any
  // attempt to borrow it. Read-only: svcGetSystemInfo does not change anything.
  std::snprintf(path,sizeof(path),"%sphysical_pools.csv",RexSwitchLogDir());
  if(FILE* f=std::fopen(path,"a")){
    if(std::ftell(f)==0)std::fprintf(f,"tick_s,app_total_KiB,app_used_KiB,applet_total_KiB,applet_used_KiB,system_total_KiB,system_used_KiB,nonsecure_total_KiB,nonsecure_used_KiB,borrowed_KiB,borrowed_used_KiB,borrowed_peak_KiB,borrowed_fallbacks,borrowed_state\n");
    std::fprintf(f,"%.3f",double(now)/double(freq));
    for(u64 pool=0;pool<4;++pool){
      u64 total=0,used_pool=0;
      if(R_FAILED(svcGetSystemInfo(&total,0,INVALID_HANDLE,pool)))total=~0ull;
      if(R_FAILED(svcGetSystemInfo(&used_pool,1,INVALID_HANDLE,pool)))used_pool=~0ull;
      std::fprintf(f,",%lld,%lld",total==~0ull?-1ll:(long long)(total/1024),used_pool==~0ull?-1ll:(long long)(used_pool/1024));
    }
    u64 bsize=0,bused=0,bpeak=0,bfall=0; int bstate=0;
    p2_applet_memory_stats(&bsize,&bused,&bpeak,&bfall,&bstate);
    std::fprintf(f,",%llu,%llu,%llu,%llu,%d",(unsigned long long)(bsize/1024),(unsigned long long)(bused/1024),
                 (unsigned long long)(bpeak/1024),(unsigned long long)bfall,bstate);
    std::fprintf(f,"\n");
    std::fclose(f);
  }
  std::snprintf(path,sizeof(path),"%smemory_streaming.csv",RexSwitchLogDir());
  if(FILE* f=std::fopen(path,"a")){
    if(std::ftell(f)==0)std::fprintf(f,"tick_s,pending_jobs,ready_jobs,ready_staging_KiB,discarded_total,reaped_total,image_failures,host_heap_used_KiB,host_heap_free_KiB,process_used_KiB,process_limit_KiB,used_result,limit_result\n");
    std::fprintf(f,"%.3f,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u\n",
      double(now)/double(freq),
      (unsigned long long)streams.pending.load(std::memory_order_relaxed),
      (unsigned long long)streams.ready.load(std::memory_order_relaxed),
      (unsigned long long)(streams.ready_staging_bytes.load(std::memory_order_relaxed)/1024),
      (unsigned long long)streams.discarded.load(std::memory_order_relaxed),
      (unsigned long long)streams.reaped.load(std::memory_order_relaxed),
      (unsigned long long)streams.image_failures.load(std::memory_order_relaxed),
      (unsigned long long)(uint64_t(uint32_t(heap.uordblks))/1024),
      (unsigned long long)(uint64_t(uint32_t(heap.fordblks))/1024),
      (unsigned long long)(used/1024),(unsigned long long)(limit/1024),used_rc,limit_rc);
    std::fclose(f);
  }
  g_report_tick=now;g_report_presents=presents;
}
struct TicOverlay {
  u64 tic = 0;
  u64 presented = 0;
  double media[10] = {};
  size_t pos = 0;

  void Boot(u64 now) {
    tic = now;
    presented = g_counters[0].load(std::memory_order_relaxed);
    // Publish what is known right away: the resolution is valid from the first instant (g_resolution
    // starts at 1280x720 and the game corrects it when choosing the video mode), so the overlay's RES
    // row can show up even before the first frame.
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(0.0, 0.0, res >> 16, res & 0xFFFF, presented);
  }

  // Once per second. `with_clocks` turns off the Reverse-NX and clock sysmodule part, which is better
  // left alone during warm-up.
  void Step(u64 now, u64 freq, bool with_clocks) {
    if (now - tic < freq) {
      return;
    }
    const double seconds = double(now - tic) / double(freq);
    const u64 presented_now = g_counters[0].load(std::memory_order_relaxed);
    const double fps = seconds > 0.0 ? double(presented_now - presented) / seconds : 0.0;
    media[pos] = fps;
    pos = (pos + 1) % 10;
    double sum = 0.0;
    size_t how_many = 0;
    for (double v : media) {
      if (v > 0.0) {
        sum += v;
        ++how_many;
      }
    }
    const uint32_t res = g_resolution.load(std::memory_order_relaxed);
    rex::ui::switch_saltynx::Update(fps, how_many ? sum / double(how_many) : fps, res >> 16, res & 0xFFFF,
                                        presented_now);
    // Reverse-NX is also told that the game keeps asking for the mode (its overlay requires it to show
    // the controls) and, if the system rules, the real mode is mirrored.
    // And if requested, the clock sysmodule is asked for its docked clocks.
    if (with_clocks) {
      const bool docked_real = appletGetOperationMode() == AppletOperationMode_Console;
      const bool docked = rex::ui::switch_saltynx::BaseMode(docked_real);
      rex::ui::switch_sysclk::FollowMode(docked, docked_real);
    }
    /*
     * The memory clock is watched here too. It is outside the if above on purpose: the
     * system raises the EMC right after we request the GPU profile, that is, during
     * warm-up, which is when with_clocks is false. It is one clkrst read per second for
     * the first 20 and one every 30 after that; when we have not changed anything it
     * does not even do that.
     */
    RexSwitchApmWatch();
    WriteLightReport(now,freq);
    presented = presented_now;
    tic = now;
  }
};

#ifdef P2_NVK_AB_DIAG
constexpr size_t kDiagMaxThreads = 64;
struct DiagThreadSlot {
  std::atomic<u32> handle{0};
  u64 entry_pc = 0;
  char name[48]{};
};
DiagThreadSlot g_diag_slots[kDiagMaxThreads];
u64 g_diag_base = 0;
u64 g_diag_text_lo = 0;
u64 g_diag_text_hi = 0;

void DiagRegister(u32 h, const char* initial_name, u64 entry_pc) {
  if (!h) return;
  for (auto& s : g_diag_slots) {
    u32 expected = 0;
    if (s.handle.compare_exchange_strong(expected, h)) {
      std::memset(s.name, 0, sizeof(s.name));
      s.entry_pc = entry_pc;
      if (initial_name) {
        std::strncpy(s.name, initial_name, sizeof(s.name) - 1);
      }
      return;
    }
  }
}

void DiagUnregister(u32 h) {
  if (!h) return;
  for (auto& s : g_diag_slots) {
    u32 expected = h;
    if (s.handle.load(std::memory_order_acquire) == h) {
      s.entry_pc = 0;
      std::memset(s.name, 0, sizeof(s.name));
      s.handle.compare_exchange_strong(expected, 0);
      return;
    }
  }
}
#endif  // P2_NVK_AB_DIAG

void ReleaseFpsMain(void*) {
 const u64 freq=armGetSystemTickFreq();
 TicOverlay overlay; overlay.Boot(armGetSystemTick());
 while(true){__real_svcSleepThread(1000000000LL);overlay.Step(armGetSystemTick(),freq,true);}
}
__attribute__((constructor(102))) void StartReleaseFps() {
#ifdef P2_NVK_AB_DIAG
 g_diag_base = reinterpret_cast<u64>(_start);
 MemoryInfo mi{};
 u32 page_info = 0;
 if (R_SUCCEEDED(svcQueryMemory(&mi, &page_info, g_diag_base))) {
   g_diag_text_lo = mi.addr;
   g_diag_text_hi = mi.addr + mi.size;
 }
 DiagRegister(envGetMainThreadHandle(), "main (UI)", 0);
#endif
 if(R_SUCCEEDED(__real_threadCreate(&g_thread,ReleaseFpsMain,nullptr,nullptr,0x10000,0x3B,-2)))threadStart(&g_thread);
}
} // namespace
extern "C" {

Result __wrap_threadCreate(Thread* t, ThreadFunc entry, void* arg, void* stack_mem,
                           size_t stack_sz, int prio, int cpuid) {
  const Result rc = __real_threadCreate(t, entry, arg, stack_mem, stack_sz, prio, cpuid);
  if (R_SUCCEEDED(rc) && t) {
#ifdef P2_NVK_AB_DIAG
    DiagRegister(t->handle, nullptr, reinterpret_cast<u64>(entry));
#endif
  } else if (R_FAILED(rc)) {
    // pthread maps several distinct Horizon failures to ENOMEM. Keep the
    // original result and heap counters so allocation and mapping failures
    // can be distinguished without altering thread behavior.
    const auto heap = mallinfo();
    char path[1024];
    std::snprintf(path, sizeof(path), "%sthread_create.log", RexSwitchLogDir());
    if (FILE* f = std::fopen(path, "a")) {
      std::fprintf(f, "threadCreate result=0x%08X stack=%zu priority=%d core=%d "
                      "heap_used=%d heap_free=%d largest_tail=%d\n",
                   rc, stack_sz, prio, cpuid, heap.uordblks, heap.fordblks, heap.keepcost);
      std::fclose(f);
    }
  }
  return rc;
}

Result __wrap_threadClose(Thread* t) {
  if (t) {
#ifdef P2_NVK_AB_DIAG
    DiagUnregister(t->handle);
#endif
  }
  return __real_threadClose(t);
}

/* libnx calls that cost IPC or walk memory. See g_calls. */
Result __wrap_nvFenceWait(NvFence* f, s32 timeout_us) {
  const Result rc = __real_nvFenceWait(f, timeout_us);
  return rc;
}

Result __wrap_nvGpuChannelKickoff(NvGpuChannel* c) {
  const Result rc = __real_nvGpuChannelKickoff(c);
  return rc;
}

Result __wrap_nvMapCreate(NvMap* m, void* cpu_addr, u32 size, u32 align, NvKind kind, bool is_cpu_cacheable) {
  const Result rc = __real_nvMapCreate(m, cpu_addr, size, align, kind, is_cpu_cacheable);
  return rc;
}

Result __wrap_nvAddressSpaceAllocFixed(NvAddressSpace* a, bool sparse, u64 size, iova_t iova) {
  const Result rc = __real_nvAddressSpaceAllocFixed(a, sparse, size, iova);
  return rc;
}

Result __wrap_nvioctlNvhostAsGpu_MapBufferEx(u32 fd, u32 flags, u32 kind, u32 nvmap_handle, u32 page_size,
                                             u64 buffer_offset, u64 mapping_size, u64 input_offset, u64* offset) {
  const Result rc = __real_nvioctlNvhostAsGpu_MapBufferEx(fd, flags, kind, nvmap_handle, page_size, buffer_offset,
                                                          mapping_size, input_offset, offset);
  return rc;
}

void __wrap_armDCacheClean(void* addr, size_t size) {
  __real_armDCacheClean(addr, size);
}

/*
 * The presentation interval (masseffect_interval_swap).
 *
 * It is reapplied on every present, not when the chain is created, on purpose: the WSI sets it to 1
 * when creating the swapchain, and the chain is recreated when switching from docked to handheld.
 * With 0 nothing is touched and the swapchain mode rules (IMMEDIATE -> interval 0).
 *
 * libnx only accepts interval 0 if the NWindow has three or more buffers; the Horizon WSI always
 * configures exactly 3, so the condition holds. 2 is always accepted.
 *
 * Warning: it is 0 and must stay that way. Measured: with the current frame time, setting 2 sends
 * 22 % of the frames to 66.7 ms. It only makes sense with a median frame time below 31 ms.
 */
std::atomic<unsigned> g_interval_swap{0};

Result __wrap_nwindowQueueBuffer(NWindow* nw, s32 slot, const NvMultiFence* fence) {
  const unsigned request = g_interval_swap.load(std::memory_order_relaxed);
  if (request != 0 && nw != nullptr && nw->swap_interval != request) {
    nwindowSetSwapInterval(nw, request);
  }
  const Result rc = __real_nwindowQueueBuffer(nw, slot, fence);
  return rc;
}

Result __wrap_bqDequeueBuffer(Binder* b, bool async, u32 width, u32 height, s32 format, u32 usage, s32* buf,
                              NvMultiFence* fence) {
  const Result rc = __real_bqDequeueBuffer(b, async, width, height, format, usage, buf, fence);
  return rc;
}

void __wrap_svcSleepThread(s64 nano) {
  __real_svcSleepThread(nano);
}

/*
 * Counters: 0 = guest present, 1 = read emulated through the shadow,
 * 2 = fault resolved by an SDK handler, 3 = retry emulated through the
 * shadow, 4 = SEH. 28..32 = draws per surface width from IssueDraw
 * (1600 or more, 1280-1599, 640-1279, 256-639, under 256).
 */
// A long frame, in armGetSystemTick ticks (see WindowHitch).
void RexSwitchPerfHitch(u64 start, u64 end) {
  // Disabled in the release mode.
}

void RexSwitchPerfExclusiveCore(int core) {
  (void)core; // Profile-driven experimental affinity is disabled in release mode.
}

void RexSwitchPerfResolution(unsigned w, unsigned h) {
  g_resolution.store(((w & 0xFFFF) << 16) | (h & 0xFFFF), std::memory_order_relaxed);
}

// See g_interval_swap, next to the nwindowQueueBuffer wrapper. 0 = touch nothing (the normal case).
void RexSwitchPerfIntervalSwap(unsigned vblanks) {
  g_interval_swap.store(vblanks, std::memory_order_relaxed);
}

void RexSwitchPerfCount(unsigned id) {
  if (id != 0) return;
  if(P2LightFrameReportEnabled()){
    const u64 now=armGetSystemTick(),freq=armGetSystemTickFreq();
    const u64 prev=g_last_present_tick.exchange(now,std::memory_order_relaxed);
    if(prev && now>=prev)g_pacing.Record((now-prev)*1000000/freq);
  }
  g_counters[0].fetch_add(1, std::memory_order_relaxed);
  const uint32_t res = g_resolution.load(std::memory_order_relaxed);
  rex::ui::switch_saltynx::Beat(res >> 16, res & 0xFFFF);
}

/*
 * 5 draws, 6 scissor area of the draws (pixels), 7 queue submissions,
 * 9 resolves, 10 resolve area, 11 render target transfer calls,
 * 12 render targets transferred, 13 transfer draws, 14 textures loaded,
 * 15 shared memory bytes uploaded, 16 pipelines created, 17 physical memory
 * chunks committed on touch, 18 chunks mapped into a view on touch,
 * 21 clipped audio samples, 22 audio buffers with a peak of 0.98 or more.
 */
void RexSwitchPerfAdd(unsigned id, u64 value) {
  // Disabled in the release mode.
}

/* max counter (23 = audio mix peak in ten-thousandths; the report resets it to 0). */
void RexSwitchPerfMax(unsigned id, u64 value) {
  // Disabled in the release mode.
}

/*
 * Bits: 1 draws, 2 transfers, 4 resolves, 8 texture loads,
 * 16 presentation effect, 32 tiled dispatch.
 */
void RexSwitchPerfSceneFrame(uint32_t draws) {
  // Disabled in the release mode.
}

bool RexSwitchPerfSkip(unsigned bit) {
  return false;
}

void RexSwitchPerfSetThreadName(u32 handle, const char* name) {
#ifdef P2_NVK_AB_DIAG
  if (!handle || !name) return;
  for (auto& s : g_diag_slots) {
    if (s.handle.load(std::memory_order_acquire) == handle) {
      std::strncpy(s.name, name, sizeof(s.name) - 1);
      s.name[sizeof(s.name) - 1] = '\0';
      return;
    }
  }
#else
  (void)handle;
  (void)name;
#endif
}

#ifdef P2_NVK_AB_DIAG
size_t P2DiagCopyThreads(u32* handles, char names[][48], u64* entry_pcs, size_t cap) {
  size_t out = 0;
  for (const auto& s : g_diag_slots) {
    if (out >= cap) break;
    const u32 h = s.handle.load(std::memory_order_acquire);
    if (!h) continue;
    handles[out] = h;
    std::memcpy(names[out], s.name, 48);
    names[out][47] = '\0';
    if (entry_pcs) entry_pcs[out] = s.entry_pc;
    ++out;
  }
  return out;
}

void P2DiagGetImageRange(u64* base, u64* text_lo, u64* text_hi) {
  if (base) *base = g_diag_base;
  if (text_lo) *text_lo = g_diag_text_lo;
  if (text_hi) *text_hi = g_diag_text_hi;
}

Result P2DiagSpawnThread(Thread* t, ThreadFunc entry, void* arg, size_t stack_sz, int prio, int cpuid) {
  const Result rc = __real_threadCreate(t, entry, arg, nullptr, stack_sz, prio, cpuid);
  if (R_SUCCEEDED(rc)) {
    threadStart(t);
  }
  return rc;
}
#endif  // P2_NVK_AB_DIAG

}  // extern "C"

extern "C" void RexSwitchPerfToggleAb(void) {} // A/B diagnostic mode disabled.
