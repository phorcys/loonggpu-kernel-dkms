#include "loonggpu.h"
#include "loonggpu_drm.h"
#include "loonggpu_hw_sema.h"
#include <drm/drm_debugfs.h>

/*
 * Semaphore ownership.
 *
 * The id is a __u64 from userspace and the array is indexed by unsigned, so an
 * id is checked against num_ids before the conversion: 1 << 32 would otherwise
 * truncate to slot 0 and release another client's semaphore, and 32 would index
 * one past the array.  A slot belongs to the VM that acquired it, not to the id
 * or to any other number the caller supplies - ctx_id is a client hint recorded
 * for the debugfs listing and authorises nothing.
 *
 * own/vm/ctx/pasid are written only under sema_mgr->lock, and so is the match
 * in loonggpu_sema_free(): matching outside the lock and resetting inside it
 * would let a concurrent GET move the slot between the two.
 */

static void loonggpu_sema_reset_locked(struct loonggpu_device *adev, unsigned id)
{
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;
	struct loonggpu_hw_sema *sema = &sema_mgr->sema[id];

	lockdep_assert_held(&sema_mgr->lock);
	sema->own = false;
	sema->pasid = 0ULL;
	sema->ctx = 0ULL;
	sema->vm = NULL;
}

static void loonggpu_sema_reset(struct loonggpu_device *adev, unsigned id)
{
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;

	mutex_lock(&sema_mgr->lock);
	loonggpu_sema_reset_locked(adev, id);
	mutex_unlock(&sema_mgr->lock);
}

static int loonggpu_sema_check_id(struct loonggpu_device *adev, u64 id)
{
	if (id >= adev->hw_sema_mgr.num_ids)
		return -EINVAL;

	return 0;
}

static int loonggpu_sema_grab_new(struct loonggpu_device *adev,
			       struct loonggpu_vm *vm,
			       struct drm_loonggpu_hw_sema *drm_sema)
{
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;
	struct loonggpu_hw_sema *idle;
	struct loonggpu_hw_sema *slot = NULL;
	unsigned int id = 0;

	mutex_lock(&sema_mgr->lock);

	list_for_each_entry(idle, &sema_mgr->sema_list, list) {
		if (idle->own)
			continue;
		slot = idle;
		break;
	}

	if (!slot) {
		mutex_unlock(&sema_mgr->lock);
		drm_sema->id = ~0ULL;
		return -ENODATA;
	}

	if (vm) {
		loonggpu_vm_set_task_info(vm);
		slot->pasid = vm->pasid;
		slot->vm = vm;
	}

	slot->ctx = drm_sema->ctx_id;
	slot->own = true;
	id = slot - sema_mgr->sema;

	mutex_unlock(&sema_mgr->lock);

	drm_sema->id = id;

	return 0;
}

/*
 * Release one semaphore.  Only the VM that holds the slot may release it:
 * -EINVAL says the slot is not held at all, -EPERM that another VM holds it.
 */
static int loonggpu_sema_put(struct loonggpu_device *adev, struct loonggpu_vm *vm,
			     struct drm_loonggpu_hw_sema *drm_sema)
{
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;
	struct loonggpu_hw_sema *sema;
	int r;

	r = loonggpu_sema_check_id(adev, drm_sema->id);
	if (r)
		return r;

	mutex_lock(&sema_mgr->lock);

	sema = &sema_mgr->sema[drm_sema->id];
	if (!sema->own)
		r = -EINVAL;
	else if (sema->vm != vm)
		r = -EPERM;
	else {
		loonggpu_sema_reset_locked(adev, (unsigned)drm_sema->id);
		r = 0;
	}

	mutex_unlock(&sema_mgr->lock);

	return r;
}

