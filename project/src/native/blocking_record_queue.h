// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#if !defined(__aarch64__)
#include <thread>
#endif
// One producer, one consumer. Close follows producer quiescence; it can also
// cancel a producer blocked on a full queue. The consumer drains published work.
// A returned Front pointer remains valid until CompleteFront; completion is
// published only AFTER the command has finished touching the command buffer.
template<class T,uint32_t Capacity,uint32_t Batch=32> class BlockingRecordQueue {
 static_assert(Capacity && !(Capacity&(Capacity-1)) && Capacity<0x80000000u);
 static_assert(Batch && Batch<=Capacity);
 static constexpr uint32_t kConsumerSpinUs = 6;
 static constexpr uint32_t kDrainSpinUs = 12;
 static uint64_t ReadTicks() {
#if defined(__aarch64__)
  uint64_t tick;
  asm volatile("mrs %0, cntpct_el0" : "=r"(tick));
  return tick;
#else
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
#endif
 }
 static uint64_t UsToTicks(uint32_t us) {
#if defined(__aarch64__)
  static const uint64_t freq = []() {
    uint64_t f = 0;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(f));
    return f ? f : 19200000ull;
  }();
  return (uint64_t(us) * freq) / 1000000ull;
#else
  return uint64_t(us) * 1000ull;
#endif
 }
 static void YieldCpu() {
#if defined(__aarch64__)
  asm volatile("yield");
#else
  std::this_thread::yield();
#endif
 }
 std::unique_ptr<T[]> storage_=std::make_unique<T[]>(Capacity);
 // Separate cache lines for producer/consumer cursors + local shadows to avoid cross-core bouncing.
 alignas(64) std::atomic<uint32_t> head_{0};
 uint32_t cached_tail_{0};
 alignas(64) std::atomic<uint32_t> tail_{0};
 uint32_t cached_head_{0};
 bool had_work_{false};
 alignas(64) std::atomic<uint32_t> target_{0};
 std::atomic<bool> closed_{false},consumer_sleeping_{false},producer_waiting_{false},spin_enabled_{true};
 std::atomic<uint32_t> drain_spin_us_{kDrainSpinUs};
 mutable std::mutex mutex_;
 std::condition_variable work_cv_,done_cv_;
public:
 struct WaitStats {uint64_t producer_parks=0,consumer_parks=0,completion_notifications=0,full_parks=0;};
private:
 WaitStats stats_{}; // accessed only under mutex_
 static bool Reached(uint32_t cursor,uint32_t target){return uint32_t(cursor-target)<0x80000000u;}
 bool WaitUntil(uint32_t target,bool cancel_on_close) {
  WakeConsumer();
  std::unique_lock lock(mutex_);
  if(Reached(tail_.load(std::memory_order_seq_cst),target))return !cancel_on_close || !closed_.load(std::memory_order_seq_cst);
  target_.store(target,std::memory_order_relaxed);
  producer_waiting_.store(true,std::memory_order_seq_cst);
  const bool notify_consumer=consumer_sleeping_.load(std::memory_order_relaxed);
  ++stats_.producer_parks;
  if(cancel_on_close) ++stats_.full_parks;
  if(notify_consumer){
   lock.unlock();
   work_cv_.notify_one();
   lock.lock();
  }
  done_cv_.wait(lock,[&]{return Reached(tail_.load(std::memory_order_seq_cst),target) || (cancel_on_close && closed_.load(std::memory_order_seq_cst));});
  producer_waiting_.store(false,std::memory_order_seq_cst);
  return !cancel_on_close || !closed_.load(std::memory_order_seq_cst);
 }
