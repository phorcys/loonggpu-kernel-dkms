/* SPDX-License-Identifier: MIT */
/* Frozen snapshot of the LG200 BPIPE bitfield layout (commit 6708b03).
 * Differential reference for tests/bpipe-v2.c only; not a build input. */
struct cbuf {
	uint64_t base                :64;

	uint32_t format              :8;
	uint32_t type                :4;
	uint32_t tilem               :4;
	uint32_t swizzle             :12;
	uint32_t swzlrev             :1;
	uint32_t pow2p               :1;
	uint32_t:2;

	uint32_t width               :16;
	uint32_t height              :16;

	uint32_t depth               :16;
	uint32_t pitch               :16;

	uint32_t base_layer          :12;
	uint32_t last_layer          :12;
	uint32_t base_level          :4;
	uint32_t last_level          :4;

	uint32_t level               :4;
	uint32_t align               :4;
	uint32_t:24;

	uint32_t:32;
};

struct btex {
	uint64_t  baseaddr :64;  /* texture base addr, only use 40 bit */
   /* R_028_TEX_SIZE */
	uint32_t  width    :16;
	uint32_t  height   :16;
   /* R_02c_TEX_RSRC */
	uint32_t  wrap     :1;  /* 0:clamp_to_edge 1:repeat */
	uint32_t  filter   :1;  /* 0:nearest  1:linear */
	uint32_t  pattern  :1;  /* true is pattern_fill */
	uint32_t  pow2p    :1;  /* pow2pad */
	uint32_t  mtype    :4;  /* tile24, tile248, tile4, linear */
	uint32_t  dfmt     :8;
	uint32_t  pitch    :16;
};

struct bpipe_drawcall {
    /* R_000_DRAW_TYPE */
	uint32_t  draw_op  :2; /* BE_FILL, BE_CLEAR & BE_BLIT */
	uint32_t  ras_dir  :2; /* 00:left_bottom 01:left_top 10:right_bottom 11:right_top */
	uint32_t  rot_xy   :1;  /* true is rot_90 or rot_270 */
	uint32_t  cst_fill :1; /* fill const_color no need src */
	uint32_t  maskblit :1; /* tex blend enable */
	uint32_t  tex_rot  :1; /* tex blend rot_xy */
	uint32_t  tex_swizzle :12; /* tex_swizzle */
	uint32_t  mask_swizzle:12; /* tex_mask_swizzle */
    /* R_004_DRAW_NULL */
	uint32_t  single_gpc:1;
	uint32_t  camask_en :1;
	uint32_t  wmask_en  :1;
	uint32_t  gpc_block_x : 3;
	uint32_t  gpc_block_y : 3;
	uint32_t:23;

    /* R_008_POINT_START */
	uint32_t  box_x0   :16; /* 16 bit uint */
	uint32_t  box_y0   :16;

    /* R_00c_POINT_END */
	uint32_t  box_x1   :16;
	uint32_t  box_y1   :16;

    /* R_010_TCOORD_S */
	uint32_t  tex_s    :32; /* S1.16.15 1bit sign, 16bit integer, 15bit factor */
    /* R_014_TCOORD_T */
	uint32_t  tex_t    :32;
    /* R_018_TCOORD_DS */
	uint32_t  tex_ds   :32; /* S1.7.24  1bit sign, 7 bit integer 24bit factor */
    /* R_01c_TCOORD_DT */
	uint32_t  tex_dt   :32;

    /* R_020_TADD R_LO */
    /* R_024_TADD R_HI */
	struct btex bpipe_tex;
    /* BUFCFG */
	struct cbuf bpipe_buf;

    /* BLEND_OP */
    /* R_050_BLEND_STATE_RT */
	uint32_t blend_enable     :1;
	uint32_t rgb_func         :3;
	uint32_t rgb_src_factor   :5;
	uint32_t rgb_dst_factor   :5;
	uint32_t alpha_func       :3;
	uint32_t alpha_src_factor :5;
	uint32_t alpha_dst_factor :5;
	uint32_t colormask        :4;
	uint32_t:1;

    /* LOGIC_OP */
    /* R_054_BLEND_LOGIC_CONFIG */
	uint32_t indep_blend_en   :1;
	uint32_t dualsrc_blend_en :1;
	uint32_t:1;
	uint32_t logicop_en       :1;
	uint32_t logicop_func     :4;
	uint32_t:24;

    /* blend_color: 64*4 */
    /* R_058_BLEND_COLOR_LO */
    /* R_05c_BLEND_COLOR_HI */
	uint64_t blend_color      :64;
    /* R_060_TCOORD_S */
	uint32_t  mask_tex_s    :32; /* S1.16.15 1bit sign, 16bit integer, 15bit factor */
    /* R_064_TCOORD_T */
	uint32_t  mask_tex_t    :32;
    /* R_068_TCOORD_DS */
	uint32_t  mask_tex_ds   :32; /* S1.7.24  1bit sign, 7 bit integer 24bit factor */
    /* R_06c_TCOORD_DT */
	uint32_t  mask_tex_dt   :32;

    /* R_070_TADD R_LO */
    /* R_074_TADD R_HI */
	struct btex bpipe_tex_mask;

    /* R_080_BLEND_STATE_RT */
	uint32_t mask_blend_enable     :1;
	uint32_t mask_rgb_func         :3;
	uint32_t mask_rgb_src_factor   :5;
	uint32_t mask_rgb_dst_factor   :5;
	uint32_t mask_alpha_func       :3;
	uint32_t mask_alpha_src_factor :5;
	uint32_t mask_alpha_dst_factor :5;
	uint32_t mask_colormask        :4;
	uint32_t:1;

	uint32_t:32;
    /* fill_color */
    /* R_088_FILLPAT_COLOR_DATA -
     * R_25c_FILLPAT_COLOR_DATA
     */
	uint32_t fillpat_color[128];
};

