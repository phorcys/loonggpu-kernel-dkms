// SPDX-License-Identifier: MIT
/* Actual lifecycle/fanout; modeled scheduler allocation and core operations. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define LOONGGPU_RING_COUNT 4
#define LOONGGPU_RING_GPIPE 0
#define LOONGGPU_RING_CPIPE 1
#define LOONGGPU_RING_BPIPE 2
#define LOONGGPU_RING_XDMA 3
#define DRM_SCHED_PRIORITY_COUNT 4
#define WQ_UNBOUND 1
#define WQ_MEM_RECLAIM 2
#define msecs_to_jiffies(x) (x)
struct delayed_work { bool disabled; };
struct drm_gpu_scheduler { bool live; struct delayed_work work_tdr; };
struct drm_sched_job { struct drm_gpu_scheduler *sched; };
struct drm_sched_init_args {
 const void *ops; unsigned int num_rqs, credit_limit, hang_limit, timeout;
 const char *name; void *dev;
};
struct loonggpu_device {
 struct { void *dev; } drm;
 int entity_lock, entities;
 struct drm_gpu_scheduler sched[4], *sched_list[4];
 unsigned int sched_count;
 void *cpu_sync_wq, *vm_bind_wq, *exec_prepare_wq;
};
static const int loonggpu_sched_ops;
static unsigned int loonggpu_job_timeout_ms = 5000;
static int free_queue;
static void *loonggpu_job_free_wq = &free_queue;
static struct loonggpu_device dev;
static int fail, init_calls, fini_calls, allocations, bind_live;
static unsigned stopped, started, parked, unparked;
static bool tearing_down;
static bool queues[2], prepare_pending;
static unsigned prepare_drains;
static struct drm_sched_job *expected_bad;
#define INIT_LIST_HEAD(p) (*(p) = 1)
static int drmm_mutex_init(void *drm, int *m) { (void)drm; *m=1; return fail == -3 ? -ENOMEM : 0; }
static void *alloc_workqueue(const char *name, int flags, int count)
{
 unsigned i = !strcmp(name, "loonggpu-exec-prepare");
 assert(flags == 3 && count == 0 && !queues[i]);
 if ((fail == -2 && !i) || (fail == -4 && i)) return NULL;
 queues[i] = true; allocations++; return &queues[i];
}
static void destroy_workqueue(void *q)
{
 bool *p = q; assert((p == &queues[0] || p == &queues[1]) && *p && !bind_live && !dev.sched_count);
 if (p == &queues[1]) { prepare_pending=false; prepare_drains++; }
 else assert(!queues[1]);
 *p=false; allocations--;
}
static int loonggpu_vm_bind_wq_init(struct loonggpu_device *a)
{ assert(a == &dev);if(fail == -1)return -ENOMEM;bind_live=1;a->vm_bind_wq=&bind_live;return 0; }
static void loonggpu_vm_bind_wq_fini(struct loonggpu_device *a)
{ assert(a==&dev && bind_live);bind_live=0;a->vm_bind_wq=NULL; }
static int drm_sched_init(struct drm_gpu_scheduler *s, const struct drm_sched_init_args *args)
{
 unsigned i=s-dev.sched; const char *names[]={"loonggpu-gpipe","loonggpu-cpipe","loonggpu-bpipe","loonggpu-xdma"};
 /* Headroom over one: a delayed-maintenance job must not block the ring. */
 assert(i<4 && args->ops==&loonggpu_sched_ops && args->credit_limit>=2);
 assert(args->num_rqs==DRM_SCHED_PRIORITY_COUNT && args->timeout==5000 && !strcmp(names[i],args->name));
 assert(dev.entities && dev.entity_lock && bind_live && allocations==2 && !s->live);
 assert((unsigned)init_calls++==i);if(fail==(int)i)return -ENOMEM;s->live=true;return 0;
}
static void drm_sched_fini(struct drm_gpu_scheduler *s)
{
 assert(s>=dev.sched && s<dev.sched+4 && s->live);
 if(tearing_down) { for(unsigned i=0;i<4;i++)assert(dev.sched[i].work_tdr.disabled);assert(!bind_live); }
 s->live=false;fini_calls++;
}
static void disable_delayed_work_sync(struct delayed_work *w)
{ assert(!w->disabled); if (!tearing_down) assert(!expected_bad || w != &expected_bad->sched->work_tdr); w->disabled=true; }
static void disable_delayed_work(struct delayed_work *w)
{ assert(!tearing_down && expected_bad && w == &expected_bad->sched->work_tdr && !w->disabled); w->disabled=true; }
static void enable_delayed_work(struct delayed_work *w)
{ assert(w->disabled && stopped==((1u<<dev.sched_count)-1));w->disabled=false; }
static void loonggpu_queue_stop_all(struct loonggpu_device *a)
{ assert(a==&dev && !bind_live);for(unsigned i=0;i<a->sched_count;i++)assert(a->sched[i].live && a->sched[i].work_tdr.disabled); }
static void flush_workqueue(void *q)
{
 if (q == dev.exec_prepare_wq && q) {
  assert(allocations == 2 && (stopped == ((1u<<dev.sched_count)-1) || parked == ((1u<<dev.sched_count)-1)));
  prepare_pending=false; prepare_drains++;
 } else assert(q==loonggpu_job_free_wq && !dev.sched_count && allocations==1 && !prepare_pending);
}
static void drm_sched_stop(struct drm_gpu_scheduler *s, struct drm_sched_job *bad)
{
 unsigned i=s-dev.sched;assert(i<dev.sched_count && s->live && !(stopped&(1u<<i)));
 for(unsigned j=0;j<dev.sched_count;j++)assert(dev.sched[j].work_tdr.disabled);
 assert(bad == (expected_bad && expected_bad->sched==s ? expected_bad : NULL));stopped|=1u<<i;
}
static void drm_sched_start(struct drm_gpu_scheduler *s,int error)
{ unsigned i=s-dev.sched;assert(i<dev.sched_count && error==-ETIMEDOUT && !s->work_tdr.disabled && stopped==((1u<<dev.sched_count)-1));assert(!(started&(1u<<i)));started|=1u<<i; }
static void drm_sched_wqueue_stop(struct drm_gpu_scheduler *s)
{ unsigned i=s-dev.sched;assert(i<dev.sched_count && !(parked&(1u<<i)));parked|=1u<<i; }
static void drm_sched_wqueue_start(struct drm_gpu_scheduler *s)
{ unsigned i=s-dev.sched;assert(i<dev.sched_count && parked==((1u<<dev.sched_count)-1) && !(unparked&(1u<<i)));unparked|=1u<<i; }
#include "production.inc"
int main(void)
{
 for(int failure=-4;failure<4;failure++) {
  memset(&dev,0,sizeof(dev));fail=failure;init_calls=fini_calls=allocations=bind_live=0;
  assert(loonggpu_sched_init(&dev)==-ENOMEM && !dev.sched_count && !allocations && !bind_live);
  assert(fini_calls==(failure<0?0:failure));
  for(unsigned i=0;i<4;i++)assert(!dev.sched[i].live && !dev.sched_list[i]);
 }
 memset(&dev,0,sizeof(dev));fail=99;init_calls=fini_calls=0;
 assert(!loonggpu_sched_init(&dev) && dev.sched_count==4);
 for(unsigned i=0;i<4;i++)assert(dev.sched_list[i]==&dev.sched[i]);
 for(unsigned count=0;count<=4;count++) {
  dev.sched_count=count;
  for(unsigned bad=0;bad<=count;bad++) {
   struct drm_sched_job job={.sched=bad<count?&dev.sched[bad]:NULL};
   expected_bad=bad<count?&job:NULL;stopped=started=parked=unparked=0;
   prepare_pending=true; unsigned old_drains=prepare_drains;
   loonggpu_sched_stop_all(&dev,expected_bad);assert(stopped==((1u<<count)-1) && !prepare_pending && prepare_drains==old_drains+1);
   loonggpu_sched_start_all(&dev,-ETIMEDOUT);assert(started==stopped);
   prepare_pending=true; old_drains=prepare_drains;
   loonggpu_sched_park_all(&dev);assert(parked==stopped && !prepare_pending && prepare_drains==old_drains+1);
   loonggpu_sched_unpark_all(&dev);assert(unparked==stopped);
  }
 }
 dev.sched_count=4;tearing_down=true;prepare_pending=true;loonggpu_sched_fini(&dev);
 assert(!dev.sched_count && fini_calls==4 && !allocations && !bind_live && !dev.cpu_sync_wq && !dev.exec_prepare_wq && !prepare_pending);
 for(unsigned i=0;i<4;i++)assert(!dev.sched[i].live && !dev.sched_list[i]);
 puts("PASS: eight init failures, pending preparation drained before PM/reset/teardown, four independent credit owners, 15 stop/start/park combinations and all-TDR-before-fini ordering");
 return 0;
}