public:
 // Initial cursor is for testing rollover; production starts at zero.
 explicit BlockingRecordQueue(uint32_t initial=0)
  :head_(initial),cached_tail_(initial),tail_(initial),cached_head_(initial){}
 void SetSpinEnabled(bool v){spin_enabled_.store(v,std::memory_order_relaxed);}
 void SetDrainSpinUs(uint32_t us){drain_spin_us_.store(us,std::memory_order_relaxed);}
 template<class U=T> bool Push(const U& value) {
  return PushWith([&](T& slot){slot=value;});
 }
 // The writer touches only the producer's unpublished slot; publication and
 // completion retain exactly the same ordering as ordinary Push. It must not
 // throw or retain the slot reference after returning.
 template<class Writer> bool PushWith(Writer&& writer) {
  if(closed_.load(std::memory_order_relaxed))return false;
  const uint32_t head=head_.load(std::memory_order_relaxed);
  if(head-cached_tail_>=Capacity){
   cached_tail_=tail_.load(std::memory_order_acquire);
   if(head-cached_tail_>=Capacity && !WaitUntil(head-Capacity+1,true))return false;
  }
  writer(storage_[head&(Capacity-1)]);
  head_.store(head+1,std::memory_order_release);
  if(((head+1)&(Batch-1))==0)WakeConsumer();
  return true;
 }
 const T* FrontOrWait() {
  for(;;){
   const uint32_t tail=tail_.load(std::memory_order_relaxed);
   if(tail!=cached_head_)return &storage_[tail&(Capacity-1)];
   cached_head_=head_.load(std::memory_order_acquire);
   if(tail!=cached_head_)return &storage_[tail&(Capacity-1)];
   if(had_work_ && spin_enabled_.load(std::memory_order_relaxed)){
    const uint64_t deadline=ReadTicks()+UsToTicks(kConsumerSpinUs);
    uint32_t polls=0;
    for(;;){
     cached_head_=head_.load(std::memory_order_acquire);
     if(tail!=cached_head_)return &storage_[tail&(Capacity-1)];
     if((++polls&15u)==0 && ReadTicks()>=deadline)break;
     YieldCpu();
    }
   }
   had_work_=false;
   std::unique_lock lock(mutex_);
   consumer_sleeping_.store(true,std::memory_order_seq_cst);
   if(tail==head_.load(std::memory_order_seq_cst) && !closed_.load(std::memory_order_seq_cst)){
    ++stats_.consumer_parks;
    work_cv_.wait(lock,[&]{return tail!=head_.load(std::memory_order_seq_cst) || closed_.load(std::memory_order_seq_cst);});
   }
   consumer_sleeping_.store(false,std::memory_order_relaxed);
   if(tail==head_.load(std::memory_order_seq_cst) && closed_.load(std::memory_order_seq_cst))return nullptr;
  }
 }
 void CompleteFront() {
  had_work_=true;
  const uint32_t tail=tail_.load(std::memory_order_relaxed)+1;
  tail_.store(tail,std::memory_order_seq_cst);
  if(producer_waiting_.load(std::memory_order_seq_cst) && Reached(tail,target_.load(std::memory_order_relaxed))){
   bool notify=false;
   {
    std::lock_guard lock(mutex_);
    // Recheck under lock: an old completion cannot clear a newer wait request.
    if(producer_waiting_.load(std::memory_order_seq_cst) && Reached(tail_.load(std::memory_order_seq_cst),target_.load(std::memory_order_relaxed))){
     producer_waiting_.store(false,std::memory_order_seq_cst);
     ++stats_.completion_notifications;
     notify=true;
    }
   }
   if(notify)done_cv_.notify_one();
  }
 }
 void WakeConsumer() {
  // Release-before-fence pairs with FrontOrWait's seq_cst store(consumer_sleeping_) -> load(head_).
  std::atomic_thread_fence(std::memory_order_seq_cst);
  if(consumer_sleeping_.load(std::memory_order_relaxed)){
   bool notify=false;
   {
    std::lock_guard lock(mutex_);
    notify=consumer_sleeping_.load(std::memory_order_relaxed);
   }
   if(notify)work_cv_.notify_one();
  }
 }
 bool Pending()const{return head_.load(std::memory_order_acquire)!=tail_.load(std::memory_order_acquire);}
 void Drain(){
  const uint32_t head=head_.load(std::memory_order_relaxed);
  if(tail_.load(std::memory_order_acquire)==head)return;
  const uint32_t spin_us=drain_spin_us_.load(std::memory_order_relaxed);
  if(spin_us>0 || spin_enabled_.load(std::memory_order_relaxed)){
   WakeConsumer();
   const uint32_t use_us=spin_us>0?spin_us:kDrainSpinUs;
   const uint64_t deadline=ReadTicks()+UsToTicks(use_us);
   uint32_t polls=0;
   while(tail_.load(std::memory_order_acquire)!=head){
    if((++polls&15u)==0 && ReadTicks()>=deadline)break;
    YieldCpu();
   }
   if(tail_.load(std::memory_order_acquire)==head)return;
  }
  WaitUntil(head,false);
 }
 void Close(){closed_.store(true,std::memory_order_seq_cst);{std::lock_guard lock(mutex_);}work_cv_.notify_one();done_cv_.notify_one();}
 WaitStats GetWaitStats()const{std::lock_guard lock(mutex_);return stats_;}
};
