#include <linux/kthread.h>
#include <linux/debugfs.h>
#include <linux/pci.h>
#include <linux/uaccess.h>
#include <linux/pm_runtime.h>
#include <linux/poll.h>
#include <drm/drm_debugfs.h>
#include "loonggpu.h"
#include "loonggpu_helper.h"
#include "loonggpu_gtt_mgr_helper.h"

/*
 * Is the per-minor debugfs root there yet?  drm_dev_register() calls the
 * driver's load hook before it registers the minors, and the minors' debugfs
 * directories are created by that registration, so a component registered from
 * inside load has no root to create its files in.
 */
static bool loonggpu_debugfs_ready(struct loonggpu_device *adev)
{
	return adev->ddev && adev->ddev->primary &&
	       adev->ddev->primary->debugfs_root;
}

static void loonggpu_debugfs_create_gpu_reset(struct loonggpu_device *adev);

/**
 * loonggpu_debugfs_create_pending - create the files whose root now exists
 *
 * @adev: device whose components were registered before the root existed
 *
 * Called once after drm_dev_register() returned.  Components whose root was
 * already available when they were registered are skipped, so calling this more
 * than once is harmless.
 */
void loonggpu_debugfs_create_pending(struct loonggpu_device *adev)
{
#if defined(CONFIG_DEBUG_FS)
	unsigned i;

	if (!loonggpu_debugfs_ready(adev))
		return;

	/* The manual recovery trigger is a write file and cannot ride the
	 * drm_info_list path below, so it is created here. */
	loonggpu_debugfs_create_gpu_reset(adev);

	for (i = 0; i < adev->debugfs_count; i++) {
		if (adev->debugfs[i].created)
			continue;
		drm_debugfs_create_files(adev->debugfs[i].files,
					 adev->debugfs[i].num_files,
					 adev->ddev->primary->debugfs_root,
					 adev->ddev->primary);
		adev->debugfs[i].created = true;
	}
#endif
}


/**
 * loonggpu_debugfs_add_files - Add simple debugfs entries
 *
 * @adev:  Device to attach debugfs entries to
 * @files:  Array of function callbacks that respond to reads
 * @nfiles: Number of callbacks to register
 *
 * The component is remembered whether or not the debugfs root exists yet: the
 * files are created now if it does, and otherwise by
 * loonggpu_debugfs_create_pending() after drm_dev_register().
 */
int loonggpu_debugfs_add_files(struct loonggpu_device *adev,
			     const struct drm_info_list *files,
			     unsigned nfiles)
{
	unsigned i;

	for (i = 0; i < adev->debugfs_count; i++) {
		if (adev->debugfs[i].files == files) {
			/* Already registered */
			return 0;
		}
	}

	i = adev->debugfs_count + 1;
	if (i > LOONGGPU_DEBUGFS_MAX_COMPONENTS) {
		DRM_ERROR("Reached maximum number of debugfs components.\n");
		return -ENOSPC;
	}
	adev->debugfs[adev->debugfs_count].files = files;
	adev->debugfs[adev->debugfs_count].num_files = nfiles;
	adev->debugfs_count = i;
#if defined(CONFIG_DEBUG_FS)
	if (loonggpu_debugfs_ready(adev)) {
		drm_debugfs_create_files(files, nfiles,
					 adev->ddev->primary->debugfs_root,
					 adev->ddev->primary);
		adev->debugfs[adev->debugfs_count - 1].created = true;
	}
#endif
	return 0;
}

/*
 * The manual recovery trigger.
 *
 * A fault lets the IP blocks choose the reset path, which on this chip is
 * always the per-pipe one, so the full and soft paths are otherwise
 * unreachable.  Writing "full" or "soft" sets the path the next recovery is
 * asked to take and schedules the same work item the fault path uses, so the
 * trigger can only choose among the paths loonggpu_device_reset() already has;
 * anything else clears the request.  Reading reports what was requested and
 * what the last reset recorded.
 */
