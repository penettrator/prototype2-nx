// SPDX-License-Identifier: GPL-3.0-or-later
// Pass 102: Live in-game NVK Turbo v6 A/B sweep + >60ms stutter/spike logger + counter telemetry.
// Stripped automatically when P2_NVK_AB_DIAG is not defined (final release builds).
#include "generated/default/prototype2_pch.h"
#include <rex/cvar.h>

REXCVAR_DEFINE_UINT32(p2_nvk_ab_period_s, 0, "Prototype2",
                      "NVK driver live A/B ablation period in seconds (0=off)");
REXCVAR_DEFINE_UINT32(p2_nvk_ab_mode, 0, "Prototype2",
                      "0=bracketed ablation sweep, 1=telemetry+clocks+spikes only without toggling flags");
REXCVAR_DEFINE_UINT32(p2_cpu_stack_profile_s, 0, "Prototype2",
                      "One-shot CPU call-stack profile window duration in seconds (0=off)");
REXCVAR_DEFINE_UINT32(p2_cpu_stack_profile_delay_s, 75, "Prototype2",
                      "Seconds after first presented frame before CPU stack sampling starts");

#if defined(__SWITCH__) && defined(P2_NVK_AB_DIAG)
#include <rex/logging.h>
#include <algorithm>
#include <atomic>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <vector>
#include <switch.h>

extern "C" {
const char* RexSwitchLogDir(void);
size_t P2DiagCopyThreads(u32* handles, char names[][48], u64* entry_pcs, size_t cap);
void P2DiagGetImageRange(u64* base, u64* text_lo, u64* text_hi);
Result P2DiagSpawnThread(Thread* t, ThreadFunc entry, void* arg, size_t stack_sz, int prio, int cpuid);
}  // extern "C"

extern "C" {
struct p2_nvk_set4_counts {
  uint64_t bindings_difference;
  uint64_t complete_bindings;
  uint64_t writes_root;
  uint64_t dwords_root;
  uint64_t cbufs_dirty;
  uint64_t cbufs_saved;
  uint64_t draws;
  uint64_t checks;
  uint64_t differences;
};

struct p2_nvk_set4 {
  int32_t version;
  int32_t request;
  int32_t environment;
  int32_t off;
  p2_nvk_set4_counts total;
};

struct p2_nvk_sw_part_total {
  uint64_t times;
  uint64_t ticks;
};

struct p2_nvk_sw_improvement_state {
  int32_t request;
  int32_t off;
  uint64_t uses;
  uint64_t validated;
  uint64_t differences;
  uint64_t no_check;
};

struct p2_nvk_switch_draw {
  int32_t version;
  int32_t measure;
  int32_t measure_failures;
  int32_t environment;
  uint64_t ticks_per_second;
  p2_nvk_sw_part_total parts[16];
  uint64_t counts[13];
  p2_nvk_sw_improvement_state improvements[5];
};

extern __attribute__((weak)) p2_nvk_set4 nvk_switch_set4;
extern __attribute__((weak)) p2_nvk_switch_draw nvk_switch_draw;

extern __attribute__((weak)) int p2_nvk_fast_desc_cbuf;
extern __attribute__((weak)) uint64_t p2_nvk_fast_desc_stats[8];
extern __attribute__((weak)) int p2_nvk_fast_pipe_state;
extern __attribute__((weak)) uint64_t p2_nvk_fast_pipe_stats[6];
extern __attribute__((weak)) int p2_nvk_fast_shader_flush;
extern __attribute__((weak)) uint64_t p2_nvk_fast_shader_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_fence_poll;
extern __attribute__((weak)) uint64_t p2_nvk_fast_fence_stats[5];
extern __attribute__((weak)) int p2_nvk_fast_draw_path;
extern __attribute__((weak)) uint64_t p2_nvk_fast_draw_stats[3];
extern __attribute__((weak)) int p2_nvk_fast_submit;
extern __attribute__((weak)) uint64_t p2_nvk_fast_submit_stats[6];
extern __attribute__((weak)) int p2_nvk_fast_barriers;
extern __attribute__((weak)) uint64_t p2_nvk_fast_barriers_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_root_desc;
extern __attribute__((weak)) uint64_t p2_nvk_fast_root_stats[5];
extern __attribute__((weak)) int p2_nvk_fast_dyn_hw;
extern __attribute__((weak)) uint64_t p2_nvk_fast_dyn_hw_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_zcull;
extern __attribute__((weak)) uint64_t p2_nvk_fast_zcull_stats[2];
extern __attribute__((weak)) int p2_nvk_fast_pipe_push;
extern __attribute__((weak)) uint64_t p2_nvk_fast_pipe_push_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_desc_update;
extern __attribute__((weak)) uint64_t p2_nvk_fast_desc_update_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_cmd_reset;
extern __attribute__((weak)) uint64_t p2_nvk_fast_cmd_reset_stats[3];
extern __attribute__((weak)) int p2_nvk_fast_bind_pipeline;
extern __attribute__((weak)) uint64_t p2_nvk_fast_bind_pipeline_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_draw_direct;
extern __attribute__((weak)) uint64_t p2_nvk_fast_draw_direct_stats[8];
extern __attribute__((weak)) int p2_nvk_fast_cbuf_xgroup;
extern __attribute__((weak)) uint64_t p2_nvk_fast_cbuf_xgroup_stats[6];
extern __attribute__((weak)) int p2_nvk_fast_barrier_direct;
extern __attribute__((weak)) uint64_t p2_nvk_fast_barrier_direct_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_sync_lockless;
extern __attribute__((weak)) uint64_t p2_nvk_fast_sync_lockless_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_desc_pool;
extern __attribute__((weak)) uint64_t p2_nvk_fast_desc_pool_stats[4];
extern __attribute__((weak)) int p2_nvk_fast_draw_v6;
extern __attribute__((weak)) uint64_t p2_nvk_fast_draw_v6_stats[8];
extern __attribute__((weak)) int p2_nvk_fast_dyn_hw_v3;
extern __attribute__((weak)) uint64_t p2_nvk_fast_dyn_hw_v3_stats[6];
}  // extern "C"

