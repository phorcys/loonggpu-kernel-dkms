#ifndef __LOONGGPU_BPIPE_H__
#define __LOONGGPU_BPIPE_H__

struct bpipe_box {
    int x1;
    int y1;
    int x2;
    int y2;
};

struct bpipe_buffer {
    u64 addr;	/* va */
    int width;
    int height;
    int pitch;
	int32_t bpp;
	uint32_t tiling;
};

#define BPIPE_TILING_ARRAY_MODE_LINEAR	1
#define BPIPE_TILING_ARRAY_MODE_TILED4	2
#define BPIPE_TILING_ARRAY_MODE_TILED8	3

int bpipe_map_vram_buffer(struct loonggpu_bo *bo,
					uint64_t offset, uint64_t size,
					unsigned window,
					struct loonggpu_ring *ring,
					uint64_t *addr);

/*
 * An owned copy.
 *
 * The address-only entry point below takes two virtual addresses and cannot
 * know what they belong to, so nothing keeps the source or the destination
 * alive past the call and nothing bounds where the engine writes.
 *
 * A ticket carries the objects themselves for the lifetime of the copy:
 * references taken before the submission and released exactly once - but
 * deliberately not released when the copy cannot be proven finished.  A
 * timed-out or failed BPIPE copy may still be writing the destination, and
 * handing that memory back to the allocator is how a later draw lands in a
 * buffer the engine is still filling.
 */
struct bpipe_copy_ticket {
	struct loonggpu_bo	*src;
	struct loonggpu_bo	*dst;
	u64			src_offset;
	u64			dst_offset;
	/* References set by begin, released by end. */
	bool			held;
	/* The job was accepted by the scheduler and handed to the hardware. */
	bool			submitted;
	/* The fence reached a terminal state and its answer is trusted. */
	bool			finished;
	/* ... and that answer was an error. */
	bool			error;
};

void bpipe_copy_ticket_begin(struct bpipe_copy_ticket *t,
			     struct loonggpu_bo *src, u64 src_offset,
			     struct loonggpu_bo *dst, u64 dst_offset);
void bpipe_copy_ticket_note_submit(struct bpipe_copy_ticket *t);
void bpipe_copy_ticket_note_terminal(struct bpipe_copy_ticket *t, long wait_ret,
				     bool signaled, int fence_error);
bool bpipe_copy_ticket_may_free(const struct bpipe_copy_ticket *t);
void bpipe_copy_ticket_end(struct bpipe_copy_ticket *t);

int bpipe_draw_cs_copy_ticket(struct loonggpu_ring *ring,
			      struct bpipe_box *sbox,
			      struct bpipe_box *dbox,
			      struct bpipe_buffer *sbo,
			      struct bpipe_buffer *dbo,
			      struct bpipe_copy_ticket *ticket);

/*
 * The unowned entry point.  It submits and waits, and its answer describes that
 * copy only: it is not a licence to recycle the source or the destination,
 * because it never knew what they were.  Kept for the self-test paths that own
 * their BOs locally.
 */
int bpipe_draw_cs_copy(struct loonggpu_ring *ring,
						struct bpipe_box *sbox,
						struct bpipe_box *dbox,
						struct bpipe_buffer *sbo,
						struct bpipe_buffer *dbo);

extern const struct loonggpu_ip_block_version bpipe_ip_block;

struct loonggpu_device;

#endif /*__BPIPE_H__*/