static ssize_t loonggpu_debugfs_gpu_reset_write(struct file *f,
						const char __user *buf,
						size_t len, loff_t *off)
{
	struct loonggpu_device *adev = file_inode(f)->i_private;
	char tmp[16];

	if (!adev)
		return -ENODEV;
	if (len == 0 || len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';

	if (!strncmp(tmp, "full", 4))
		adev->reset_force_path = LOONGGPU_RESET_PATH_FULL;
	else if (!strncmp(tmp, "soft", 4))
		adev->reset_force_path = LOONGGPU_RESET_PATH_SOFT;
	else
		adev->reset_force_path = LOONGGPU_RESET_PATH_NONE;

	if (adev->reset_force_path == LOONGGPU_RESET_PATH_NONE)
		return len;

	/* Name the device: the trigger is per device, not per module. */
	pr_info("loonggpu: trigger %s force=%d\n",
		dev_name(adev->dev), adev->reset_force_path);

	schedule_work(&adev->reset_work);
	return len;
}

static int loonggpu_debugfs_gpu_reset_show(struct seq_file *m, void *unused)
{
	struct loonggpu_device *adev = m->private;

	if (!adev)
		return -ENODEV;
	seq_printf(m, "requested=%d\nlast_path=%d\n",
		   adev->reset_force_path, adev->reset_proof.path);
	return 0;
}

static int loonggpu_debugfs_gpu_reset_open(struct inode *inode,
					   struct file *file)
{
	return single_open(file, loonggpu_debugfs_gpu_reset_show,
			   inode->i_private);
}

static const struct file_operations loonggpu_debugfs_gpu_reset_fops = {
	.owner = THIS_MODULE,
	.open = loonggpu_debugfs_gpu_reset_open,
	.read = seq_read,
	.write = loonggpu_debugfs_gpu_reset_write,
	.llseek = seq_lseek,
	.release = single_release,
};

/**
 * loonggpu_debugfs_create_gpu_reset - create the manual recovery trigger
 *
 * @adev: device to create the file for
 *
 * Needs the minor's debugfs root, so it runs after drm_dev_register() (see
 * loonggpu_debugfs_create_pending); the file is created once.
 */
static void loonggpu_debugfs_create_gpu_reset(struct loonggpu_device *adev)
{
	if (adev->debugfs_gpu_reset)
		return;
	adev->debugfs_gpu_reset =
		debugfs_create_file("loonggpu_gpu_reset", S_IFREG | S_IRUGO | S_IWUSR,
				    adev->ddev->primary->debugfs_root, adev,
				    &loonggpu_debugfs_gpu_reset_fops);
}

#if defined(CONFIG_DEBUG_FS)

/**
 * loonggpu_debugfs_regs_read - Callback for reading MMIO registers
 */
static ssize_t loonggpu_debugfs_regs_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	struct loonggpu_device *adev = file_inode(f)->i_private;

	dev_err(adev->dev, "%s Not Implement\n", __func__);

	return -EINVAL;
}

/**
 * loonggpu_debugfs_regs_write - Callback for writing MMIO registers
 */
static ssize_t loonggpu_debugfs_regs_write(struct file *f, const char __user *buf,
					 size_t size, loff_t *pos)
{
	struct loonggpu_device *adev = file_inode(f)->i_private;

	dev_err(adev->dev, "%s Not Implement\n", __func__);

	return -EINVAL;
}

/**
 * loonggpu_debugfs_gca_config_read - Read from gfx config data
 *
 * @f: open file handle
 * @buf: User buffer to store read data in
 * @size: Number of bytes to read
 * @pos:  Offset to seek to
 *
 * This file gives access to configuration data in a somewhat
 * stable fashion.  The format is a series of DWORDs with the first
 * indicating which revision it is.  New content is appended to the
 * end so that older software can still read the data.
 */