namespace {

struct NvkStatsSnapshot {
  uint64_t desc_binds = 0, desc_clean = 0, desc_rebound = 0;
  uint64_t pipe_hits = 0, pipe_misses = 0;
  uint64_t sh_hits = 0, sh_misses = 0;
  uint64_t fence_cached = 0, fence_ok = 0, fence_pend = 0, fence_fb = 0;
  uint64_t draw_clean = 0, draw_fast = 0;
  uint64_t sub_stack = 0, sub_defer = 0, sub_flush = 0;
  uint64_t bar_psb = 0, bar_wfi_elid = 0, bar_flush_elid = 0;
  uint64_t root_def = 0, root_cb0 = 0;
  uint64_t dynhw_skip = 0, dynhw_ct1 = 0;
  uint64_t zcull_pl = 0, zcull_ce = 0;
  uint64_t pipepush_hits = 0, pipepush_miss = 0, pipepush_dw = 0, pipepush_ovf = 0;
  uint64_t descupd_calls = 0, descupd_writes = 0, descupd_saved = 0;
  uint64_t cmdrst_calls = 0, cmdrst_cs_skip = 0;
  uint64_t bp_hits = 0, bp_fast = 0;
  uint64_t dd_direct = 0, dd_fb = 0, dd_vb_skip = 0, dd_ib_skip = 0;
  uint64_t xg_elid = 0, xg_pc_skip = 0;
  uint64_t bd_fast = 0, bd_fb = 0;
  uint64_t sl_ok = 0, sl_pend = 0;
  uint64_t dp_fast_alloc = 0, dp_ubo_in = 0;
  uint64_t v6_dd = 0, v6_ddi = 0, v6_pskip = 0, v6_pemit = 0, v6_vbh = 0, v6_ibh = 0;
  uint64_t v3_vas = 0, v3_vae = 0, v3_vbs = 0, v3_cbs = 0, v3_cbe = 0;
  uint64_t set4_draws = 0;
  int32_t set4_fast_off = 0;
  uint64_t set4_fast_diff = 0;
  int32_t set4_off = 0;
  uint64_t set4_diff = 0;
};

struct FrameTinySnapshot {
  uint64_t draws = 0;
  uint64_t v6_d = 0, v6_ps = 0;
  uint64_t v3_vs = 0, v3_cs = 0;
  uint64_t pipe_h = 0, pipe_m = 0;
  uint64_t fence_p = 0, sub_f = 0;
  uint64_t bar_wfi = 0, set4_diff = 0;
};

inline uint64_t ReadU64(const uint64_t* base, size_t idx) {
  if (base == nullptr) return 0;
  return __atomic_load_n(&base[idx], __ATOMIC_RELAXED);
}

inline void StoreFlag(int* ptr, int val) {
  if (ptr != nullptr) __atomic_store_n(ptr, val, __ATOMIC_RELAXED);
}

inline void ForceUnsafeFlagsOff() {
  // Always keep p2_nvk_fast_pipe_push=0, p2_nvk_fast_draw_direct=0, p2_nvk_fast_draw_v6=0.
  StoreFlag(&p2_nvk_fast_pipe_push, 0);
  StoreFlag(&p2_nvk_fast_draw_direct, 0);
  StoreFlag(&p2_nvk_fast_draw_v6, 0);
}

FrameTinySnapshot CaptureTiny() {
  FrameTinySnapshot t{};
  if (&nvk_switch_set4 != nullptr) {
    t.draws = __atomic_load_n(&nvk_switch_set4.total.draws, __ATOMIC_RELAXED);
    t.set4_diff = __atomic_load_n(&nvk_switch_set4.total.differences, __ATOMIC_RELAXED);
  }
  t.v6_d = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 0) + ReadU64(&p2_nvk_fast_draw_v6_stats[0], 1);
  t.v6_ps = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 2);
  t.v3_vs = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 0);
  t.v3_cs = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 4);
  t.pipe_h = ReadU64(&p2_nvk_fast_pipe_stats[0], 0);
  t.pipe_m = ReadU64(&p2_nvk_fast_pipe_stats[0], 4);
  t.fence_p = ReadU64(&p2_nvk_fast_fence_stats[0], 2) + ReadU64(&p2_nvk_fast_sync_lockless_stats[0], 3);
  t.sub_f = ReadU64(&p2_nvk_fast_submit_stats[0], 3);
  t.bar_wfi = ReadU64(&p2_nvk_fast_barrier_direct_stats[0], 2);
  return t;
}

NvkStatsSnapshot CaptureSnapshot() {
  NvkStatsSnapshot s{};
  s.desc_binds = ReadU64(&p2_nvk_fast_desc_stats[0], 0);
  s.desc_clean = ReadU64(&p2_nvk_fast_desc_stats[0], 3);
  s.desc_rebound = ReadU64(&p2_nvk_fast_desc_stats[0], 4);
  s.pipe_hits = ReadU64(&p2_nvk_fast_pipe_stats[0], 0);
  s.pipe_misses = ReadU64(&p2_nvk_fast_pipe_stats[0], 4);
  s.sh_hits = ReadU64(&p2_nvk_fast_shader_stats[0], 0);
  s.sh_misses = ReadU64(&p2_nvk_fast_shader_stats[0], 1);
  s.fence_cached = ReadU64(&p2_nvk_fast_fence_stats[0], 0);
  s.fence_ok = ReadU64(&p2_nvk_fast_fence_stats[0], 1);
  s.fence_pend = ReadU64(&p2_nvk_fast_fence_stats[0], 2);
  s.fence_fb = ReadU64(&p2_nvk_fast_fence_stats[0], 3);
  s.draw_clean = ReadU64(&p2_nvk_fast_draw_stats[0], 0);
  s.draw_fast = ReadU64(&p2_nvk_fast_draw_stats[0], 1);
  s.sub_stack = ReadU64(&p2_nvk_fast_submit_stats[0], 0);
  s.sub_defer = ReadU64(&p2_nvk_fast_submit_stats[0], 2);
  s.sub_flush = ReadU64(&p2_nvk_fast_submit_stats[0], 3);
  s.bar_psb = ReadU64(&p2_nvk_fast_barriers_stats[0], 0);
  s.bar_wfi_elid = ReadU64(&p2_nvk_fast_barriers_stats[0], 1);
  s.bar_flush_elid = ReadU64(&p2_nvk_fast_barriers_stats[0], 2);
  s.root_def = ReadU64(&p2_nvk_fast_root_stats[0], 0);
  s.root_cb0 = ReadU64(&p2_nvk_fast_root_stats[0], 1);
  s.dynhw_skip = ReadU64(&p2_nvk_fast_dyn_hw_stats[0], 1);
  s.dynhw_ct1 = ReadU64(&p2_nvk_fast_dyn_hw_stats[0], 2);
  s.zcull_pl = ReadU64(&p2_nvk_fast_zcull_stats[0], 0);
  s.zcull_ce = ReadU64(&p2_nvk_fast_zcull_stats[0], 1);
  s.pipepush_hits = ReadU64(&p2_nvk_fast_pipe_push_stats[0], 0);
  s.pipepush_miss = ReadU64(&p2_nvk_fast_pipe_push_stats[0], 1);
  s.pipepush_dw = ReadU64(&p2_nvk_fast_pipe_push_stats[0], 2);
  s.pipepush_ovf = ReadU64(&p2_nvk_fast_pipe_push_stats[0], 3);
  s.descupd_calls = ReadU64(&p2_nvk_fast_desc_update_stats[0], 0);
  s.descupd_writes = ReadU64(&p2_nvk_fast_desc_update_stats[0], 1);
  s.descupd_saved = ReadU64(&p2_nvk_fast_desc_update_stats[0], 2);
  s.cmdrst_calls = ReadU64(&p2_nvk_fast_cmd_reset_stats[0], 0);
  s.cmdrst_cs_skip = ReadU64(&p2_nvk_fast_cmd_reset_stats[0], 1);
  s.bp_hits = ReadU64(&p2_nvk_fast_bind_pipeline_stats[0], 0);
  s.bp_fast = ReadU64(&p2_nvk_fast_bind_pipeline_stats[0], 1);
  s.dd_direct = ReadU64(&p2_nvk_fast_draw_direct_stats[0], 0);
  s.dd_fb = ReadU64(&p2_nvk_fast_draw_direct_stats[0], 1);
  s.dd_vb_skip = ReadU64(&p2_nvk_fast_draw_direct_stats[0], 2);
  s.dd_ib_skip = ReadU64(&p2_nvk_fast_draw_direct_stats[0], 3);
  s.xg_elid = ReadU64(&p2_nvk_fast_cbuf_xgroup_stats[0], 0);
  s.xg_pc_skip = ReadU64(&p2_nvk_fast_cbuf_xgroup_stats[0], 2);
  s.bd_fast = ReadU64(&p2_nvk_fast_barrier_direct_stats[0], 0);
  s.bd_fb = ReadU64(&p2_nvk_fast_barrier_direct_stats[0], 1);
  s.sl_ok = ReadU64(&p2_nvk_fast_sync_lockless_stats[0], 2);
  s.sl_pend = ReadU64(&p2_nvk_fast_sync_lockless_stats[0], 3);
  s.dp_fast_alloc = ReadU64(&p2_nvk_fast_desc_pool_stats[0], 0);
  s.dp_ubo_in = ReadU64(&p2_nvk_fast_desc_pool_stats[0], 1);
  s.v6_dd = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 0);
  s.v6_ddi = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 1);
  s.v6_pskip = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 2);
  s.v6_pemit = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 3);
  s.v6_vbh = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 4);
  s.v6_ibh = ReadU64(&p2_nvk_fast_draw_v6_stats[0], 6);
  s.v3_vas = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 0);
  s.v3_vae = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 1);
  s.v3_vbs = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 2);
  s.v3_cbs = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 4);
  s.v3_cbe = ReadU64(&p2_nvk_fast_dyn_hw_v3_stats[0], 5);
  if (&nvk_switch_draw != nullptr) {
    s.set4_fast_off = __atomic_load_n(&nvk_switch_draw.improvements[3].off, __ATOMIC_RELAXED);
    s.set4_fast_diff = __atomic_load_n(&nvk_switch_draw.improvements[3].differences, __ATOMIC_RELAXED);
  }
  if (&nvk_switch_set4 != nullptr) {
    s.set4_draws = __atomic_load_n(&nvk_switch_set4.total.draws, __ATOMIC_RELAXED);
    s.set4_off = __atomic_load_n(&nvk_switch_set4.off, __ATOMIC_RELAXED);
    s.set4_diff = __atomic_load_n(&nvk_switch_set4.total.differences, __ATOMIC_RELAXED);
  }
  return s;
}

