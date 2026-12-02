// SPDX-License-Identifier: MIT
/* Reuse only the existing known XDMA packet, bounded producer and BO oracles. */
#define main loonggpu_binary_async_main
#include "loonggpu-bind-async.c"
#undef main

#define FIRST_POINT (UINT64_C(0x100000000) + 7)

static struct drm_loonggpu_sync timeline(uint32_t handle, uint64_t point)
{
	return (struct drm_loonggpu_sync){ .handle = handle,
					   .flags = DRM_LOONGGPU_SYNC_TIMELINE,
					   .point = point };
}

static void transfer(int fd, uint32_t src, uint64_t src_point, uint32_t dst,
		     uint64_t dst_point)
{
	struct drm_syncobj_transfer t = { .src_handle = src,
					  .dst_handle = dst,
					  .src_point = src_point,
					  .dst_point = dst_point };

	call(fd, DRM_IOCTL_SYNCOBJ_TRANSFER, &t,
	     "sync point transfer for test setup/readback");
}

static int point_fence(int fd, uint32_t sync, uint64_t point, uint32_t scratch)
{
	transfer(fd, sync, point, scratch, 0);
	return export_fence(fd, scratch);
}

static void point_query(int fd, uint32_t handle, uint64_t expected,
			bool submitted_point)
{
	uint64_t point = 0;
	struct drm_syncobj_timeline_array q = {
		.handles = (uintptr_t)&handle,
		.points = (uintptr_t)&point,
		.count_handles = 1,
		.flags = submitted_point ?
				 DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED :
				 0
	};

	call(fd, DRM_IOCTL_SYNCOBJ_QUERY, &q, "timeline query");
	printf("query submitted=%u point=%" PRIu64 " expected=%" PRIu64 "\n",
	       submitted_point, point, expected);
	if (point != expected)
		fail("timeline query mismatch");
}

static void native_bind(int fd, uint32_t vm, struct buffer b[5], bool unmap,
			uint32_t flags,
			   struct drm_loonggpu_sync *in, unsigned int ni,
			   struct drm_loonggpu_sync *out, unsigned int no)
{
	struct drm_loonggpu_vm_bind_op ops[4];
	unsigned int n = make_ops(ops, b, 0);

	if (unmap)
		for (unsigned int i = 0; i < n; i++)
			ops[i] = (struct drm_loonggpu_vm_bind_op){
				.op = DRM_LOONGGPU_VM_BIND_OP_UNMAP,
				.addr = b[i].va,
				.range = BO_SIZE
			};
	struct drm_loonggpu_vm_bind bind = { .vm_id = vm,
					     .flags = DRM_LOONGGPU_SUBMIT_SYNCS | flags,
					     .ops = (uintptr_t)ops,
					     .op_count = n,
					     .in_syncobjs = (uintptr_t)in,
					     .in_syncobj_count = ni,
					     .out_syncobjs = (uintptr_t)out,
					     .out_syncobj_count = no };
	int64_t start = now_ms();

	call(fd, DRM_IOCTL_LOONGGPU_VM_BIND, &bind, "native timeline bind");
	submitted = true;
	printf("native bind unmap=%u returned in %" PRId64 " ms\n", unmap,
	       now_ms() - start);
}

static void native_exec(int fd, uint32_t queue, bool copy,
			struct drm_loonggpu_sync *in, unsigned int ni,
			struct drm_loonggpu_sync *out, unsigned int no)
{
	struct drm_loonggpu_exec_ib ib = { .addr = IB_VA,
					   .size_dw = LOONGGPU_XDMA_PACKET_DW };
	struct drm_loonggpu_exec exec = { .queue_id = queue,
					  .flags = DRM_LOONGGPU_SUBMIT_SYNCS,
					  .ibs = copy ? (uintptr_t)&ib : 0,
					  .ib_count = copy ? 1 : 0,
					  .in_syncobjs = (uintptr_t)in,
					  .in_syncobj_count = ni,
					  .out_syncobjs = (uintptr_t)out,
					  .out_syncobj_count = no };
	int64_t start = now_ms();

	call(fd, DRM_IOCTL_LOONGGPU_EXEC, &exec, "native timeline EXEC");
	printf("native exec copy=%u returned in %" PRId64 " ms\n", copy,
	       now_ms() - start);
}