static ssize_t loonggpu_debugfs_gca_config_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	struct loonggpu_device *adev = file_inode(f)->i_private;
	ssize_t result = 0;
	int r;
	uint32_t *config, no_regs = 0;

	if (size & 0x3 || *pos & 0x3)
		return -EINVAL;

	config = kmalloc_array(256, sizeof(*config), GFP_KERNEL);
	if (!config)
		return -ENOMEM;

	/* version, increment each time something is added */
	config[no_regs++] = 3;
	config[no_regs++] = adev->gfx.config.max_shader_engines;
	config[no_regs++] = adev->gfx.config.max_tile_pipes;
	config[no_regs++] = adev->gfx.config.max_cu_per_sh;
	config[no_regs++] = adev->gfx.config.max_sh_per_se;
	config[no_regs++] = adev->gfx.config.max_backends_per_se;
	config[no_regs++] = adev->gfx.config.max_texture_channel_caches;
	config[no_regs++] = adev->gfx.config.max_gprs;
	config[no_regs++] = adev->gfx.config.max_gs_threads;
	config[no_regs++] = adev->gfx.config.max_hw_contexts;
	config[no_regs++] = adev->gfx.config.sc_prim_fifo_size_frontend;
	config[no_regs++] = adev->gfx.config.sc_prim_fifo_size_backend;
	config[no_regs++] = adev->gfx.config.sc_hiz_tile_fifo_size;
	config[no_regs++] = adev->gfx.config.sc_earlyz_tile_fifo_size;
	config[no_regs++] = adev->gfx.config.num_tile_pipes;
	config[no_regs++] = adev->gfx.config.backend_enable_mask;
	config[no_regs++] = adev->gfx.config.mem_max_burst_length_bytes;
	config[no_regs++] = adev->gfx.config.mem_row_size_in_kb;
	config[no_regs++] = adev->gfx.config.shader_engine_tile_size;
	config[no_regs++] = adev->gfx.config.num_gpus;
	config[no_regs++] = adev->gfx.config.multi_gpu_tile_size;
	config[no_regs++] = adev->gfx.config.mc_arb_ramcfg;
	config[no_regs++] = adev->gfx.config.gb_addr_config;
	config[no_regs++] = adev->gfx.config.num_rbs;

	/* rev==2 */
	config[no_regs++] = adev->family;

	/* rev==3 */
	config[no_regs++] = adev->pdev->device;
	config[no_regs++] = adev->pdev->revision;
	config[no_regs++] = adev->pdev->subsystem_device;
	config[no_regs++] = adev->pdev->subsystem_vendor;

	while (size && (*pos < no_regs * 4)) {
		uint32_t value;

		value = config[*pos >> 2];
		r = put_user(value, (uint32_t *)buf);
		if (r) {
			kfree(config);
			return r;
		}

		result += 4;
		buf += 4;
		*pos += 4;
		size -= 4;
	}

	kfree(config);
	return result;
}

/**
 * loonggpu_debugfs_sensor_read - Read from the powerplay sensors
 *
 * @f: open file handle
 * @buf: User buffer to store read data in
 * @size: Number of bytes to read
 * @pos:  Offset to seek to
 */
static ssize_t loonggpu_debugfs_sensor_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	return -EINVAL;
}

/** loonggpu_debugfs_wave_read - Read WAVE STATUS data
 *
 * @f: open file handle
 * @buf: User buffer to store read data in
 * @size: Number of bytes to read
 * @pos:  Offset to seek to
 *
 * The offset being sought changes which wave that the status data
 * will be returned for.  The bits are used as follows:
 *
 * Bits 0..6: 	Byte offset into data
 * Bits 7..14:	SE selector
 * Bits 15..22:	SH/SA selector
 * Bits 23..30: CU/{WGP+SIMD} selector
 * Bits 31..36: WAVE ID selector
 * Bits 37..44: SIMD ID selector
 *
 * The returned data begins with one DWORD of version information
 * Followed by WAVE STATUS registers relevant to the GFX IP version
 * being used.  See gfx_read_wave_data() for an example output.
 */
static ssize_t loonggpu_debugfs_wave_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	struct loonggpu_device *adev = f->f_inode->i_private;
	int r, x;
	ssize_t result = 0;
	uint32_t offset, se, sh, cu, wave, simd, data[32];

	if (size & 3 || *pos & 3)
		return -EINVAL;

	/* decode offset */
	offset = (*pos & GENMASK_ULL(6, 0));
	se = (*pos & GENMASK_ULL(14, 7)) >> 7;
	sh = (*pos & GENMASK_ULL(22, 15)) >> 15;
	cu = (*pos & GENMASK_ULL(30, 23)) >> 23;
	wave = (*pos & GENMASK_ULL(36, 31)) >> 31;
	simd = (*pos & GENMASK_ULL(44, 37)) >> 37;

	/* switch to the specific se/sh/cu */
	mutex_lock(&adev->grbm_idx_mutex);

	x = 0;
	if (adev->gfx.funcs->read_wave_data)
		adev->gfx.funcs->read_wave_data(adev, simd, wave, data, &x);

	mutex_unlock(&adev->grbm_idx_mutex);

	if (!x)
		return -EINVAL;

	while (size && (offset < x * 4)) {
		uint32_t value;

		value = data[offset >> 2];
		r = put_user(value, (uint32_t *)buf);
		if (r)
			return r;

		result += 4;
		buf += 4;
		offset += 4;
		size -= 4;
	}

	return result;
}