NvkStatsSnapshot DiffSnapshot(const NvkStatsSnapshot& a, const NvkStatsSnapshot& b) {
  NvkStatsSnapshot d{};
  d.desc_binds = b.desc_binds - a.desc_binds;
  d.desc_clean = b.desc_clean - a.desc_clean;
  d.desc_rebound = b.desc_rebound - a.desc_rebound;
  d.pipe_hits = b.pipe_hits - a.pipe_hits;
  d.pipe_misses = b.pipe_misses - a.pipe_misses;
  d.sh_hits = b.sh_hits - a.sh_hits;
  d.sh_misses = b.sh_misses - a.sh_misses;
  d.fence_cached = b.fence_cached - a.fence_cached;
  d.fence_ok = b.fence_ok - a.fence_ok;
  d.fence_pend = b.fence_pend - a.fence_pend;
  d.fence_fb = b.fence_fb - a.fence_fb;
  d.draw_clean = b.draw_clean - a.draw_clean;
  d.draw_fast = b.draw_fast - a.draw_fast;
  d.sub_stack = b.sub_stack - a.sub_stack;
  d.sub_defer = b.sub_defer - a.sub_defer;
  d.sub_flush = b.sub_flush - a.sub_flush;
  d.bar_psb = b.bar_psb - a.bar_psb;
  d.bar_wfi_elid = b.bar_wfi_elid - a.bar_wfi_elid;
  d.bar_flush_elid = b.bar_flush_elid - a.bar_flush_elid;
  d.root_def = b.root_def - a.root_def;
  d.root_cb0 = b.root_cb0 - a.root_cb0;
  d.dynhw_skip = b.dynhw_skip - a.dynhw_skip;
  d.dynhw_ct1 = b.dynhw_ct1 - a.dynhw_ct1;
  d.zcull_pl = b.zcull_pl - a.zcull_pl;
  d.zcull_ce = b.zcull_ce - a.zcull_ce;
  d.pipepush_hits = b.pipepush_hits - a.pipepush_hits;
  d.pipepush_miss = b.pipepush_miss - a.pipepush_miss;
  d.pipepush_dw = b.pipepush_dw - a.pipepush_dw;
  d.pipepush_ovf = b.pipepush_ovf - a.pipepush_ovf;
  d.descupd_calls = b.descupd_calls - a.descupd_calls;
  d.descupd_writes = b.descupd_writes - a.descupd_writes;
  d.descupd_saved = b.descupd_saved - a.descupd_saved;
  d.cmdrst_calls = b.cmdrst_calls - a.cmdrst_calls;
  d.cmdrst_cs_skip = b.cmdrst_cs_skip - a.cmdrst_cs_skip;
  d.bp_hits = b.bp_hits - a.bp_hits;
  d.bp_fast = b.bp_fast - a.bp_fast;
  d.dd_direct = b.dd_direct - a.dd_direct;
  d.dd_fb = b.dd_fb - a.dd_fb;
  d.dd_vb_skip = b.dd_vb_skip - a.dd_vb_skip;
  d.dd_ib_skip = b.dd_ib_skip - a.dd_ib_skip;
  d.xg_elid = b.xg_elid - a.xg_elid;
  d.xg_pc_skip = b.xg_pc_skip - a.xg_pc_skip;
  d.bd_fast = b.bd_fast - a.bd_fast;
  d.bd_fb = b.bd_fb - a.bd_fb;
  d.sl_ok = b.sl_ok - a.sl_ok;
  d.sl_pend = b.sl_pend - a.sl_pend;
  d.dp_fast_alloc = b.dp_fast_alloc - a.dp_fast_alloc;
  d.dp_ubo_in = b.dp_ubo_in - a.dp_ubo_in;
  d.v6_dd = b.v6_dd - a.v6_dd;
  d.v6_ddi = b.v6_ddi - a.v6_ddi;
  d.v6_pskip = b.v6_pskip - a.v6_pskip;
  d.v6_pemit = b.v6_pemit - a.v6_pemit;
  d.v6_vbh = b.v6_vbh - a.v6_vbh;
  d.v6_ibh = b.v6_ibh - a.v6_ibh;
  d.v3_vas = b.v3_vas - a.v3_vas;
  d.v3_vae = b.v3_vae - a.v3_vae;
  d.v3_vbs = b.v3_vbs - a.v3_vbs;
  d.v3_cbs = b.v3_cbs - a.v3_cbs;
  d.v3_cbe = b.v3_cbe - a.v3_cbe;
  d.set4_draws = b.set4_draws - a.set4_draws;
  d.set4_fast_off = b.set4_fast_off;
  d.set4_fast_diff = b.set4_fast_diff;
  d.set4_off = b.set4_off;
  d.set4_diff = b.set4_diff;
  return d;
}