static void admission(int fd, uint32_t vm, uint32_t queue, uint32_t sync,
		      uint32_t scratch)
{
	struct drm_syncobj_array signal = { .handles = (uintptr_t)&scratch,
					    .count_handles = 1 };

	call(fd, DRM_IOCTL_SYNCOBJ_SIGNAL, &signal, "seed binary stub");
	transfer(fd, scratch, 0, sync, FIRST_POINT);
	for (unsigned int engine = 0; engine < 2; engine++) {
		for (unsigned int scenario = 0; scenario < 10; scenario++) {
			struct drm_loonggpu_sync in =
				timeline(sync, FIRST_POINT);
			struct drm_loonggpu_sync out[2] = {
				timeline(sync, FIRST_POINT + 1),
				timeline(sync, FIRST_POINT + 2)
			};
			unsigned int no = 1, flags = DRM_LOONGGPU_SUBMIT_SYNCS;
			int expected_errno = EINVAL;

			switch (scenario) {
			case 0:
				in.point++;
				break; /* nonexistent point on a populated chain */
			case 1:
				in.point = 0;
				break;
			case 2:
				in.flags = 0;
				break;
			case 3:
				in.flags = 2;
				break;
			case 4:
				in.handle = UINT32_MAX;
				expected_errno = ENOENT;
				break;
			case 5:
				out[0].point = 0;
				break;
			case 6:
				out[0].flags = 0;
				break;
			case 7:
				out[0].handle = UINT32_MAX;
				expected_errno = ENOENT;
				break;
			case 8:
				no = 2;
				break;
			case 9:
				flags |= 2;
				break;
			}
			struct drm_loonggpu_vm_bind bind = {
				.vm_id = vm,
				.flags = flags,
				.in_syncobjs = (uintptr_t)&in,
				.in_syncobj_count = 1,
				.out_syncobjs = (uintptr_t)out,
				.out_syncobj_count = no
			};
			struct drm_loonggpu_exec exec = {
				.queue_id = queue,
				.flags = flags,
				.in_syncobjs = (uintptr_t)&in,
				.in_syncobj_count = 1,
				.out_syncobjs = (uintptr_t)out,
				.out_syncobj_count = no
			};
			int ret = ioctl(fd,
					engine ? DRM_IOCTL_LOONGGPU_EXEC :
						 DRM_IOCTL_LOONGGPU_VM_BIND,
					engine ? (void *)&exec : (void *)&bind);
			int error = errno;

			printf("admission engine=%u scenario=%u ret=%d errno=%d expected=%d\n",
			       engine, scenario, ret, error, expected_errno);
			if (ret != -1 || error != expected_errno)
				fail("invalid native sync accepted or wrong errno");
			point_query(fd, sync, FIRST_POINT, true);
		}
	}
}