/** loonggpu_debugfs_gpr_read - Read wave gprs
 *
 * @f: open file handle
 * @buf: User buffer to store read data in
 * @size: Number of bytes to read
 * @pos:  Offset to seek to
 *
 * The offset being sought changes which wave that the status data
 * will be returned for.  The bits are used as follows:
 *
 * Bits 0..11:	Byte offset into data
 * Bits 12..19:	SE selector
 * Bits 20..27:	SH/SA selector
 * Bits 28..35: CU/{WGP+SIMD} selector
 * Bits 36..43: WAVE ID selector
 * Bits 44..51: SIMD ID selector
 * Bits 52..59: Thread selector
 * Bits 60..61: Bank selector (VGPR=0,SGPR=1)
 *
 * The return data comes from the SGPR or VGPR register bank for
 * the selected operational unit.
 */
static ssize_t loonggpu_debugfs_gpr_read(struct file *f, char __user *buf,
					size_t size, loff_t *pos)
{
	struct loonggpu_device *adev = f->f_inode->i_private;
	int r;
	ssize_t result = 0;
	uint32_t offset, se, sh, cu, wave, simd, thread, bank, *data;

	if (size & 3 || *pos & 3)
		return -EINVAL;

	/* decode offset */
	offset = *pos & GENMASK_ULL(11, 0);
	se = (*pos & GENMASK_ULL(19, 12)) >> 12;
	sh = (*pos & GENMASK_ULL(27, 20)) >> 20;
	cu = (*pos & GENMASK_ULL(35, 28)) >> 28;
	wave = (*pos & GENMASK_ULL(43, 36)) >> 36;
	simd = (*pos & GENMASK_ULL(51, 44)) >> 44;
	thread = (*pos & GENMASK_ULL(59, 52)) >> 52;
	bank = (*pos & GENMASK_ULL(61, 60)) >> 60;

	data = kcalloc(1024, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	/* switch to the specific se/sh/cu */
	mutex_lock(&adev->grbm_idx_mutex);

	if (bank == 0) {
		if (adev->gfx.funcs->read_wave_vgprs)
			adev->gfx.funcs->read_wave_vgprs(adev, simd, wave, thread, offset, size>>2, data);
	} else {
		if (adev->gfx.funcs->read_wave_sgprs)
			adev->gfx.funcs->read_wave_sgprs(adev, simd, wave, offset, size>>2, data);
	}

	mutex_unlock(&adev->grbm_idx_mutex);

	/* data[] holds 1024 entries and both the offset and the count come
	 * from userspace.  The callbacks above are given that count and are
	 * expected to bound their own writes; bound the copy back here. */
	if (offset >= 1024) {
		result = 0;
		goto err;
	}
	if (size > (ssize_t)((1024 - offset) * sizeof(*data)))
		size = (1024 - offset) * sizeof(*data);

	while (size) {
		uint32_t value;

		value = data[offset++];
		r = put_user(value, (uint32_t *)buf);
		if (r) {
			result = r;
			goto err;
		}

		result += 4;
		buf += 4;
		size -= 4;
	}

err:
	kfree(data);
	return result;
}

static const struct file_operations loonggpu_debugfs_regs_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_regs_read,
	.write = loonggpu_debugfs_regs_write,
	.llseek = default_llseek
};

static const struct file_operations loonggpu_debugfs_gca_config_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_gca_config_read,
	.llseek = default_llseek
};

static const struct file_operations loonggpu_debugfs_sensors_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_sensor_read,
	.llseek = default_llseek
};

static const struct file_operations loonggpu_debugfs_wave_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_wave_read,
	.llseek = default_llseek
};
static const struct file_operations loonggpu_debugfs_gpr_fops = {
	.owner = THIS_MODULE,
	.read = loonggpu_debugfs_gpr_read,
	.llseek = default_llseek
};

static const struct file_operations *debugfs_regs[] = {
	&loonggpu_debugfs_regs_fops,
	&loonggpu_debugfs_gca_config_fops,
	&loonggpu_debugfs_sensors_fops,
	&loonggpu_debugfs_wave_fops,
	&loonggpu_debugfs_gpr_fops,
};

