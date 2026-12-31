/* SPDX-License-Identifier: MIT */
/* The least that GpuHardware.h asks for: rings that keep submissions, a GPU that is on the right one at once, and an SMMU that forgets what it
 * is told to. */
#ifndef GPU_MACHINE_H
#define GPU_MACHINE_H
#include <deque>
#include "GpuModel.h"

class FakeRings final : public GpuRings {
public:
    struct Job {uint32_t seq;std::vector<GpuIb> ibs;size_t next=0;};
    static constexpr uint64_t AheadNs=4000000;         /* a program has so much more than the next before that one's turn */

    IOReturn submit(unsigned ring,uint32_t,const GpuIb *ibs,unsigned count,uint32_t *seq) override
    {
        GpuHeld held(lock_);
        *seq=++rings_[ring].last;
        rings_[ring].jobs.push_back({*seq,{ibs,ibs+count}});
        return kIOReturnSuccess;
    }
    uint32_t completed(unsigned ring) const override {return __atomic_load_n(&rings_[ring].done,__ATOMIC_ACQUIRE);}
    void look() override
    {
        GpuHeld held(lock_);
        const uint64_t now=GpuNow();
        if(working_)rings_[current_].used+=now-since_;
        since_=now;
        if(!stopped_ && !hung_)current_=turn();
        working_=busy(current_);
    }
    unsigned current() const override {GpuHeld held(lock_);return current_;}
    void enter(unsigned ring,uint64_t used) override {GpuHeld held(lock_);rings_[ring].used=used;}
    uint64_t used(unsigned ring) const override {GpuHeld held(lock_);return rings_[ring].used;}
    void stop() override {GpuHeld held(lock_);stopped_=true;}
    GpuTimes &switches() override {return times_;}

    uint32_t pending(unsigned ring) const {GpuHeld held(lock_);return uint32_t(rings_[ring].jobs.size());}
    /* What the GPU is in; null when it has nothing to do. */
    Job *job() {GpuHeld held(lock_);return busy(current_)?&rings_[current_].jobs.front():nullptr;}
    void hang() {GpuHeld held(lock_);hung_=true;}
    void finish()
    {
        GpuHeld held(lock_);
        Ring &r=rings_[current_];
        __atomic_store_n(&r.done,r.jobs.front().seq,__ATOMIC_RELEASE);
        r.jobs.pop_front();
    }
    void restart()
    {
        GpuHeld held(lock_);
        for(Ring &r:rings_) {r.jobs.clear();r.done=r.last;}
        current_=Desktop;
        stopped_=hung_=working_=false;
    }
private:
    struct Ring {std::deque<Job> jobs;uint32_t last=~0u-2,done=last;uint64_t used=0;};   /* the numbers soon wrap */
    Ring rings_[Count];
    mutable GpuSpin lock_;
    unsigned current_=Desktop;
    bool stopped_=false,hung_=false,working_=false;    /* working: the current ring's program has had the GPU since then */
    uint64_t since_=0;
    GpuTimes times_;
    bool busy(unsigned ring) const {return !rings_[ring].jobs.empty();}
    unsigned turn() const
    {
        if(busy(Desktop))return Desktop;
        unsigned best=current_;
        for(unsigned r=1;r<Count;++r)
            if(busy(r) && (!busy(best) || rings_[r].used+(best==current_?AheadNs:0)<=rings_[best].used))best=r;
        return best;
    }
};

class Machine : public GpuModel {
    Progress progress_[GpuRings::Count];
    static Machine *self(void *context) {return static_cast<Machine *>(context);}
public:
    FakeRings rings;
    Machine()
    {
        CHECK(!space.prepare({39,36,UINT64_C(1)<<39,UINT64_C(1)<<29,UINT64_C(1)<<39},&root_));
        CHECK(!space.attach({this,root_,
            [](void *c,uint64_t iova,uint64_t bytes) {
                if(self(c)->asleep || self(c)->recovering)return kIOReturnNotReady;
                for(uint64_t page=iova;page<iova+bytes;page+=Page)self(c)->flushPage(page);
                return kIOReturnSuccess;
            },
            [](void *c) {
                if(self(c)->recovering)std::exchange(self(c)->recovering,nullptr)();
                return self(c)->asleep;
            },
            [](void *c) {self(c)->tlb_.clear();return kIOReturnSuccess;},
            [](void *c) {self(c)->root_=0;},
            [](void *c,uint64_t physical) {return self(c)->discard(physical);}}));
    }
    uint32_t onRing(unsigned ring) const {return rings.pending(ring);}
    bool step()
    {
        for(;;) {
            rings.look();
            FakeRings::Job *const job=rings.job();
            if(!job)return false;
            if(job->next==job->ibs.size()) {rings.finish();return true;}
            const GpuIb &ib=job->ibs[job->next];
            const Ran ran=runIb(ib.iova,ib.dwords,progress_[rings.current()]);
            if(ran==Ran::Hung)rings.hang();
            if(ran!=Ran::All)return false;
            ++job->next;
        }
    }
    void restart()
    {
        for(Progress &p:progress_)p={};
        tlb_.clear();
        rings.restart();
    }
};
#endif
