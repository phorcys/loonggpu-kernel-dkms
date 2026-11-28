// SPDX-License-Identifier: MIT
/* Actual access wrappers; device lifetime, PM and operation outcomes are shims. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>

#define __user
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
struct drm_device { int unused; };
struct loonggpu_device { struct drm_device drm; };
struct seq_file { void *private; };
struct inode { void *i_private; };
struct file { void *private_data; struct inode *f_inode; };

static bool unplugged, device_reader, reset_reader;
static int gate_error, cookie_value, operations, enters, exits;
static ssize_t operation_result;
static struct loonggpu_device device;
static bool admin = true, requested = true, claimable = true, claimed;
static int parse_error, recovery_error, recoveries;
#define CAP_SYS_ADMIN 21

static bool capable(int cap)
{
	assert(cap == CAP_SYS_ADMIN);
	return admin;
}

static int kstrtobool_from_user(const char *buf, size_t count, bool *value)
{
	assert(!device_reader && !reset_reader);
	*value = requested;
	return parse_error;
}

static bool loonggpu_reset_begin(struct loonggpu_device *adev)
{
	assert(adev == &device && device_reader && !reset_reader && !claimed);
	claimed = claimable;
	return claimed;
}

static int loonggpu_reset_recover(struct loonggpu_device *adev, void *bad, int error)
{
	assert(adev == &device && device_reader && !reset_reader && claimed);
	assert(!bad && error == -ECANCELED);
	recoveries++;
	claimed = false;
	return recovery_error;
}

static bool drm_dev_enter(struct drm_device *drm, int *cookie)
{
	assert(drm == &device.drm && !device_reader && !reset_reader);
	if (unplugged)
		return false;
	device_reader = true;
	*cookie = ++cookie_value;
	enters++;
	return true;
}

static void drm_dev_exit(int cookie)
{
	assert(device_reader && !reset_reader && cookie == cookie_value);
	device_reader = false;
	exits++;
}

static int loonggpu_reset_read_lock(struct loonggpu_device *adev)
{
	assert(adev == &device && device_reader && !reset_reader);
	if (gate_error)
		return gate_error;
	reset_reader = true;
	return 0;
}

static void loonggpu_reset_read_unlock(struct loonggpu_device *adev)
{
	assert(adev == &device && device_reader && reset_reader);
	reset_reader = false;
}

static ssize_t operation(void)
{
	assert(device_reader && reset_reader);
	operations++;
	return operation_result;
}

static int snapshots;
static void loonggpu_vm_dump_retirement(struct loonggpu_device *adev,
                                       struct seq_file *seq)
{
	assert(adev == &device && seq->private == &device);
	assert(device_reader && !reset_reader && admin);
	snapshots++;
}

#include "production.inc"

static ssize_t invoke(unsigned int entry)
{
	struct seq_file seq = { .private = &device };
	struct inode inode = { .i_private = &device };
	struct file file = { .private_data = &device, .f_inode = &inode };
	loff_t pos = 0;
	char byte = 0;

	switch (entry) {
	case 0:
		return loonggpu_state_show(&seq, NULL);
	case 1:
		return loonggpu_vbios_read(&file, &byte, 1, &pos);
	case 2:
		return loonggpu_bo_dump_write(&file, &byte, 1, &pos);
	case 3:
		return loonggpu_pt_show(&seq, NULL);
	case 4:
		return loonggpu_scanout_info_show(&seq, NULL);
	case 5:
		return loonggpu_scanout_open(&inode, &file);
	case 6:
		return loonggpu_vram_dump_read(&file, &byte, 1, &pos);
	case 7:
		return loonggpu_vram_dump_write(&file, &byte, 1, &pos);
	default:
		assert(false);
		return -EINVAL;
	}
}

int main(void)
{
	const int errors[] = {-EBUSY, -ENODEV, -EINTR};
	const int results[] = {-ENOMEM, -EFAULT, 0, 7};

	for (unsigned int entry = 0; entry < 8; entry++) {
		unplugged = true;
		assert(invoke(entry) == -ENODEV);
		assert(!operations && !device_reader && !reset_reader);
		assert(enters == exits);
		unplugged = false;
		for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
			gate_error = errors[i];
			assert(invoke(entry) == errors[i]);
			assert(!operations && !device_reader && !reset_reader);
			assert(enters == exits);
		}
		gate_error = 0;
		for (unsigned int i = 0; i < ARRAY_SIZE(results); i++) {
			operation_result = results[i];
			assert(invoke(entry) == results[i]);
			assert(operations == 1 && !device_reader && !reset_reader);
			assert(enters == exits);
			operations = 0;
		}
	}
	puts("PASS: eight entries reject unplug/PM/reset/interruption before access");
	puts("PASS: operation success/error preserve results and release both guards");
	struct file file = { .private_data = &device };
	loff_t pos = 0;
	admin = false;
	assert(loonggpu_recover_write(&file, "1", 1, &pos) == -EPERM);
	admin = true;
	assert(!loonggpu_recover_write(&file, "", 0, &pos));
	parse_error = -EFAULT;
	assert(loonggpu_recover_write(&file, NULL, 1, &pos) == -EFAULT);
	parse_error = -EINVAL;
	assert(loonggpu_recover_write(&file, "bad", 3, &pos) == -EINVAL);
	parse_error = 0;
	requested = false;
	assert(loonggpu_recover_write(&file, "0", 1, &pos) == -EINVAL);
	requested = true;
	unplugged = true;
	assert(loonggpu_recover_write(&file, "1", 1, &pos) == -ENODEV);
	unplugged = false;
	claimable = false;
	assert(loonggpu_recover_write(&file, "1", 1, &pos) == -EBUSY);
	assert(!recoveries && !device_reader && !reset_reader && enters == exits);
	claimable = true;
	for (unsigned i = 0; i < ARRAY_SIZE(results); i++) {
		recovery_error = results[i] < 0 ? results[i] : 0;
		assert(loonggpu_recover_write(&file, "1\n", 2, &pos) ==
		       (recovery_error ? recovery_error : 2));
		assert(recoveries == (int)i + 1 && !device_reader && !reset_reader);
		assert(!claimed && enters == exits && pos == 0);
	}
	puts("PASS: admin recovery checks input/unplug/claim, avoids reset reader and returns exact error");
	struct seq_file seq = { .private = &device };
	admin = false;
	assert(loonggpu_retirement_show(&seq, NULL) == -EPERM);
	assert(!snapshots);
	admin = true;
	unplugged = true;
	assert(loonggpu_retirement_show(&seq, NULL) == -ENODEV);
	assert(!snapshots);
	unplugged = false;
	for (unsigned int i = 0; i < ARRAY_SIZE(errors); i++) {
		gate_error = errors[i];
		assert(!loonggpu_retirement_show(&seq, NULL));
		assert(snapshots == (int)i + 1);
		assert(!device_reader && !reset_reader && enters == exits);
	}
	puts("PASS: admin host snapshot bypasses reset/PM/wedge gate, rejects unplug");
	return 0;
}