static const char *debugfs_regs_names[] = {
	"loonggpu_regs",
	"loonggpu_gca_config",
	"loonggpu_sensors",
	"loonggpu_wave",
	"loonggpu_gpr",
};

/**
 * loonggpu_debugfs_regs_init - initialize the register access files
 *
 * @adev: The device to attach the debugfs entries to
 */
int loonggpu_debugfs_regs_init(struct loonggpu_device *adev)
{
	struct drm_minor *minor = adev->ddev->primary;
	struct dentry *ent, *root = minor->debugfs_root;
	unsigned i, j;

	for (i = 0; i < ARRAY_SIZE(debugfs_regs); i++) {
		ent = debugfs_create_file(debugfs_regs_names[i],
					  S_IFREG | S_IRUGO, root,
					  adev, debugfs_regs[i]);
		if (IS_ERR(ent)) {
			for (j = 0; j < i; j++) {
				debugfs_remove(adev->debugfs_regs[j]);
				adev->debugfs_regs[j] = NULL;
			}
			return PTR_ERR(ent);
		}

		if (!i)
			i_size_write(ent->d_inode, adev->rmmio_size);
		adev->debugfs_regs[i] = ent;
	}

	return 0;
}

void loonggpu_debugfs_regs_cleanup(struct loonggpu_device *adev)
{
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(debugfs_regs); i++) {
		if (adev->debugfs_regs[i]) {
			debugfs_remove(adev->debugfs_regs[i]);
			adev->debugfs_regs[i] = NULL;
		}
	}
}

static int loonggpu_debugfs_test_ib(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	int r = 0;

	seq_printf(m, "run ib test:\n");
	r = loonggpu_ib_ring_tests(adev);
	if (r)
		seq_printf(m, "ib ring tests failed (%d).\n", r);
	else
		seq_printf(m, "ib ring tests passed.\n");

	return 0;
}

static int loonggpu_debugfs_test_ring(struct seq_file *m, void *data)
{

	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_ring *ring;
	int r = 0, i;

	seq_printf(m, "run ring test:\n");

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		ring = adev->rings[i];
		if (!ring || !ring->ready)
			continue;

		r = loonggpu_ring_test_ring(ring);
		if (r) {
			seq_printf(m, "%s ring tests failed (%d).\n", ring->name, r);
			DRM_ERROR("loonggpu: failed testing IB on %s ring (%d).\n", ring->name, i);
		}
		else
			seq_printf(m, "%s ring tests passed.\n", ring->name);
	}

	return 0;
}

static int loonggpu_debugfs_test_xdma(struct seq_file *m, void *data)
{

	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_ring *ring;
	int r = 0, i;

	seq_printf(m, "run xdma test:\n");
	for (i = 0; i < adev->xdma.num_instances; i++) {
		ring = &adev->xdma.instance[i].ring;
		r = loonggpu_ring_test_xdma(ring, msecs_to_jiffies(5000));
		if (r)
			seq_printf(m, "%s ring tests failed (%d).\n", ring->name, r);
		else
			seq_printf(m, "%s ring tests passed.\n", ring->name);
	}

	return 0;
}

static int loonggpu_debugfs_test_bpipe(struct seq_file *m, void *data)
{

	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_ring *ring;
	int r = 0;

	seq_printf(m, "run bpipe test:\n");
	ring = &adev->bpipe.ring;
	r = loonggpu_ring_test_bpipe(ring, msecs_to_jiffies(5000));
	if (r)
		seq_printf(m, "%s ring tests failed (%d).\n", ring->name, r);
	else
		seq_printf(m, "%s ring tests passed.\n", ring->name);

	return 0;
}

static int loonggpu_debugfs_test_cs(struct seq_file *m, void *data)
{

	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	struct loonggpu_ring *ring;
	int r = 0, i;

	if (adev->family_type < CHIP_LG210) {
		seq_printf(m, "Only family_type >= CHIP_LG210 is supported.\n");
		return 0;
	}

	seq_printf(m, "run cs test:\n");

	for (i = 0; i < LOONGGPU_MAX_RINGS; ++i) {
		ring = adev->rings[i];
		if (!ring || !ring->ready)
			continue;

		r = loonggpu_ring_test_cs(ring, msecs_to_jiffies(5000));
		if (r) {
			seq_printf(m, "%s cs tests failed (%d).\n", ring->name, r);
			DRM_ERROR("loonggpu: failed testing cs on %s ring (%d).\n", ring->name, i);
		}
		else
			seq_printf(m, "%s cs tests passed.\n", ring->name);
	}

	return 0;
}