int loonggpu_hw_sema_op_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	int ret = 0;
	uint64_t ops;
	struct loonggpu_device *adev = dev->dev_private;
	struct drm_loonggpu_hw_sema  *drm_sema = data;
	struct loonggpu_fpriv *fpriv = filp->driver_priv;
	struct loonggpu_vm *vm = &fpriv->vm;

	ops = drm_sema->ops;

	switch (ops) {
	case LOONGGPU_HW_SEMA_GET:
		ret = loonggpu_sema_grab_new(adev, vm, drm_sema);
		break;
	case LOONGGPU_HW_SEMA_PUT:
		ret = loonggpu_sema_put(adev, vm, drm_sema);
		break;
	default:
		ret = -EINVAL;
		break;
	}

	return ret;
}

void loonggpu_sema_free(struct loonggpu_device *adev, struct loonggpu_vm *vm)
{
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;
	struct loonggpu_hw_sema *hw_sema;
	unsigned int i;

	/*
	 * sema_list is a walk over the sema array; match and reset in one
	 * critical section so a GET racing this cannot claim the slot between
	 * the two.
	 */
	mutex_lock(&sema_mgr->lock);
	for (i = 0; i < sema_mgr->num_ids; ++i) {
		hw_sema = &sema_mgr->sema[i];
		if (hw_sema->own && hw_sema->vm == vm)
			loonggpu_sema_reset_locked(adev, i);
	}
	mutex_unlock(&sema_mgr->lock);
}

int loonggpu_hw_sema_mgr_init(struct loonggpu_device *adev)
{
	unsigned i;

	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;

	/* TODO: take the id count from the EC instead of a driver constant. */
	sema_mgr->num_ids = LOONGGPU_NUM_SEMA;

	mutex_init(&sema_mgr->lock);
	INIT_LIST_HEAD(&sema_mgr->sema_list);

	for (i = 0; i < sema_mgr->num_ids; ++i) {
		loonggpu_sema_reset(adev, i);
		list_add_tail(&sema_mgr->sema[i].list, &sema_mgr->sema_list);
	}

	return 0;
}

void loonggpu_hw_sema_mgr_fini(struct loonggpu_device *adev)
{
	unsigned i;
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;

	/*
	 * Reset before mutex_destroy(): loonggpu_sema_reset_locked() asserts the
	 * same lock, and locking a destroyed mutex faults.
	 */
	mutex_lock(&sema_mgr->lock);
	for (i = 0; i < LOONGGPU_NUM_SEMA; ++i)
		loonggpu_sema_reset_locked(adev, i);
	mutex_unlock(&sema_mgr->lock);

	mutex_destroy(&sema_mgr->lock);
}




#if defined(CONFIG_DEBUG_FS)

static int loonggpu_debugfs_sema_info(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_hw_sema_mgr *sema_mgr = &adev->hw_sema_mgr;
	struct loonggpu_hw_sema *sema;


	mutex_lock(&sema_mgr->lock);

	rcu_read_lock();
	list_for_each_entry(sema, &sema_mgr->sema_list, list) {

		if (sema->own) {

			if (sema->vm) {
				struct loonggpu_task_info task_info;
				loonggpu_vm_get_task_info(adev, sema->pasid, &task_info);
				seq_printf(m, "pid %8d process:%s \t",
					   task_info.pid,
					   task_info.task_name);
			}

			seq_printf(m, "id %d \tctx_id %d\n",
				   (u32)(sema - sema_mgr->sema), sema->ctx);

		} else
			seq_printf(m, "id %d available\n", (u32)(sema - sema_mgr->sema));

	}

	rcu_read_unlock();

	mutex_unlock(&sema_mgr->lock);

	return 0;
}

static const struct drm_info_list loonggpu_debugfs_sema_list[] = {
	{"loonggpu_hw_sema_info", &loonggpu_debugfs_sema_info, 0, NULL},
};
#endif
int loonggpu_debugfs_sema_init(struct loonggpu_device *adev)
{
#if defined(CONFIG_DEBUG_FS)
	return loonggpu_debugfs_add_files(adev, loonggpu_debugfs_sema_list, 1);
#endif
	return 0;
}