int main(int argc, char **argv)
{
	bool sync_copy = argc == 4 && !strcmp(argv[2], "timeline-sync-copy");
	bool exec_errors = argc == 4 && !strcmp(argv[2], "timeline-exec-error");
	bool errors = exec_errors ||
		      (argc == 4 && !strcmp(argv[2], "timeline-late-error"));
	bool negative = argc == 4 && !strcmp(argv[2], "timeline-admission");
	struct drm_loonggpu_vm_create vm = { 0 };
	struct drm_loonggpu_queue_create queue[2] = {
		{ .type = DRM_LOONGGPU_QUEUE_XDMA },
		{ .type = DRM_LOONGGPU_QUEUE_XDMA }
	};
	struct buffer b[5] = { { .va = SRC_VA },
			       { .va = DST_VA },
			       { .va = IB_VA },
			       { .va = 0x20300000 },
			       { 0 } };
	_Alignas(uint32_t) uint8_t expected[5][BO_SIZE];
	uint32_t sync[8];
	struct gate gates[2];
	int files[8], nf = 0;

	if (argc != 4 || (!errors && !negative && !sync_copy &&
			  strcmp(argv[2], "timeline-copy")))
		return 2;
	setvbuf(stdout, NULL, _IONBF, 0);
	alarm(25);
	int fd = open(argv[1], O_RDWR | O_CLOEXEC),
	    dir = open(argv[3], O_DIRECTORY | O_RDONLY);

	if (fd < 0 || dir < 0)
		fail("open");
	uint64_t features = DRM_LOONGGPU_FEATURE_TIMELINE_SYNCS |
			    DRM_LOONGGPU_FEATURE_VM_BIND |
			    DRM_LOONGGPU_FEATURE_XDMA_QUEUE;

	if (!negative && !sync_copy)
		features |= DRM_LOONGGPU_FEATURE_ASYNC_BIND;
	if ((query(fd, DRM_LOONGGPU_PARAM_FEATURES) & features) != features ||
	    query(fd, DRM_LOONGGPU_PARAM_FAMILY) != 1 ||
	    query(fd, DRM_LOONGGPU_PARAM_GPU_PAGE_SIZE) != PAGE_BYTES)
		fail("requires native timeline LG200 XDMA");
	call(fd, DRM_IOCTL_LOONGGPU_VM_CREATE, &vm, "VM_CREATE");
	if (vm.va_gpu_base || vm.va_size < IB_VA + BO_SIZE)
		fail("client page tables");
	for (unsigned int i = 0; i < 2; i++) {
		queue[i].vm_id = vm.vm_id;
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_CREATE, &queue[i],
		     "QUEUE_CREATE");
	}
	for (unsigned int i = 0; i < 8; i++)
		sync[i] = sync_create(fd);
	/* sync0/1 binary producer gates; sync2 timeline input; sync3 output timeline;
	 * sync4 binary output; sync5 point-export scratch; sync6 independent output. */
	if (!negative && !sync_copy) {
		gates[0] = gate_start(fd, sync[0]);
		if (!errors)
			gates[1] = gate_start(fd, sync[1]);
		transfer(fd, sync[0], 0, sync[2], FIRST_POINT);
	}
	for (unsigned int i = 0; i < 5; i++)
		create_buffer(fd, &b[i]);
	prepare(b, expected);
	snapshot(dir, b, expected, "before");
	snapshot_pt(dir, "before");
	if (negative) {
		admission(fd, vm.vm_id, queue[0].queue_id, sync[3], sync[5]);
	} else if (sync_copy) {
		struct drm_loonggpu_sync in =
			timeline(sync[3], FIRST_POINT + 1);
		struct drm_loonggpu_sync out = in;

		native_bind(fd, vm.vm_id, b, false, 0, NULL, 0, &out, 1);
		files[nf++] =
			point_fence(fd, sync[3], FIRST_POINT + 1, sync[5]);
		completed(files[nf - 1], 1, "synchronous native MAP");
		out = timeline(sync[3], FIRST_POINT + 2);
		native_exec(fd, queue[0].queue_id, true, &in, 1, &out, 1);
		files[nf++] =
			point_fence(fd, sync[3], FIRST_POINT + 2, sync[5]);
		completed(files[nf - 1], 1, "synchronous-path native EXEC");
		memcpy(expected[1], expected[0], BO_SIZE);
		in = out;
		out = timeline(sync[3], FIRST_POINT + 3);
		native_bind(fd, vm.vm_id, b, true, 0, &in, 1, &out, 1);
		files[nf++] =
			point_fence(fd, sync[3], FIRST_POINT + 3, sync[5]);
		completed(files[nf - 1], 1, "synchronous native UNMAP");
		point_query(fd, sync[3], FIRST_POINT + 3, false);
	} else {
		struct drm_loonggpu_sync in[2] = {
			timeline(sync[2], FIRST_POINT), { 0 }
		};
		struct drm_loonggpu_sync out[2] = { timeline(sync[3],
							     FIRST_POINT + 1),
							    { .handle = sync[4] } };

		native_bind(fd, vm.vm_id, b, false, DRM_LOONGGPU_VM_BIND_ASYNC,
			    in, exec_errors ? 0 : 1,
			    out, 2);
		files[nf++] =
			point_fence(fd, sync[3], FIRST_POINT + 1, sync[5]);
		files[nf++] = export_fence(fd, sync[4]);
		if (exec_errors)
			completed(files[1], 1, "initial native MAP");
		in[0] = exec_errors ? timeline(sync[2], FIRST_POINT) :
				      timeline(sync[3], FIRST_POINT + 1);
		in[1] = (struct drm_loonggpu_sync){ .handle = sync[1] };
		out[0] = timeline(sync[3], FIRST_POINT + 2);
		out[1] = (struct drm_loonggpu_sync){ .handle = sync[7] };
		native_exec(fd, queue[0].queue_id, true, in, errors ? 1 : 2,
			    out, 2);
		files[nf++] =
			point_fence(fd, sync[3], FIRST_POINT + 2, sync[5]);
		files[nf++] = export_fence(fd, sync[7]);
		/* Reset the source timeline after admission: the captured input must survive. */
		struct drm_syncobj_array reset = {
			.handles = (uintptr_t)&sync[2], .count_handles = 1
		};

		call(fd, DRM_IOCTL_SYNCOBJ_RESET, &reset,
		     "reset captured source timeline");
		if (exec_errors)
			pending(files + 2, nf - 2, "native EXEC");
		else
			pending(files, nf, "native MAP and dependent EXEC");
		snapshot(dir, b, expected, "pending");
		point_query(fd, sync[3], FIRST_POINT + 2, true);
		gate_finish(&gates[0], errors ? 'e' : 'g');
		if (!exec_errors) {
			completed(files[1], errors ? -ENOENT : 1,
				  "native mapping binary output");
			if (!errors)
				completed(files[0], 1, "native mapping timeline output");
		}
		if (!errors) {
			/* Another queue must depend on the earlier point, not the pending head. */
			in[0] = timeline(sync[3], FIRST_POINT + 1);
			out[0] = timeline(sync[6], FIRST_POINT + 10);
			native_exec(fd, queue[1].queue_id, false, in, 1, out,
				    1);
			files[nf++] = point_fence(fd, sync[6], FIRST_POINT + 10,
						  sync[5]);
			completed(files[nf - 1], 1,
				  "independent earlier-point consumer");
			snapshot(dir, b, expected, "after-first");
			gate_finish(&gates[1], 'g');
		}
		if (exec_errors)
			completed(files[1], 1, "initial native MAP");
		completed(files[3], errors ? -ENOENT : 1, "binary EXEC output");
		/* Core timeline wrappers do not themselves promise payload error status. */
		if (!errors) {
			completed(files[2], 1, "timeline EXEC output");
			memcpy(expected[1], expected[0], BO_SIZE);
			in[0] = timeline(sync[3], FIRST_POINT + 2);
			out[0] = timeline(sync[3], FIRST_POINT + 3);
			native_bind(fd, vm.vm_id, b, true, DRM_LOONGGPU_VM_BIND_ASYNC,
				    in, 1, out, 1);
			files[nf++] = point_fence(fd, sync[3], FIRST_POINT + 3,
						  sync[5]);
			completed(files[nf - 1], 1, "timeline UNMAP output");
			point_query(fd, sync[3], FIRST_POINT + 3, true);
			point_query(fd, sync[3], FIRST_POINT + 3, false);
		}
	}
	snapshot(dir, b, expected, "actual");
	snapshot_pt(dir, "actual");
	for (unsigned int i = 0; i < 2; i++) {
		struct drm_loonggpu_queue_destroy q = {
			.queue_id = queue[i].queue_id
		};
		call(fd, DRM_IOCTL_LOONGGPU_QUEUE_DESTROY, &q, "QUEUE_DESTROY");
	}
	struct drm_loonggpu_vm_destroy vd = { .vm_id = vm.vm_id };

	call(fd, DRM_IOCTL_LOONGGPU_VM_DESTROY, &vd, "VM_DESTROY");
	/* Exported completions remain usable after VM and queue destruction. */
	if (sync_copy)
		completed(files[2], 1, "timeline completion after VM destroy");
	if (!negative && !sync_copy)
		completed(files[3], errors ? -ENOENT : 1,
			  "completion after VM destroy");
	for (unsigned int i = 0; i < 8; i++) {
		struct drm_syncobj_destroy sd = { .handle = sync[i] };
		call(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd, "sync destroy");
	}
	for (unsigned int i = 0; i < 5; i++) {
		struct drm_gem_close gc = { .handle = b[i].handle };
		if (munmap(b[i].map, BO_SIZE))
			fail("munmap");
		call(fd, DRM_IOCTL_GEM_CLOSE, &gc, "GEM_CLOSE");
	}
	close(fd);
	for (int i = 0; i < nf; i++)
		close(files[i]);
	if (!negative && !sync_copy) {
		close(gates[0].fence);
		if (!errors)
			close(gates[1].fence);
	}
	check_vmid_pool(argv[1]);
	snapshot_pt(dir, "after-close");
	close(dir);
	printf("PASS: %s native points, full BO oracle and retirement\n",
	       argv[2]);
	return 0;
}