const char* const kPhaseNames[16] = {
    "ALL_ON",          "ALL_OFF",       "ALL_ON",        "NO_V6",
    "ALL_ON",          "NO_DYN_HW_V3",  "ALL_ON",        "NO_V5",
    "ALL_ON",          "NO_BIND_PIPE",  "ALL_ON",        "NO_DYN_HW",
    "ALL_ON",          "NO_CBUF_XGROUP","ALL_ON",        "NO_BARR_SYNC",
};

void ApplyPhaseFlags(uint32_t phase_idx) {
  int desc_cbuf = 1, pipe_state = 1, shader_flush = 1, fence_poll = 1, draw_path = 1;
  int submit = 1, barriers = 1, root_desc = 1, dyn_hw = 1;
  int pipe_push = 0, desc_update = 1, cmd_reset = 1;
  int bind_pipe = 1, draw_direct = 0, cbuf_xgroup = 1;
  int barrier_direct = 1, sync_lockless = 1, desc_pool = 1;
  int draw_v6 = 0, dyn_hw_v3 = 1;

  switch (phase_idx & 15u) {
    case 1:  // ALL_OFF
      desc_cbuf = pipe_state = shader_flush = fence_poll = draw_path = 0;
      submit = barriers = root_desc = dyn_hw = 0;
      desc_update = cmd_reset = 0;
      bind_pipe = cbuf_xgroup = 0;
      barrier_direct = sync_lockless = desc_pool = 0;
      draw_v6 = dyn_hw_v3 = 0;
      break;
    case 3:  // NO_DRAW_V6
      draw_v6 = 0;
      break;
    case 5:  // NO_DYN_HW_V3
      dyn_hw_v3 = 0;
      break;
    case 7:  // NO_V5
      bind_pipe = cbuf_xgroup = 0;
      barrier_direct = sync_lockless = desc_pool = 0;
      break;
    case 9:  // NO_BIND_PIPE
      bind_pipe = 0;
      break;
    case 11:  // NO_DYN_HW
      dyn_hw = 0;
      dyn_hw_v3 = 0;
      break;
    case 13:  // NO_CBUF_XGROUP
      cbuf_xgroup = 0;
      break;
    case 15:  // NO_BARR_SYNC
      barrier_direct = sync_lockless = 0;
      break;
    default:  // Even slots: ALL_ON (with pipe_push=0, draw_direct=0)
      break;
  }

  StoreFlag(&p2_nvk_fast_desc_cbuf, desc_cbuf);
  if (&nvk_switch_draw != nullptr) {
    __atomic_store_n(&nvk_switch_draw.improvements[3].request, desc_cbuf, __ATOMIC_RELAXED);
  }
  StoreFlag(&p2_nvk_fast_pipe_state, pipe_state);
  StoreFlag(&p2_nvk_fast_shader_flush, shader_flush);
  StoreFlag(&p2_nvk_fast_fence_poll, fence_poll);
  StoreFlag(&p2_nvk_fast_draw_path, draw_path);
  StoreFlag(&p2_nvk_fast_submit, submit);
  StoreFlag(&p2_nvk_fast_barriers, barriers);
  StoreFlag(&p2_nvk_fast_root_desc, root_desc);
  StoreFlag(&p2_nvk_fast_dyn_hw, dyn_hw);
  StoreFlag(&p2_nvk_fast_pipe_push, pipe_push);
  StoreFlag(&p2_nvk_fast_desc_update, desc_update);
  StoreFlag(&p2_nvk_fast_cmd_reset, cmd_reset);
  StoreFlag(&p2_nvk_fast_bind_pipeline, bind_pipe);
  StoreFlag(&p2_nvk_fast_draw_direct, draw_direct);
  StoreFlag(&p2_nvk_fast_cbuf_xgroup, cbuf_xgroup);
  StoreFlag(&p2_nvk_fast_barrier_direct, barrier_direct);
  StoreFlag(&p2_nvk_fast_sync_lockless, sync_lockless);
  StoreFlag(&p2_nvk_fast_desc_pool, desc_pool);
  StoreFlag(&p2_nvk_fast_draw_v6, draw_v6);
  StoreFlag(&p2_nvk_fast_dyn_hw_v3, dyn_hw_v3);
}

struct ClocksMHz {
  uint32_t cpu = 0, gpu = 0, emc = 0, op_mode = 0;
};

ClocksMHz ReadClocksMHz() {
  ClocksMHz c{};
  c.op_mode = static_cast<uint32_t>(appletGetOperationMode());
  uint32_t cpu_hz = 0, gpu_hz = 0, emc_hz = 0;
  if (R_SUCCEEDED(clkrstInitialize())) {
    ClkrstSession sess{};
    if (R_SUCCEEDED(clkrstOpenSession(&sess, PcvModuleId_CpuBus, 3))) {
      clkrstGetClockRate(&sess, &cpu_hz);
      clkrstCloseSession(&sess);
    }
    if (R_SUCCEEDED(clkrstOpenSession(&sess, PcvModuleId_GPU, 3))) {
      clkrstGetClockRate(&sess, &gpu_hz);
      clkrstCloseSession(&sess);
    }
    if (R_SUCCEEDED(clkrstOpenSession(&sess, PcvModuleId_EMC, 3))) {
      clkrstGetClockRate(&sess, &emc_hz);
      clkrstCloseSession(&sess);
    }
    clkrstExit();
  } else if (R_SUCCEEDED(pcvInitialize())) {
    pcvGetClockRate(PcvModule_CpuBus, &cpu_hz);
    pcvGetClockRate(PcvModule_GPU, &gpu_hz);
    pcvGetClockRate(PcvModule_EMC, &emc_hz);
    pcvExit();
  }
  c.cpu = cpu_hz / 1000000u;
  c.gpu = gpu_hz / 1000000u;
  c.emc = emc_hz / 1000000u;
  return c;
}

