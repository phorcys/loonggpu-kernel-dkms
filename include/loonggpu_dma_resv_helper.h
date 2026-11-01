#ifndef LOONGGPU_DMA_RESV_HELPER_H
#define LOONGGPU_DMA_RESV_HELPER_H

#include <conftest.h>

/*
 * The access gate needs dma_resv_add_fence().
 *
 * The gate a submission installs in every buffer reservation is the fence that
 * loonggpu_job_resources.c publishes as its "no DMA may still touch this"
 * answer.  Two facts make the modern form the only correct one:
 *
 *   - loonggpu_bo_fence() coerces an access fence to the exclusive (WRITE)
 *     side, because the legacy CS BO list does not describe shader read/write
 *     intent and a lifetime gate that a reader-side wait ignores is not a
 *     gate;
 *   - dma_resv_wait_timeout() only waits on fences whose recorded usage is at
 *     least the requested one, so a fence parked on the shared/READ side is
 *     invisible to a consumer that waits for WRITE.
 *
 * Without dma_resv_add_fence() there is no usage argument to pass, the
 * coercion cannot be expressed, and the same code compiles into a shared fence
 * that those waits ignore - a no-op gate that looks installed.  The driver
 * already requires the usage API elsewhere (loonggpu_bo_wait_gpu_done() reads a
 * reservation with DMA_RESV_USAGE_BOOKKEEP and
 * dma_resv_for_each_fence_unlocked()), so an older kernel does not build
 * anyway; this makes the reason explicit instead of leaving a link error or,
 * worse, a silent downgrade.
 */
#if !defined(LG_DMA_RESV_ADD_FENCE)
#error "loonggpu: this tree needs dma_resv_add_fence() (Linux >= 5.19). Without it the access gate a submission installs in a buffer reservation becomes a shared fence that usage-filtered waits ignore, i.e. a no-op lifetime gate. Do not re-enable an older branch here without also giving every wait_all=false consumer (loonggpu_bo_kmap(), loonggpu_gem.c's wait, loonggpu_mn.c's invalidate) a wait-all form."
#endif

#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#include <linux/dma-resv.h>
#else
#include <linux/reservation.h>
#endif

#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
typedef struct dma_resv lg_dma_resv_t;
typedef struct dma_resv_list lg_dma_resv_list_t;
#else
typedef struct reservation_object lg_dma_resv_t;
typedef struct reservation_object_list lg_dma_resv_list_t;
#endif

#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#define lg_dma_resv_held(resv) dma_resv_held(resv)
#else
#define lg_dma_resv_held(resv) reservation_object_held(resv)
#endif

static inline lg_dma_resv_list_t *
lg_dma_resv_get_list(lg_dma_resv_t *resv)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT) && defined(LG_DMA_RESV_GET_LIST)
	return dma_resv_get_list(resv);
#elif defined(LG_LINUX_RESERVATION_H_PRESENT)
	return reservation_object_get_list(resv);
#else
	return NULL;
#endif
}

static inline struct dma_fence *
lg_dma_resv_get_excl(lg_dma_resv_t *obj)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT) && defined(LG_DMA_RESV_GET_EXCL_PRESENT)
	return dma_resv_get_excl(obj);
#elif defined(LG_LINUX_RESERVATION_H_PRESENT)
	return reservation_object_get_excl(obj);
#else
	return NULL;
#endif
}

static inline int
lg_dma_resv_reserve_shared(lg_dma_resv_t *obj, unsigned int num_fences)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#if defined(LG_HAS_DMA_RESV_RESERVE_FENCES)
	return dma_resv_reserve_fences(obj, num_fences);
#else
	return dma_resv_reserve_shared(obj, num_fences);
#endif
#else
	return reservation_object_reserve_shared(obj);
#endif
}

static inline int lg_dma_resv_lock(lg_dma_resv_t *obj,
                                    struct ww_acquire_ctx *ctx)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
    return dma_resv_lock(obj, ctx);
#else
    return ww_mutex_lock(&obj->lock, ctx);
#endif
}

static inline void lg_dma_resv_unlock(lg_dma_resv_t *obj)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
    dma_resv_unlock(obj);
#else
    ww_mutex_unlock(&obj->lock);
#endif
}

static inline bool __must_check
lg_dma_resv_trylock(lg_dma_resv_t *obj)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
    return dma_resv_trylock(obj);
#else
    return ww_mutex_trylock(&obj->lock);
#endif
}

static inline long
lg_dma_resv_wait_timeout_rcu(lg_dma_resv_t *obj, int wait_flag, bool wait_all,
			     bool intr, unsigned long timeout)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#if defined(LG_DMA_RESV_WAIT_TIMEOUT)
	return dma_resv_wait_timeout(obj, (enum dma_resv_usage)wait_flag, intr, timeout);
#else
	return dma_resv_wait_timeout_rcu(obj, wait_all, intr, timeout);
#endif
#else
	return reservation_object_wait_timeout_rcu(obj, wait_all, intr, timeout);
#endif
}

static inline int
lg_dma_resv_get_fences_rcu(lg_dma_resv_t *obj, struct dma_fence **pfence_excl,
			   unsigned *pshared_count, struct dma_fence ***pshared,
			   int usage)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#if defined(LG_DMA_RESV_WAIT_TIMEOUT)
	return dma_resv_get_fences(obj, (enum dma_resv_usage)usage,
					pshared_count, pshared);
#else
	return dma_resv_get_fences_rcu(obj, pfence_excl, pshared_count, pshared);
#endif
#else
	return reservation_object_get_fences_rcu(obj, pfence_excl,
						 pshared_count, pshared);
#endif
}

static inline void
lg_dma_resv_add_shared_fence(lg_dma_resv_t *obj, struct dma_fence *fence)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#if defined(LG_DMA_RESV_ADD_FENCE)
	dma_resv_add_fence(obj, fence, DMA_RESV_USAGE_READ);
#else
	dma_resv_add_shared_fence(obj, fence);
#endif
#else
	reservation_object_add_shared_fence(obj, fence);
#endif
}

static inline void
lg_dma_resv_add_excl_fence(lg_dma_resv_t *obj, struct dma_fence *fence)
{
#if defined(LG_LINUX_DMA_RESV_H_PRESENT)
#if defined(LG_DMA_RESV_ADD_FENCE)
	dma_resv_add_fence(obj, fence, DMA_RESV_USAGE_WRITE);
#else
	dma_resv_add_excl_fence(obj, fence);
#endif
#else
	reservation_object_add_excl_fence(obj, fence);
#endif
}

#endif