static int loonggpu_debugfs_test_gfx_tl_ib(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	int r = 0;

	if (adev->family_type < CHIP_LG210) {
		seq_printf(m, "Only family_type >= CHIP_LG210 is supported.\n");
		return 0;
	}

	seq_printf(m, "run gfx two level ib test:\n");
	r = loonggpu_ring_test_tl_ib(&adev->gfx.gfx_ring[0], msecs_to_jiffies(5000));
	if (r <= 0)
		seq_printf(m, "gfx ring two level ib tests failed (%d).\n", r);
	else
		seq_printf(m, "gfx ring two level ib test passed, spend time %dms\n", jiffies_to_msecs(msecs_to_jiffies(1000) * 5 - r));

	return 0;
}

static int loonggpu_debugfs_get_vbios_dump(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *) m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;

	seq_write(m, adev->bios, adev->bios_size);
	return 0;
}

static int loonggpu_debugfs_evict_vram(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;

	seq_printf(m, "(%d)\n", loonggpu_bo_evict_vram(adev));
	return 0;
}

static int loonggpu_debugfs_evict_gtt(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;

	seq_printf(m, "(%d)\n", lg_ttm_resource_manager_evict_all(adev, TTM_PL_TT));
	return 0;
}

/*
 * The zip meta buffer is diagnostic state, dumped here in text rather than
 * through an ioctl that would have to write it to a fixed path.
 */
static int loonggpu_debugfs_zip_meta(struct seq_file *m, void *data)
{
	struct drm_info_node *node = (struct drm_info_node *)m->private;
	struct drm_device *dev = node->minor->dev;
	struct loonggpu_device *adev = dev->dev_private;
	void *vaddr = NULL;
	const u8 *bytes;
	u32 i, size;
	int r;

	if (!adev->zip_meta.robj || !adev->zip_meta.table_size) {
		seq_printf(m, "no zip meta buffer\n");
		return 0;
	}

	r = loonggpu_bo_kmap(adev->zip_meta.robj, &vaddr);
	if (r || !vaddr) {
		seq_printf(m, "cannot map zip meta buffer (%d)\n", r);
		return 0;
	}

	bytes = vaddr;
	size = adev->zip_meta.table_size;
	seq_printf(m, "zip meta: %u bytes\n", size);
	for (i = 0; i < size; i++) {
		if (!(i % 16))
			seq_printf(m, "%08x:", i);
		seq_printf(m, " %02x", bytes[i]);
		if ((i % 16) == 15 || i + 1 == size)
			seq_putc(m, '\n');
	}

	loonggpu_bo_kunmap(adev->zip_meta.robj);
	return 0;
}

static const struct drm_info_list loonggpu_debugfs_list[] = {
	{"loonggpu_vbios", loonggpu_debugfs_get_vbios_dump},
	{"loonggpu_test_ib", &loonggpu_debugfs_test_ib},
	{"loonggpu_test_ring", &loonggpu_debugfs_test_ring},
	{"loonggpu_test_xdma", &loonggpu_debugfs_test_xdma},
	{"loonggpu_test_bpipe", &loonggpu_debugfs_test_bpipe},
	{"loonggpu_test_cs", &loonggpu_debugfs_test_cs},
	{"loonggpu_test_gfx_tl_ib", &loonggpu_debugfs_test_gfx_tl_ib},
	{"loonggpu_evict_vram", &loonggpu_debugfs_evict_vram},
	{"loonggpu_evict_gtt", &loonggpu_debugfs_evict_gtt},
	{"loonggpu_zip_meta", &loonggpu_debugfs_zip_meta},
};

int loonggpu_debugfs_init(struct loonggpu_device *adev)
{
	return loonggpu_debugfs_add_files(adev, loonggpu_debugfs_list,
					ARRAY_SIZE(loonggpu_debugfs_list));
}

#else
int loonggpu_debugfs_init(struct loonggpu_device *adev)
{
	return 0;
}
int loonggpu_debugfs_regs_init(struct loonggpu_device *adev)
{
	return 0;
}
void loonggpu_debugfs_regs_cleanup(struct loonggpu_device *adev) { }
#endif