double ReadUsedMemMiB() {
  u64 used = 0;
  if (R_SUCCEEDED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0))) {
    return double(used) / (1024.0 * 1024.0);
  }
  return 0.0;
}

FILE* OpenAbCsv() {
  static FILE* f = nullptr;
  if (f != nullptr) return f;
  mkdir("sdmc:/switch", 0777);
  mkdir("sdmc:/switch/Prototype2", 0777);
  mkdir("sdmc:/switch/Prototype2/logs", 0777);
  mkdir("sdmc:/switch/Prototype2/logs/rex", 0777);
  const char* path = "sdmc:/switch/Prototype2/logs/rex/nvk_ab_v6b.csv";
  struct stat st{};
  const bool need_hdr = (stat(path, &st) != 0 || st.st_size == 0);
  f = std::fopen(path, "a");
  if (f != nullptr && need_hdr) {
    std::fprintf(
        f,
        "tick_s,window_s,phase_idx,phase_name,frames,fps,avg_ms,p95_ms,max_ms,gt50,gt100,"
        "cpu_mhz,gpu_mhz,emc_mhz,op_mode,"
        "desc_binds,desc_clean,desc_rebound,pipe_hits,pipe_misses,sh_hits,sh_misses,"
        "fence_cached,fence_ok,fence_pend,fence_fb,draw_clean,draw_fast,"
        "sub_stack,sub_defer,sub_flush,bar_psb,bar_wfi_elid,bar_flush_elid,"
        "root_def,root_cb0,dynhw_skip,dynhw_ct1,zcull_pl,zcull_ce,"
        "pipepush_hits,pipepush_miss,pipepush_dw,pipepush_ovf,"
        "descupd_calls,descupd_writes,descupd_saved,cmdrst_calls,cmdrst_cs_skip,"
        "set4_fast_off,set4_fast_diff,set4_off,set4_diff,"
        "bp_hits,bp_fast,dd_direct,dd_fb,dd_vb_skip,dd_ib_skip,xg_elid,xg_pc_skip,"
        "bd_fast,bd_fb,sl_ok,sl_pend,dp_fast_alloc,dp_ubo_in,"
        "v6_dd,v6_ddi,v6_pskip,v6_pemit,v6_vbh,v6_ibh,"
        "v3_vas,v3_vae,v3_vbs,v3_cbs,v3_cbe,rss_mib\n");
    std::fflush(f);
  }
  return f;
}

FILE* OpenSpikeLog() {
  static FILE* f = nullptr;
  if (f != nullptr) return f;
  mkdir("sdmc:/switch", 0777);
  mkdir("sdmc:/switch/Prototype2", 0777);
  mkdir("sdmc:/switch/Prototype2/logs", 0777);
  mkdir("sdmc:/switch/Prototype2/logs/rex", 0777);
  const char* path = "sdmc:/switch/Prototype2/logs/rex/nvk_spikes_v6b.log";
  struct stat st{};
  const bool need_hdr = (stat(path, &st) != 0 || st.st_size == 0);
  f = std::fopen(path, "a");
  if (f != nullptr && need_hdr) {
    std::fprintf(f, "# Prototype2 NVK Turbo v6b >=120ms buffered frame spike log (max 64 entries/run)\n");
    std::fflush(f);
  }
  return f;
}

struct BufferedSpike {
  double tick_s = 0.0;
  float dt_ms = 0.0f;
  uint32_t frame = 0;
  uint32_t phase_idx = 0;
  bool telem_only = true;
  uint64_t draws = 0, v6_d = 0, v6_ps = 0, v3_vs = 0, v3_cs = 0;
  uint64_t pipe_h = 0, pipe_m = 0, fence_p = 0, sub_f = 0, bar_wfi = 0, set4_diff = 0;
};

struct AbState {
  bool initialized = false;
  bool settling = true;
  uint32_t phase_idx = 0;
  uint32_t settle_left = 8;
  uint32_t total_frames = 0;
  uint32_t spike_logs = 0;
  uint32_t spike_buf_count = 0;
  BufferedSpike spike_buf[64] = {};
  uint64_t freq = 19200000ull;
  uint64_t prev_tick = 0;
  uint64_t win_start_tick = 0;
  NvkStatsSnapshot snap_start{};
  FrameTinySnapshot tiny_prev{};
  uint32_t frames = 0;
  uint32_t gt50 = 0;
  uint32_t gt100 = 0;
  double sum_ms = 0.0;
  float max_ms = 0.0f;
  float frame_ms[1024] = {};
};

AbState g_ab{};
std::atomic<bool> g_in_call{false};
std::atomic<bool> g_cpu_prof_started{false};
Thread g_cpu_prof_thread{};

constexpr size_t kProfMaxThreads = 64;
constexpr size_t kProfFrames = 10;
constexpr size_t kProfMaxSamples = 8192;

struct CpuStackSample {
  u64 pc = 0;
  u64 lr = 0;
  u64 frames[kProfFrames] = {};
  u16 slot = 0;
};

struct AddrCount {
  u64 addr = 0;
  uint32_t n = 0;
};

inline bool ProfInText(u64 addr, u64 text_lo, u64 text_hi) {
  return addr >= text_lo && addr < text_hi;
}

bool ProfAfterSvc(u64 pc, u64 text_lo, u64 text_hi) {
  if (!ProfInText(pc, text_lo, text_hi) || pc < text_lo + 4) return false;
  auto is_svc = [](u32 insn) { return (insn & 0xFFE0001Fu) == 0xD4000001u; };
  return is_svc(*reinterpret_cast<const u32*>(pc - 4)) ||
         (ProfInText(pc + 4, text_lo, text_hi) && is_svc(*reinterpret_cast<const u32*>(pc)));
}

void ProfPrintAddr(FILE* f, u64 addr, u64 base, u64 text_lo, u64 text_hi) {
  if (ProfInText(addr, text_lo, text_hi)) {
    std::fprintf(f, "image+0x%" PRIx64, addr - base);
  } else {
    std::fprintf(f, "0x%016" PRIx64, addr);
  }
}

std::vector<AddrCount> ProfHistogram(std::vector<u64>& addrs) {
  std::sort(addrs.begin(), addrs.end());
  std::vector<AddrCount> out;
  for (u64 a : addrs) {
    if (out.empty() || out.back().addr != a) {
      out.push_back({a, 1});
    } else {
      ++out.back().n;
    }
  }
  std::sort(out.begin(), out.end(), [](const AddrCount& x, const AddrCount& y) { return x.n > y.n; });
  return out;
}

void CpuStackProfilerMain(void*) {
  const uint32_t duration_s = std::min(REXCVAR_GET(p2_cpu_stack_profile_s), 60u);
  const uint32_t delay_s = std::min(REXCVAR_GET(p2_cpu_stack_profile_delay_s), 600u);
  if (duration_s == 0) return;

  const u64 freq = armGetSystemTickFreq() ? armGetSystemTickFreq() : 19200000ull;
  for (uint32_t waited_ms = 0; waited_ms < delay_s * 1000u; waited_ms += 500u) {
    svcSleepThread(500'000'000LL);
  }

  u64 base = 0, text_lo = 0, text_hi = 0;
  P2DiagGetImageRange(&base, &text_lo, &text_hi);

  u32 handles[kProfMaxThreads] = {};
  char names[kProfMaxThreads][48] = {};
  u64 entry_pcs[kProfMaxThreads] = {};
  const size_t n_threads = P2DiagCopyThreads(handles, names, entry_pcs, kProfMaxThreads);
  if (n_threads == 0) return;

  const Thread* self_thr = threadGetSelf();
  const u32 self_h = self_thr ? self_thr->handle : 0;

  u64 ticks0[kProfMaxThreads] = {};
  bool alive0[kProfMaxThreads] = {};
  const u64 t0 = armGetSystemTick();
  for (size_t i = 0; i < n_threads; ++i) {
    if (!handles[i] || handles[i] == self_h) continue;
    alive0[i] = R_SUCCEEDED(svcGetInfo(&ticks0[i], InfoType_ThreadTickCount, handles[i], UINT64_MAX));
  }

  std::vector<CpuStackSample> samples;
  samples.reserve(2048);
  const u64 dur_ticks = uint64_t(duration_s) * freq;
  size_t rr = 0;
  while ((armGetSystemTick() - t0) < dur_ticks && samples.size() < kProfMaxSamples) {
    svcSleepThread(2'000'000LL);
    for (size_t tries = 0; tries < n_threads; ++tries) {
      const size_t idx = rr;
      rr = (rr + 1) % n_threads;
      const u32 h = handles[idx];
      if (!h || h == self_h || !alive0[idx]) continue;
      if (R_FAILED(svcSetThreadActivity(h, ThreadActivity_Paused))) continue;
      ThreadContext ctx{};
      const Result rc = svcGetThreadContext3(&ctx, h);
      if (R_SUCCEEDED(rc)) {
        CpuStackSample s{};
        s.pc = ctx.pc.x;
        s.lr = ctx.lr;
        s.slot = static_cast<u16>(idx);
        s.frames[0] = ctx.pc.x;
        s.frames[1] = ctx.lr;
        MemoryInfo smi{};
        u32 spi = 0;
        if (R_SUCCEEDED(svcQueryMemory(&smi, &spi, ctx.sp)) && (smi.perm & Perm_R)) {
          const u64 lo = smi.addr, hi = smi.addr + smi.size;
          u64 fp = ctx.fp;
          for (size_t k = 2; k < kProfFrames && fp >= lo && fp + 16 <= hi && (fp & 7) == 0; ++k) {
            s.frames[k] = reinterpret_cast<const u64*>(fp)[1];
            const u64 next = reinterpret_cast<const u64*>(fp)[0];
            if (next <= fp) break;
            fp = next;
          }
        }
        samples.push_back(s);
      }
      svcSetThreadActivity(h, ThreadActivity_Runnable);
      break;
    }
  }

  const u64 t1 = armGetSystemTick();
  const u64 elapsed_ticks = (t1 > t0) ? (t1 - t0) : 1;
  double thread_cpu[kProfMaxThreads] = {};
  double total_cpu = 0.0;
  for (size_t i = 0; i < n_threads; ++i) {
    if (!alive0[i]) continue;
    u64 ticks1 = 0;
    if (R_SUCCEEDED(svcGetInfo(&ticks1, InfoType_ThreadTickCount, handles[i], UINT64_MAX)) &&
        ticks1 >= ticks0[i]) {
      thread_cpu[i] = double(ticks1 - ticks0[i]) * 100.0 / double(elapsed_ticks);
      total_cpu += thread_cpu[i];
    }
  }

  std::vector<size_t> order;
  order.reserve(n_threads);
  std::vector<size_t> thr_sample_cnt(n_threads, 0);
  for (const auto& s : samples) {
    if (s.slot < n_threads) ++thr_sample_cnt[s.slot];
  }
  for (size_t i = 0; i < n_threads; ++i) order.push_back(i);
  std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
    return thread_cpu[a] > thread_cpu[b];
  });

  char out_path[1024];
  std::snprintf(out_path, sizeof(out_path), "%scpu_stack_profile.log", RexSwitchLogDir());
  if (FILE* f = std::fopen(out_path, "w")) {
    std::fprintf(f,
                 "# CPU call-stack profile | image=0x%016" PRIx64 " text=[0x%016" PRIx64 "..0x%016" PRIx64
                 ") | delay=%us duration=%.2fs | samples=%zu | total_cpu=%.1f%%\n",
                 base, text_lo, text_hi, delay_s, double(elapsed_ticks) / double(freq),
                 samples.size(), total_cpu);
    for (size_t i : order) {
      if (thread_cpu[i] < 0.2 && thr_sample_cnt[i] == 0) continue;
      std::vector<const CpuStackSample*> ts;
      ts.reserve(thr_sample_cnt[i]);
      std::vector<u64> pcs;
      size_t in_svc = 0;
      for (const auto& s : samples) {
        if (s.slot != i) continue;
        ts.push_back(&s);
        if (ProfAfterSvc(s.pc, text_lo, text_hi)) {
          ++in_svc;
        } else {
          pcs.push_back(s.pc);
        }
      }
      if (names[i][0]) {
        std::fprintf(f, "\n== Thread \"%s\" (h=0x%X entry=", names[i], handles[i]);
      } else {
        std::fprintf(f, "\n== Thread h=0x%X (entry=", handles[i]);
      }
      ProfPrintAddr(f, entry_pcs[i], base, text_lo, text_hi);
      std::fprintf(f, ") | cpu=%.1f%% | samples=%zu | wait=%.0f%%\n",
                   thread_cpu[i], ts.size(),
                   ts.empty() ? 0.0 : (double(in_svc) * 100.0 / double(ts.size())));
      if (ts.empty() || (thread_cpu[i] < 2.5 && ts.size() < 20)) continue;

      const size_t busy = pcs.size();
      if (busy > 0) {
        const auto pc_hist = ProfHistogram(pcs);
        for (size_t k = 0; k < pc_hist.size() && k < 25u; ++k) {
          std::fprintf(f, "  %5.1f%% (%4u) pc ", double(pc_hist[k].n) * 100.0 / double(busy), pc_hist[k].n);
          ProfPrintAddr(f, pc_hist[k].addr, base, text_lo, text_hi);
          std::fputc('\n', f);
        }
      }

      std::vector<const CpuStackSample*> busy_stacks;
      std::vector<const CpuStackSample*> wait_stacks;
      for (const auto* s : ts) {
        if (ProfAfterSvc(s->pc, text_lo, text_hi)) wait_stacks.push_back(s);
        else busy_stacks.push_back(s);
      }
      auto emit_stacks = [&](const char* label, std::vector<const CpuStackSample*>& list, size_t max_out) {
        if (list.empty()) return;
        std::sort(list.begin(), list.end(), [](const CpuStackSample* a, const CpuStackSample* b) {
          return std::memcmp(a->frames, b->frames, sizeof(a->frames)) < 0;
        });
        struct StackGrp { const CpuStackSample* s; uint32_t n; };
        std::vector<StackGrp> grps;
        for (const auto* s : list) {
          if (grps.empty() || std::memcmp(grps.back().s->frames, s->frames, sizeof(s->frames)) != 0) {
            grps.push_back({s, 1});
          } else {
            ++grps.back().n;
          }
        }
        std::sort(grps.begin(), grps.end(), [](const StackGrp& a, const StackGrp& b) { return a.n > b.n; });
        for (size_t k = 0; k < grps.size() && k < max_out; ++k) {
          std::fprintf(f, "  %5.1f%% (%4u) %s", double(grps[k].n) * 100.0 / double(list.size()), grps[k].n, label);
          for (size_t j = 0; j < kProfFrames && grps[k].s->frames[j]; ++j) {
            std::fputs(j == 0 ? " " : " <- ", f);
            ProfPrintAddr(f, grps[k].s->frames[j], base, text_lo, text_hi);
          }
          std::fputc('\n', f);
        }
      };
      emit_stacks("stack", busy_stacks, 15u);
      emit_stacks("wait", wait_stacks, 8u);
    }
    std::fflush(f);
    std::fclose(f);
  }
  REXLOG_WARN("[cpu-stack-prof] done: samples={} threads={} total_cpu={:.1f}% -> cpu_stack_profile.log",
              samples.size(), n_threads, total_cpu);
}

void MaybeStartCpuStackProfiler() {
  if (REXCVAR_GET(p2_cpu_stack_profile_s) == 0) return;
  if (g_cpu_prof_started.exchange(true, std::memory_order_acq_rel)) return;
  if (R_FAILED(P2DiagSpawnThread(&g_cpu_prof_thread, CpuStackProfilerMain, nullptr, 0x10000, 0x2A, -2))) {
    REXLOG_WARN("[cpu-stack-prof] P2DiagSpawnThread failed");
  }
}

}  // namespace
#endif  // __SWITCH__ && P2_NVK_AB_DIAG

extern "C" void P2NvkAbOnPresent(void) {
#if !defined(__SWITCH__) || !defined(P2_NVK_AB_DIAG)
  return;
#else
  MaybeStartCpuStackProfiler();
  const uint32_t period_cfg = REXCVAR_GET(p2_nvk_ab_period_s);
  const uint32_t mode = REXCVAR_GET(p2_nvk_ab_mode);
  if (period_cfg == 0 && mode == 0) {
    ForceUnsafeFlagsOff();
    return;
  }

  if (g_in_call.exchange(true, std::memory_order_acquire)) return;

  const uint32_t period_s = (period_cfg > 0) ? period_cfg : 10u;
  const uint64_t now = armGetSystemTick();

  if (!g_ab.initialized) {
    g_ab.initialized = true;
    g_ab.freq = armGetSystemTickFreq();
    if (g_ab.freq == 0) g_ab.freq = 19200000ull;
    g_ab.phase_idx = 0;
    g_ab.settling = true;
    g_ab.settle_left = 8;
    g_ab.prev_tick = now;
    g_ab.tiny_prev = CaptureTiny();
    if (mode == 0) ApplyPhaseFlags(g_ab.phase_idx);
    else {
      ApplyPhaseFlags(0);
    }
    ForceUnsafeFlagsOff();
    g_in_call.store(false, std::memory_order_release);
    return;
  }

  ForceUnsafeFlagsOff();
  const float dt_ms = float(double(now - g_ab.prev_tick) * 1000.0 / double(g_ab.freq));
  g_ab.prev_tick = now;
  ++g_ab.total_frames;

  const FrameTinySnapshot tiny_now = CaptureTiny();

  if (dt_ms >= 120.0f && g_ab.spike_logs < 64u && g_ab.total_frames > 16u &&
      g_ab.spike_buf_count < 64u) {
    BufferedSpike& bs = g_ab.spike_buf[g_ab.spike_buf_count++];
    bs.tick_s = double(now) / double(g_ab.freq);
    bs.dt_ms = dt_ms;
    bs.frame = g_ab.total_frames;
    bs.phase_idx = g_ab.phase_idx & 15u;
    bs.telem_only = (mode != 0);
    bs.draws = tiny_now.draws - g_ab.tiny_prev.draws;
    bs.v6_d = tiny_now.v6_d - g_ab.tiny_prev.v6_d;
    bs.v6_ps = tiny_now.v6_ps - g_ab.tiny_prev.v6_ps;
    bs.v3_vs = tiny_now.v3_vs - g_ab.tiny_prev.v3_vs;
    bs.v3_cs = tiny_now.v3_cs - g_ab.tiny_prev.v3_cs;
    bs.pipe_h = tiny_now.pipe_h - g_ab.tiny_prev.pipe_h;
    bs.pipe_m = tiny_now.pipe_m - g_ab.tiny_prev.pipe_m;
    bs.fence_p = tiny_now.fence_p - g_ab.tiny_prev.fence_p;
    bs.sub_f = tiny_now.sub_f - g_ab.tiny_prev.sub_f;
    bs.bar_wfi = tiny_now.bar_wfi - g_ab.tiny_prev.bar_wfi;
    bs.set4_diff = tiny_now.set4_diff;
    ++g_ab.spike_logs;
  }
  g_ab.tiny_prev = tiny_now;

  if (g_ab.settling) {
    if (g_ab.settle_left > 0) --g_ab.settle_left;
    if (g_ab.settle_left == 0) {
      g_ab.settling = false;
      g_ab.win_start_tick = now;
      g_ab.snap_start = CaptureSnapshot();
      g_ab.frames = 0;
      g_ab.gt50 = 0;
      g_ab.gt100 = 0;
      g_ab.sum_ms = 0.0;
      g_ab.max_ms = 0.0f;
    }
    g_in_call.store(false, std::memory_order_release);
    return;
  }

  if (g_ab.frames < 1024u) {
    g_ab.frame_ms[g_ab.frames] = dt_ms;
  }
  ++g_ab.frames;
  g_ab.sum_ms += double(dt_ms);
  if (dt_ms > g_ab.max_ms) g_ab.max_ms = dt_ms;
  if (dt_ms > 50.0f) ++g_ab.gt50;
  if (dt_ms > 100.0f) ++g_ab.gt100;

  const uint64_t period_ticks = uint64_t(period_s) * g_ab.freq;
  if (now - g_ab.win_start_tick >= period_ticks && g_ab.frames > 0) {
    const double win_s = double(now - g_ab.win_start_tick) / double(g_ab.freq);
    const double tick_s = double(now) / double(g_ab.freq);
    const double fps = (win_s > 0.0) ? (double(g_ab.frames) / win_s) : 0.0;
    const double avg_ms = g_ab.sum_ms / double(g_ab.frames);
    const uint32_t sample_n = (g_ab.frames < 1024u) ? g_ab.frames : 1024u;
    std::sort(g_ab.frame_ms, g_ab.frame_ms + sample_n);
    const uint32_t p95_idx = (sample_n > 0)
        ? std::min(sample_n - 1u, (95u * sample_n + 99u) / 100u - 1u)
        : 0u;
    const float p95_ms = (sample_n > 0) ? g_ab.frame_ms[p95_idx] : 0.0f;

    const NvkStatsSnapshot snap_end = CaptureSnapshot();
    const NvkStatsSnapshot d = DiffSnapshot(g_ab.snap_start, snap_end);
    const ClocksMHz clk = ReadClocksMHz();
    const double rss_mib = ReadUsedMemMiB();
    const char* pname = (mode != 0) ? "TELEM_ONLY" : kPhaseNames[g_ab.phase_idx & 15u];

    if (FILE* f = OpenAbCsv()) {
      std::fprintf(
          f,
          "%.3f,%.3f,%u,%s,%u,%.3f,%.3f,%.3f,%.3f,%u,%u,%u,%u,%u,%u,"
          "%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,"
          "%d,%llu,%d,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%llu,"
          "%llu,%llu,%llu,%llu,%llu,%.1f\n",
          tick_s, win_s, g_ab.phase_idx & 15u, pname, g_ab.frames, fps, avg_ms,
          double(p95_ms), double(g_ab.max_ms), g_ab.gt50, g_ab.gt100,
          clk.cpu, clk.gpu, clk.emc, clk.op_mode,
          (unsigned long long)d.desc_binds, (unsigned long long)d.desc_clean,
          (unsigned long long)d.desc_rebound, (unsigned long long)d.pipe_hits,
          (unsigned long long)d.pipe_misses, (unsigned long long)d.sh_hits,
          (unsigned long long)d.sh_misses, (unsigned long long)d.fence_cached,
          (unsigned long long)d.fence_ok, (unsigned long long)d.fence_pend,
          (unsigned long long)d.fence_fb, (unsigned long long)d.draw_clean,
          (unsigned long long)d.draw_fast, (unsigned long long)d.sub_stack,
          (unsigned long long)d.sub_defer, (unsigned long long)d.sub_flush,
          (unsigned long long)d.bar_psb, (unsigned long long)d.bar_wfi_elid,
          (unsigned long long)d.bar_flush_elid, (unsigned long long)d.root_def,
          (unsigned long long)d.root_cb0, (unsigned long long)d.dynhw_skip,
          (unsigned long long)d.dynhw_ct1, (unsigned long long)d.zcull_pl,
          (unsigned long long)d.zcull_ce, (unsigned long long)d.pipepush_hits,
          (unsigned long long)d.pipepush_miss, (unsigned long long)d.pipepush_dw,
          (unsigned long long)d.pipepush_ovf, (unsigned long long)d.descupd_calls,
          (unsigned long long)d.descupd_writes, (unsigned long long)d.descupd_saved,
          (unsigned long long)d.cmdrst_calls, (unsigned long long)d.cmdrst_cs_skip,
          d.set4_fast_off, (unsigned long long)d.set4_fast_diff,
          d.set4_off, (unsigned long long)d.set4_diff,
          (unsigned long long)d.bp_hits, (unsigned long long)d.bp_fast,
          (unsigned long long)d.dd_direct, (unsigned long long)d.dd_fb,
          (unsigned long long)d.dd_vb_skip, (unsigned long long)d.dd_ib_skip,
          (unsigned long long)d.xg_elid, (unsigned long long)d.xg_pc_skip,
          (unsigned long long)d.bd_fast, (unsigned long long)d.bd_fb,
          (unsigned long long)d.sl_ok, (unsigned long long)d.sl_pend,
          (unsigned long long)d.dp_fast_alloc, (unsigned long long)d.dp_ubo_in,
          (unsigned long long)d.v6_dd, (unsigned long long)d.v6_ddi,
          (unsigned long long)d.v6_pskip, (unsigned long long)d.v6_pemit,
          (unsigned long long)d.v6_vbh, (unsigned long long)d.v6_ibh,
          (unsigned long long)d.v3_vas, (unsigned long long)d.v3_vae,
          (unsigned long long)d.v3_vbs, (unsigned long long)d.v3_cbs,
          (unsigned long long)d.v3_cbe, rss_mib);
      std::fflush(f);
    }

    if (g_ab.spike_buf_count > 0) {
      if (FILE* sf = OpenSpikeLog()) {
        for (uint32_t si = 0; si < g_ab.spike_buf_count; ++si) {
          const BufferedSpike& bs = g_ab.spike_buf[si];
          const char* s_pname = bs.telem_only ? "TELEM_ONLY" : kPhaseNames[bs.phase_idx];
          std::fprintf(
              sf,
              "tick=%.3f frame=%u dt=%.2fms phase=%s clk=%u/%u/%uMHz mem=%.1fMiB "
              "draws=%llu v6_d=%llu v6_ps=%llu v3_vs=%llu v3_cs=%llu pipe=%llu/%llu "
              "fence_p=%llu sub_f=%llu bar_wfi=%llu set4_diff=%llu\n",
              bs.tick_s, bs.frame, double(bs.dt_ms), s_pname,
              clk.cpu, clk.gpu, clk.emc, rss_mib,
              (unsigned long long)bs.draws, (unsigned long long)bs.v6_d,
              (unsigned long long)bs.v6_ps, (unsigned long long)bs.v3_vs,
              (unsigned long long)bs.v3_cs, (unsigned long long)bs.pipe_h,
              (unsigned long long)bs.pipe_m, (unsigned long long)bs.fence_p,
              (unsigned long long)bs.sub_f, (unsigned long long)bs.bar_wfi,
              (unsigned long long)bs.set4_diff);
        }
        std::fflush(sf);
      }
      g_ab.spike_buf_count = 0;
    }

    REXLOG_WARN(
        "[p2-nvk-ab] phase={} fps={:.2f} p95={:.1f}ms gt50={} clk={}/{}/{}MHz mem={:.1f}MiB v6={}/{}/{} v3={}/{}",
        pname, fps, double(p95_ms), g_ab.gt50, clk.cpu, clk.gpu, clk.emc, rss_mib,
        d.v6_dd, d.v6_ddi, d.v6_pskip, d.v3_vas, d.v3_cbs);

    if (mode == 0) {
      g_ab.phase_idx = (g_ab.phase_idx + 1u) & 15u;
      ApplyPhaseFlags(g_ab.phase_idx);
    }
    g_ab.settling = true;
    g_ab.settle_left = 8;
  }

  g_in_call.store(false, std::memory_order_release);
#endif
}
