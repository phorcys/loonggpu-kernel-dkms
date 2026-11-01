#include "loonggpu.h"
#include "loonggpu_mode.h"
#include "loonggpu_dc.h"
#include "loonggpu_dc_crtc.h"
#include "loonggpu_dc_plane.h"
#include "loonggpu_dc_video.h"
#include "loonggpu_dc_video_reg.h"
#include "loonggpu_dc_reg.h"
#include "loonggpu_dc_resource.h"
#include "loonggpu_dc_hdmi.h"

static void video_config_ok(struct loonggpu_device *adev, int video_num, bool cfg_ok)
{
	int reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);

	/* 为0时开始配置，为1时配置完毕 */
	if (cfg_ok)
		reg_val |= (1 << 3) | (1 << 4);
	else
		reg_val &= ~(1 << 3);

	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);
}

static void video_reset(struct loonggpu_device *adev, u32 link, int video_num)
{
	u32 reg_val;
	unsigned long complete;
	struct loonggpu_dc_video *dc_video = &adev->dc->link_info[link].crtc->dc_video;
	int timeout = msecs_to_jiffies(100);

	/* TODO: 检查是否开启多屏同步，若开启可关闭多屏同步后再复位或对开启同步的所有video复位 */
	reg_val = dc_readl(adev, gdc_reg->top_reg.video_sync_en);
	if (reg_val != 0)
		dc_writel(adev, gdc_reg->top_reg.video_sync_en, 0);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val &= ~(1 << 4); /* disable_video */
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val |= (1 << 5); /* soft_reset */
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

	complete = wait_for_completion_timeout(&dc_video->reset_complete, timeout);
	if (!complete) {
		DRM_ERROR("Timeout video reset!\n");
		return;
	}

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val &= ~(1 << 5); /* soft reset ok */
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

}

static void set_layer_cache(struct loonggpu_device *adev, int link, int layer_num)
{
	u32 cache_line_num;
	u32 uv_cache_line_num;
	u32 cache_base_addr;
	u32 is_bit32 = 0;
	u32 is_bit16 = 0;
	u32 is_bit8 = 0;
	u32 rot = 0;
	u32 is_yuv = 0;
	u32 data_fmt;
	u32 color_fmt;
	u32 rotate;
	u32 use_flag;
	u32 s_height, s_width;
	u32 s_width_rot;
	u32 reg_val;
	struct loonggpu_dc_video *dc_video = &adev->dc->link_info[link].crtc->dc_video;
	int video_num = dc_video->video_num;
	int i;

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].samsize[layer_num]);
	s_width = reg_val >> 16;
	s_height = reg_val & 0xffff;
	DRM_INFO("layer-%d, sam width:%d height:%d\n", layer_num, s_width, s_height);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	rotate = (reg_val >> 20) & 0x3;
	color_fmt = (reg_val >> 16) & 0xf;
	data_fmt = (reg_val >> 14) & 0x3;
	use_flag = reg_val & 0x1;

	switch (color_fmt) {
	case RGB8:
	case RGB10:
		is_bit32 = 1;
		break;
	case RGB4:
	case RGB5:
	case RGB565:
	case RG8:
		is_bit16 = 1;
		break;
	case YUV10:
		is_bit16 = 1;
		is_yuv = 1;
		break;
	case YUV8:
		is_bit8 = 1;
		is_yuv = 1;
		break;
	}

	switch (rotate) {
	case ROT90:
	case ROT270:
		rot = 1;
		break;
	}
	s_width_rot = rot ? s_height : s_width;

	DRM_INFO("layer info use_flag:%d data_fmt:%d color_fmt:%d rotate:%d\n",
		use_flag, data_fmt, color_fmt, rotate);

	if (data_fmt == LINER) {
		cache_line_num = is_bit32 ? 512 : 256;
		uv_cache_line_num = 0;
	} else {
		if (is_bit32) {
			cache_line_num = s_width_rot < 2016 ? 512 :
						s_width_rot < 4064 ? 1024 : 2048;
			uv_cache_line_num = 0;
		} else if (is_bit16) {
			cache_line_num = s_width_rot < 1984 ? 256 :
						s_width_rot < 4032 ? 512 : 1024;
			uv_cache_line_num = is_yuv ? cache_line_num : 0;
		} else {//YUV8
			cache_line_num = s_width_rot < 1920 ? (128 << rot) :
						s_width_rot < 3968 ? (256 << rot) : (512 << rot);
			uv_cache_line_num = is_yuv ? cache_line_num >> rot : 0;
		}
	}

	dc_writel(adev, gdc_reg->video_reg[video_num].cachesize[layer_num], cache_line_num);
//	dc_writel(adev, gdc_reg->video_reg[video_num].cachesize_uv[layer_num], uv_cache_line_num);
	DRM_INFO("video-%d layer-%d cache size:%d\n", video_num, layer_num, cache_line_num);

	/* 只有图层编号大于2时需要查找前置图层缓存的结束地址 */
	/* 图层0和1分别在两片缓存的起始地址 */
	if (layer_num < 2) {
		cache_base_addr = 0;
		dc_video->layer_config[layer_num].cache_addr_start = 0;
		dc_video->layer_config[layer_num].cache_addr_end = cache_base_addr + (cache_line_num << 7);
	} else {
		cache_base_addr = dc_video->layer_config[layer_num - 2].cache_addr_end;
		dc_video->layer_config[layer_num].cache_addr_start = cache_base_addr;
		dc_video->layer_config[layer_num].cache_addr_end = cache_base_addr + (cache_line_num << 7);
	}

	dc_writel(adev, gdc_reg->video_reg[video_num].cachebase[layer_num], cache_base_addr);

	DRM_INFO("video-%d layer-%d cache base:%d\n", video_num, layer_num, cache_base_addr);

	/* 图层之间的缓存地址不可重叠，需按照层叠关系分配缓存，驱动中保持图层编号与层叠关系一致 */
	if (dc_video->layer_config[layer_num].cache_line_num != cache_line_num &&
	    layer_num < 6 &&
	    dc_video->layer_config[layer_num + 2].cache_line_num) {
		dc_video->layer_config[layer_num].cache_line_num = cache_line_num;

		/* 从更改的图层向后查找图层做更改 */
		for (i = layer_num + 2; i < 8; i+=2) {
			dc_video->layer_config[i].cache_addr_start =
				dc_video->layer_config[layer_num].cache_addr_end;
			dc_video->layer_config[i].cache_addr_end =
				dc_video->layer_config[i].cache_addr_start +
				(dc_video->layer_config[i].cache_line_num << 7);

			dc_writel(adev, gdc_reg->video_reg[video_num].cachebase[i],
				 dc_video->layer_config[i].cache_addr_start);
		}
	} else
		dc_video->layer_config[layer_num].cache_line_num = cache_line_num;

}

/* 图层解压缩模式设置以及关闭解压缩，需传入video编号，图层编号，解压缩模式 */
static int video_unzip_mode(struct loonggpu_device *adev, int video_num, int layer_num, int unzip_mode)
{
	int ret = 0;
	int reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].unzip_mode);
	reg_val &= ~(0xf << layer_num);

	/* set unzip mode */
	switch (unzip_mode) {
	case VIDEO_NO_COMPRESSED:
		reg_val &= ~(0xf << layer_num);
		break;
	case VIDEO_COMPRESSED_R8G8B8A8:
		reg_val |= 0x1 << (layer_num * 4);
		break;
	case VIDEO_COMPRESSED_R10G10B10A2:
		reg_val |= 0x2 << (layer_num * 4);
		break;
	case VIDEO_COMPRESSED_A2R10G10B10:
		reg_val |= 0x3 << (layer_num * 4);
		break;
	case VIDEO_COMPRESSED_D24S8:
		reg_val |= 0x4 << (layer_num * 4);
		break;
	case VIDEO_COMPRESSED_S8D24:
		reg_val |= (0x5 << (layer_num * 4));
		break;
	default:
		DRM_ERROR("Unsupported zip mode:%#X !!!\n", unzip_mode);
		return -1;
	}

	dc_writel(adev, gdc_reg->video_reg[video_num].unzip_mode, reg_val);

	return ret;
}

u32 video_get_syncnt(struct loonggpu_device *adev, int link)
{
	u32 vsync_cnt;
	u32 reg_val;
	int video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].syncnt);
	vsync_cnt = reg_val >> 16;

	return vsync_cnt;
}

int video_get_scanoutpos(struct loonggpu_device *adev, int crtc_num,
				  u32 *vbl, u32 *position)
{
	*position = 0;
	*vbl = 0;

	return 0;
}

int video_gamma_set(struct drm_crtc *crtc, u16 *red, u16 *green, u16 *blue)
{
	struct loonggpu_device *adev = crtc->dev->dev_private;
	int link = crtc->index;
	int video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	int reg_val;
	int i;

	DRM_INFO("%s\n", __func__);
	video_config_ok(adev, video_num, 0);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val |= (1 << 2) | (1 << 0); /* gamma_en | cfg_gamma */
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

	/* gamma表共1024项,一次循环写4个寄存器 */
	for (i = 0; i < 256; i++) {
		reg_val = ((red[i] & 0xffc0) << 14) | ((green[i] & 0xffc0) << 4) | ((blue[i] & 0xffc0) >> 6);
		dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table + (4 * i) * 4, reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table + (4 * i + 1) * 4, reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table + (4 * i + 2) * 4, reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table + (4 * i + 3) * 4, reg_val);
	}

	video_config_ok(adev, video_num, 1);

	return 0;
}

bool video_enable(struct loonggpu_dc_crtc *dc_crtc, bool enable)
{
	struct loonggpu_device *adev = dc_crtc->dc->adev;
	int video_num;
	u32 link;
	int reg_val;

	if (IS_ERR_OR_NULL(dc_crtc))
		return false;

	link = dc_crtc->resource->base.link;
	if (link >= DC_DVO_MAXLINK)
		return false;

	return true;/* 暂时返回，关闭video需要软复位，后期按需求关闭图层或video */

	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	video_config_ok(adev, video_num, 0);

	if (enable) {
		reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
		reg_val |= (1 << 4);
		dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);
	} else {
		reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
		reg_val &= ~(1 << 4);
		dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);
	}

	video_config_ok(adev, video_num, 1);

	return true;
}

bool video_mode_config(struct loonggpu_dc_crtc *crtc, struct dc_timing_info *timing)
{
	struct loonggpu_device *adev = crtc->dc->adev;
	int width, hstart, hend, htotal;
	int height, vstart, vend, vtotal;
	int link;
	int reg_val;
	int ret = true;
	int video_num;

	link = crtc->resource->base.link;
	if (link >= DC_DVO_MAXLINK)
		return false;

	width = timing->hdisplay;
	hstart = timing->hsync_start;
	hend = timing->hsync_end;
	htotal = timing->htotal;
	height = timing->vdisplay;
	vstart = timing->vsync_start;
	vend =  timing->vsync_end;
	vtotal = timing->vtotal;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	if (crtc->timing->hdisplay != width && crtc->timing->vdisplay != height) {
		DRM_INFO("width:%d hstart:%d hend:%d htotal:%d\n", width, hstart, hend, htotal);
		DRM_INFO("height:%d vstart:%d vend:%d vtotal:%d\n", height, vstart, vend, vtotal);

		video_reset(adev, link, video_num);

		if (crtc->dc_video.cfgok == 1)
			video_config_ok(adev, video_num, 0);

		reg_val = ((width & 0xfff) << 16) | (height & 0xfff);
		/* 屏幕分辨率 */
		dc_writel(adev, gdc_reg->video_reg[video_num].scrsize, reg_val);
		/* 背景分辨率,需小于屏幕分辨率 */
		dc_writel(adev, gdc_reg->video_reg[video_num].backsize, reg_val);
		/* 屏幕分辨率和背景分辨率相同时放大系数为0x7fffffffff */
		dc_writel(adev, gdc_reg->video_reg[video_num].zoomdx_l, 0xffffffff);
		dc_writel(adev, gdc_reg->video_reg[video_num].zoomdx_h, 0x7f);
		dc_writel(adev, gdc_reg->video_reg[video_num].zoomdy_l, 0xffffffff);
		dc_writel(adev, gdc_reg->video_reg[video_num].zoomdy_h, 0x7f);

		reg_val = (0 << 27) | (1 << 26) | (hend << 13) | hstart;
		/* 水平同步 */
		dc_writel(adev, gdc_reg->video_reg[video_num].hsync, reg_val);
		reg_val = (0 << 27) | (1 << 26) | (vend << 13) | vstart;
		/* 垂直同步 */
		dc_writel(adev, gdc_reg->video_reg[video_num].vsync, reg_val);
		/* TODO:如果fb宽度比屏的宽度更大,这里配fb的宽度,否侧花屏,后期测试后需要改进 */
		reg_val = (vtotal << 16) | htotal;
		/* 总像素数 */
		dc_writel(adev, gdc_reg->video_reg[video_num].display_total, reg_val);

		dc_writel(adev, gdc_reg->video_reg[video_num].colorkey_value, 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].hadj, 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].vadl, 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].dither, 0);

		/* 初始化的时候软件里的cfgok为0,在这里已经完成全部配置，cfgok必须置1 */
		if (crtc->dc_video.cfgok != 0)
			video_config_ok(adev, video_num, 1);
	}

	return ret;
}

/* 背景图层配置，必须使能，层叠关系必须置于底层，窗口大小必须和对应显示器分辨率一致，
   图层大小由framebuffer大小决定，采样位置通过传入的坐标确定，采样大小和窗口大小必须
   一致。*/
bool primary_layer_config(struct loonggpu_dc_crtc *crtc, struct dc_primary_plane *primary)
{
	struct loonggpu_device *adev;
	struct loonggpu_dc_crtc *dc_crtc;
	u32 reg_val;
	u32 layinfo_reg;
	u64 vram_base;
	u32 link;
	int fb_width, fb_height;
	u32 format;
	int width, height;
	int x, y;
	int stride;
	int layer_num = 0;
	int ret = 0;
	int video_num;

	if (IS_ERR_OR_NULL(crtc) || IS_ERR_OR_NULL(primary))
		return false;

	link = crtc->resource->base.link;
	if (link >= DC_DVO_MAXLINK)
		return false;

	adev = crtc->dc->adev;
	dc_crtc = adev->dc->link_info[link].crtc;
	fb_width = primary->fb_width;
	fb_height = primary->fb_height;
	vram_base = primary->fb_address;
	format = primary->format;
	width = primary->crtc_width;
	height = primary->crtc_height;
	x = primary->crtc_x;
	y = primary->crtc_y;
	stride = primary->stride;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	layinfo_reg = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	layinfo_reg |= (0xff << 6) | /* 固定透明度数值,level为0的图层必须为255 */
		       (1 << 5) | /* 使用固定透明度，level为0的图层必须为1 */
		       (1 << 0); /* enable layer */
	layinfo_reg &= ~(0xf << 1); /* 层叠关系(level),必须为0 */

	/* color format */
	layinfo_reg &= ~(0xf << 16);
	switch (format) {
	case DRM_FORMAT_RGB565:
		layinfo_reg |= (RGB565 << 16);
		break;
	case DRM_FORMAT_RGB888:
	case DRM_FORMAT_XRGB8888:
	case DRM_FORMAT_ARGB8888:
		layinfo_reg |= (RGB8 << 16);
		break;
	default:
		DRM_ERROR("Unsupported screen format!\n");
		return false;
	}

	/* data format */
	DRM_DEBUG("dc_crtc->array_mode:%d\n", dc_crtc->array_mode);
	if (dc_crtc->array_mode == 2) { /* tile24 */
		layinfo_reg &= ~(7 << 22);
		layinfo_reg &= ~(3 << 14);
		layinfo_reg |= (2 << 14);
	} else if (dc_crtc->array_mode == 4) { /* tile248 */
		layinfo_reg &= ~(7 << 22);
		layinfo_reg &= ~(3 << 14);
		layinfo_reg |= (3 << 14);
	} else if (dc_crtc->array_mode == 8) { /* tile24816 */
		layinfo_reg &= ~(7 << 22);
		layinfo_reg &= ~(3 << 14);
		layinfo_reg |= (1 << 22);
		layinfo_reg |= (3 << 14);
	} else { /* liner */
		layinfo_reg &= ~(3 << 14);
		layinfo_reg &= ~(7 << 22);
	}

	/* rotate */ /* 旋转状态无法获取，暂时不使用图层旋转 */
	layinfo_reg &= ~(3 << 20); /* rotate 0 */

	if (dc_crtc->dc_video.cfgok == 1) {
		video_config_ok(adev, video_num, 0);
		dc_crtc->dc_video.cfgok = 0;
	}

	/* unzip mode */
	video_unzip_mode(adev, video_num, layer_num, primary->unzip_mode);

	reg_val = (width << 16) | height;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[layer_num], 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);

	/* 采样区域在图层中的位置坐标 */
	reg_val = (x << 16) | y;
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], reg_val);

	/* 图层的大小，背景FB的大小 */
	reg_val = (stride/4  << 16) | fb_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);

	/* 颜色通道顺序 */
	reg_val = (3 << 12) |	/* a_order */
		  (2 << 8) |	/* r_order */
		  (1 << 4) |	/* g_order */
		  (0 << 0);	/* b_order */
	dc_writel(adev, gdc_reg->video_reg[video_num].chnorder[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].membase_low[layer_num], (vram_base & 0xffffffff));
	dc_writel(adev, gdc_reg->video_reg[video_num].membase_hig[layer_num], vram_base >> 32);

	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], 0x3ffffff);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], 0x3ffffff);

	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], layinfo_reg);

	if (crtc->timing->hdisplay != width && crtc->timing->vdisplay != height)
		set_layer_cache(adev, link, layer_num);

	if (dc_crtc->dc_video.cfgok == 0) {
		video_config_ok(adev, video_num, 1);
		dc_crtc->dc_video.cfgok = 1;
	}

	DRM_DEBUG("loonggpu 9a-dc primary layer %dx%d config OK!!!", width, height);

	return ret;
}

static void primary_layer_init(struct loonggpu_device *adev, int link)
{
	u32 reg_val;
	int video_num;
	u32 layer_num = 0;

	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	reg_val = (640 << 16) | 480;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].chnorder[layer_num], 0);

	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], 0x3ffffff);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], 0x3ffffff);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	reg_val &= ~(1 << 0);
	reg_val |= (RGB565 << 16);
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);

	set_layer_cache(adev, link, layer_num);
}

static void overlay_layer_init(struct loonggpu_device *adev, int link)
{
	struct loonggpu_bo *robj;
	u32 reg_val;
	u32 i;
	u64 gpu_addr;
	void *cpu_addr;
	u32 width = 100;
	u32 height = 100;
	u32 bo_size = width * height * 4;
	int video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	for (i = 1; i <= USE_OVERLAY_NUM; i++) {
		reg_val = 0;
		DRM_INFO("set video:%d layer:%d \n", video_num, i);
		robj = NULL;
		loonggpu_bo_create_kernel(adev, bo_size, PAGE_SIZE, LOONGGPU_GEM_DOMAIN_VRAM,
					&robj, &gpu_addr, &cpu_addr);
		/* 这里创建了bo用于测试，bo没有释放，后期需修正 */
		memset(cpu_addr, 0x0a090909, bo_size);

		reg_val = (RGB8 << 16) |	/* 色彩格式 */
			(LINER << 14) |		/* 数据格式 */
			(0x1 << 6) |		/* 固定透明度数值，255为不透明 */
			(1 << 5) |		/* 使用固定透明度 */
			(i << 1) |		/* 层叠关系 */
			(1 << 0 );		/* 启用图层 */
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[i], reg_val);

		dc_writel(adev, gdc_reg->video_reg[video_num].laydu[i], 0x3ffffff);
		dc_writel(adev, gdc_reg->video_reg[video_num].laydv[i], 0x3ffffff);
		reg_val = (width << 16) | height;
		dc_writel(adev, gdc_reg->video_reg[video_num].laysize[i], reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[i], 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].samsize[i], reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].samoff[i], 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].picsize[i], reg_val);

		reg_val = (3 << 12) | (2 << 8) | (1 << 4) | (0 << 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].chnorder[i], reg_val);

		dc_writel(adev, gdc_reg->video_reg[video_num].membase_low[i], (u32)gpu_addr);
		dc_writel(adev, gdc_reg->video_reg[video_num].membase_hig[i], gpu_addr >> 32);

		set_layer_cache(adev, link, i);
	}
}

/* 光标图层的初始化函数，完成初始化时将光标关闭，在进入图形界面后再开启，否侧会在无需光标的
   情况中出现一个方块 */
static void cursor_layer_init(struct loonggpu_device *adev, int link)
{
	u32 reg_val;
	u32 layer_num = USE_OVERLAY_NUM + 1;
	int video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	/* set cursor size */
	reg_val = (64 << 16) | 64;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);

	reg_val = (3 << 12) |	/* a_order */
		(2 << 8) |	/* r_order */
		(1 << 4) |	/* g_order */
		(0 << 0);	/* b_order */
	dc_writel(adev, gdc_reg->video_reg[video_num].chnorder[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], 0x3ffffff);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], 0x3ffffff);

	set_layer_cache(adev, link, layer_num);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	reg_val &= ~(1 << 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
}

bool cursor_layer_set(struct loonggpu_dc_crtc *crtc, struct dc_cursor_info *cursor)
{
	struct loonggpu_device *adev = crtc->dc->adev;
	struct loonggpu_crtc *acrtc;
	int width, height;
	int enable;
	u32 reg_val;
	u32 layer_num = USE_OVERLAY_NUM + 1;
	u32 link;
	int video_num;
	u32 addr_l = cursor->address.low_part;
	u32 addr_h = cursor->address.high_part;

	if (IS_ERR_OR_NULL(crtc) || IS_ERR_OR_NULL(cursor))
		return false;

	link = crtc->resource->base.link;
	if (link >= DC_DVO_MAXLINK)
		return false;

	acrtc = adev->mode_info.crtcs[link];
	if (!acrtc || link >= adev->dc->link_info_count ||
	    !adev->dc->link_info[link].crtc)
		return false;
	width = cursor->x;
	height = cursor->y;
	enable = cursor->enable;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	DRM_DEBUG("cursor update width:%d, height:%d\n", width, height);
	DRM_DEBUG("format:%#X, enable:%d, addr_l:%#X addr_h:%#X\n",
		  cursor->format, enable, addr_l, addr_h);

	mutex_lock(&acrtc->cursor_lock);

	video_config_ok(adev, video_num, 0);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);

	/* set cursor layer info */
	reg_val &= ~(0xf << 16);
	switch (cursor->format) {
	case DRM_FORMAT_ARGB8888:
		reg_val |= (RGB8 << 16);
		break;
	default:
		DRM_ERROR("Unsupported screen format!\n");
		mutex_unlock(&acrtc->cursor_lock);
		return false;
	}
	reg_val &= ~(1 << 5); /* 使用颜色数据自带透明度 */
	reg_val |= (layer_num << 1); /* 层叠关系，光标图层处于顶层，和图层编号一致 */
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);

	/* enable cursor layer */
	if (enable && !(reg_val & 0x1)) {
		reg_val |= (1 << 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
	} else if (!enable) {
		reg_val &= ~(1 << 0);
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
	}

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].membase_low[layer_num]);
	if (addr_l != reg_val) {
		dc_writel(adev, gdc_reg->video_reg[video_num].membase_low[layer_num], addr_l);
		dc_writel(adev, gdc_reg->video_reg[video_num].membase_hig[layer_num], addr_h);
	}

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&acrtc->cursor_lock);

	return true;
}

bool cursor_layer_move(struct loonggpu_dc_crtc *crtc, struct dc_cursor_move *move)
{
	struct loonggpu_device *adev;
	struct loonggpu_crtc *acrtc;
	u32 link;
	int x, y;
	int hot_x, hot_y;
	int width, height;
	int enable;
	int layer_num = USE_OVERLAY_NUM + 1;
	u32 reg_val = 0;
	int video_num;

	if (IS_ERR_OR_NULL(crtc) || IS_ERR_OR_NULL(move))
		return false;

	adev = crtc->dc->adev;
	link = crtc->resource->base.link;
	if (link >= DC_DVO_MAXLINK)
		return false;

	acrtc = adev->mode_info.crtcs[link];
	if (!acrtc || link >= adev->dc->link_info_count ||
	    !adev->dc->link_info[link].crtc)
		return false;

	mutex_lock(&acrtc->cursor_lock);

	x = move->x;
	y = move->y;
	hot_x = move->hot_x;
	hot_y = move->hot_y;
	enable = move->enable;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	DRM_DEBUG("cursor layer move enable:%d x:%d y:%d hot_x:%d hot_y:%d\n",
		 enable, x, y, hot_x, hot_y);

	video_config_ok(adev, video_num, 0);

	if (move->enable == false) {
		reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
		reg_val &= ~(1 << 0); /* close cursor layer */
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);

		video_config_ok(adev, video_num, 1);

		mutex_unlock(&acrtc->cursor_lock);
		return true;
	}

	/* set position */
	reg_val = (x << 16) | y;
	dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[layer_num], reg_val);

	/* get layer size */
	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].picsize[layer_num]);
	width = reg_val >> 16;
	height = reg_val & 0xffff;
	DRM_DEBUG("cursor size width:%d height:%d\n", width, height);

	/* set hot point */
	if (hot_x || hot_y) {
		reg_val = (hot_x << 16) | hot_y;
		dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], reg_val);
		reg_val = ((width - hot_x) << 16) | (height - hot_y);
		dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	} else {
		dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);
		reg_val = ((width - hot_x) << 16) | (height - hot_y);
		dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
		dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	}

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&acrtc->cursor_lock);

	return true;
}

static void video_meta_set(struct loonggpu_device *adev)
{
	uint64_t meta_gpu_addr;

	adev->dc->meta_gpu_addr = loonggpu_bo_gpu_offset(adev->zip_meta.robj);
	meta_gpu_addr = adev->dc->meta_gpu_addr;
	adev->dc->meta_bo = adev->zip_meta.robj;

	dc_writel(adev, gdc_reg->unzip_reg.meta_base_l, (u32)meta_gpu_addr);
	dc_writel(adev, gdc_reg->unzip_reg.meta_base_h, (meta_gpu_addr >> 32));
	dc_writel(adev, gdc_reg->unzip_reg.meta_mask_l, (u32)adev->zip_meta.mask);
	dc_writel(adev, gdc_reg->unzip_reg.meta_mask_h, adev->zip_meta.mask >> 32);
	DRM_INFO("Config meta addr %#016llX\n", meta_gpu_addr);

	/* DC top not use DC mmu */
	dc_writel(adev, 0xfc00c, 0x10);
	/* DC unzip ctrl */
	dc_writel(adev, gdc_reg->unzip_reg.dc_zip_ctl, 0x80800113);

	DRM_INFO("set dc video meta OK!\n");
}

void video_meta_free(struct loonggpu_device *adev)
{
	adev->dc->meta_gpu_addr = 0;
	adev->dc->meta_bo = NULL;

	dc_writel(adev, gdc_reg->unzip_reg.meta_base_l, 0);
	dc_writel(adev, gdc_reg->unzip_reg.meta_base_h, 0);
	dc_writel(adev, gdc_reg->unzip_reg.meta_mask_l, 0);
	dc_writel(adev, gdc_reg->unzip_reg.meta_mask_h, 0);
	dc_writel(adev, gdc_reg->unzip_reg.dc_zip_ctl, 0);

	DRM_INFO("close video unzip\n");
}

bool ls9a1000_dc_pll_set(struct loonggpu_dc_crtc *crtc, struct dc_timing_info *timing)
{
	/* 9A上一定要先配置接口的时钟再配置video, video依赖接口的时钟 */
	u32 link = crtc->resource->base.link;

	if (link >= 4)
		return false;

	dc_interface_pll_set(crtc, timing);

	return true;
}

/* 注册于crtc_timing_set函数指针，用于配置9A的显示流程，硬件的操作顺序由hdmi phy和hdmi开始，
   之后配置video,因为video依赖hdmi phy的时钟 */
bool video_timing_set(struct loonggpu_dc_crtc *crtc, struct dc_timing_info *timing)
{
	int i;

	if (crtc->timing->clock != timing->clock ||
	    crtc->timing->htotal != timing->htotal) {
		/* config hdmi&dp phy */
		crtc->dc->hw_ops->dc_pll_set(crtc, timing); //video时钟来自phy,pll配置函数可以合并

		/* hdmi时序配置 */
		for (i = 0; i < crtc->interfaces; i++) {
			if (crtc->intf[i].connected && crtc->intf[i].type == INTERFACE_HDMI)
				ls9a1000_hdmi_timing_set(crtc, timing, crtc->intf[i].index);
		}

		/* video时序配置 */
		video_mode_config(crtc, timing);

		memcpy(crtc->timing, timing, sizeof(struct dc_timing_info));
	}

	return 0;
}

void ls9a1000_dc_device_init(struct loonggpu_device *adev)
{
	int i;
	struct loonggpu_dc_video *dc_video;
	int reg_val;

	/* 初始化dc_video结构体成员以及图层 */
	for (i = 0; i < adev->dc->links; i++) {
		dc_video = &adev->dc->link_info[i].crtc->dc_video;
		init_completion(&dc_video->reset_complete);

		dc_video->video_num = adev->dc->link_info[i].crtc->resource->crtc_id;

		/* 目前vbios缺失双接口使用情况的描述，以及video对应接口的描述 */
		if (adev->dc->link_info[i].connector->type == DRM_MODE_CONNECTOR_HDMIA)
			dc_video->hdmi_num = adev->dc->link_info[i].connector->feature;
		else if (adev->dc->link_info[i].connector->type == DRM_MODE_CONNECTOR_DisplayPort)
			dc_video->dp_num = 0;

		dc_video->has_vga = 0;
		dc_video->has_dvo = 0;
		DRM_INFO("%s link:%d video:%d hdmi_num:%d\n", __func__, i,
			  dc_video->video_num, dc_video->hdmi_num);

		video_config_ok(adev, dc_video->video_num, 0);
		dc_video->cfgok = 0;

		primary_layer_init(adev, i);
		overlay_layer_init(adev, i);
		cursor_layer_init(adev, i);
	}

	video_meta_set(adev);

	/* 初始化GPIO复用给VGA */
	DRM_INFO("9A video-2 vga init\n");
	reg_val = readl(adev->rmmio_sc + 0x10);
	writel(reg_val | 0x5555, adev->rmmio_sc + 0x10);

	reg_val = readl(adev->rmmio_sc + 0x14);
	writel(reg_val | 0x55555555, adev->rmmio_sc + 0x14);

	reg_val = readl(adev->rmmio_sc + 0x18);
	writel(reg_val | 0x55555555, adev->rmmio_sc + 0x18);

	reg_val = readl(adev->rmmio_sc + 0x1c);
	writel(reg_val | 0x55555555, adev->rmmio_sc + 0x1c);
}

/* DC 的测试项 通过ioctl由用户态调用 */
int video_gamma_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_video_gamma *gamma = data;
	struct drm_crtc *crtc;
	u32 ret = 0;
	u32 i;
	u32 link;
	u32 reg_val;
	int gam = 0;
	int video_num;

	crtc = drm_crtc_find(dev, filp, gamma->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", gamma->crtc_id);
		return -ENOENT;
	}

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;

	mutex_lock(&adev->dc->layer_lock);
	video_config_ok(adev, video_num, 0);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val |= (1 << 2) | (1 << 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

	while(gam < 980) {
		for(i = 0; i < 1024; i++){
			dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table,
				  ((gam << 20) | (gam << 10) | gam));
		}

		i += 0x1000;
		while(i--);
		gam++;
	}

	if (gamma->gamma_index == 0) {
		for (i = 0; i < 1024; i++)
			dc_writel(adev, gdc_reg->video_reg[video_num].gamma_table, 0);
	}

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].cfginfo);
	reg_val &= ~(1 << 2);
	dc_writel(adev, gdc_reg->video_reg[video_num].cfginfo, reg_val);

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&adev->dc->layer_lock);
	return ret;
}

/* Drop the pin and the reference a layer holds on the buffer it was scanning
 * out from.  Mirrors dc_plane_helper_cleanup_fb(), which does the same for the
 * DRM plane path; the reservation has to be taken before loonggpu_bo_unpin(). */
static void dc_layer_bo_retire(struct loonggpu_bo *bo)
{
	if (!bo)
		return;

	if (loonggpu_bo_reserve(bo, false) == 0) {
		loonggpu_bo_unpin(bo);
		loonggpu_bo_unreserve(bo);
	} else {
		DRM_ERROR("failed to reserve layer BO before unpin\n");
	}
	loonggpu_bo_unref(&bo);
}

/* Release every layer buffer the ioctl path still owns.  Called from
 * loonggpu_dc_fini() so a module unload does not leave VRAM pinned and
 * references held on buffers whose display engine is already gone. */
void loonggpu_dc_video_release_layers(struct loonggpu_device *adev)
{
	if (!adev || !adev->dc || !adev->dc->link_info)
		return;

	/*
	 * link_info has dc->link_info_count entries, not DC_DVO_MAXLINK, so the
	 * allocation is the bound: an entry past it holds a garbage pointer that
	 * passes the NULL check below and is then dereferenced.
	 */
	for (int link = 0; link < adev->dc->link_info_count; ++link) {
		struct loonggpu_dc_crtc *crtc = adev->dc->link_info[link].crtc;
		if (!crtc)
			continue;
		struct loonggpu_dc_video *dc_video = &crtc->dc_video;
		for (int layer = 0; layer < LOONGGPU_DC_MAX_LAYERS; ++layer) {
			dc_layer_bo_retire(dc_video->layer_config[layer].retired_bo);
			dc_video->layer_config[layer].retired_bo = NULL;
			dc_layer_bo_retire(dc_video->layer_config[layer].scanout_bo);
			dc_video->layer_config[layer].scanout_bo = NULL;
		}
	}
}

/* Sixteen-bit register fields: every width/height the layer ioctls accept is
 * packed as a 16-bit pair, so a larger value would spill into the neighbouring
 * field of the same register. */
static bool dc_layer_dims_valid(u32 w, u32 h)
{
	return w <= 0xffff && h <= 0xffff;
}

/*
 * The layer dimensions are also written into the layer-size register, so they
 * decide how much memory the display engine reads.  dc_layer_dims_valid()
 * bounds the 16-bit register field; what it cannot see is the framebuffer the
 * layer is placed on.  A layer larger than its framebuffer makes the engine
 * read past the BO pinned for it, which a master client could ask for on
 * purpose, so the request is refused before any register is written and before
 * the BO is pinned.
 */
static bool dc_layer_fits_fb(const struct drm_framebuffer *fb, u32 w, u32 h)
{
	if (!fb)
		return false;
	return w <= fb->width && h <= fb->height;
}

int layer_display_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_layer_display *layer_display = data;
	struct drm_framebuffer *fb;
	struct drm_crtc *crtc;
	struct loonggpu_framebuffer *afb;
	struct drm_gem_object *obj;
	struct loonggpu_bo *rbo;
	u32 ret = 0;
	u32 link;
	u32 layer_num;
	u32 reg_val;
	int video_num;

	/* layer_num indexes the per-layer register-offset tables and the cache
	 * bookkeeping below, so it is validated before anything uses it. */
	if (layer_display->layer_num >= LOONGGPU_DC_MAX_LAYERS ||
	    !dc_layer_dims_valid(layer_display->l_width,
				 layer_display->l_height))
		return -EINVAL;
	layer_num = layer_display->layer_num;

	crtc = drm_crtc_find(dev, filp, layer_display->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", layer_display->crtc_id);
		return -ENOENT;
	}
	DRM_INFO("[CRTC:%d:%s] index:%d\n", crtc->base.id, crtc->name, crtc->index);

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	DRM_INFO("%s link:%d layer_num:%d\n", __func__, link, layer_display->layer_num);

	fb = drm_framebuffer_lookup(dev, filp, layer_display->fb_id);
	if (!fb) {
		DRM_INFO("error fb id:%d\n", layer_display->fb_id);
		return -ENOENT;
	}

	if (!dc_layer_fits_fb(fb, layer_display->l_width, layer_display->l_height)) {
		DRM_ERROR("%s: layer %ux%u does not fit framebuffer %ux%u\n",
			  __func__, layer_display->l_width, layer_display->l_height,
			  fb->width, fb->height);
		drm_framebuffer_put(fb);
		return -EINVAL;
	}

	afb = to_loonggpu_framebuffer(fb);
	obj = fb->obj[0];
	rbo = gem_to_loonggpu_bo(obj);
	ret = loonggpu_bo_reserve(rbo, false);
	if (unlikely(ret != 0)) {
		/* drm_framebuffer_lookup() took a reference that has to be
		 * dropped on every path, including the failures. */
		drm_framebuffer_put(fb);
		return ret;
	}

	ret = loonggpu_bo_pin(rbo, LOONGGPU_GEM_DOMAIN_VRAM);
	if (unlikely(ret != 0)) {
		loonggpu_bo_unreserve(rbo);
		drm_framebuffer_put(fb);
		return ret;
	}

	/*
	 * From here on the request programs the layer and publishes its scanout
	 * BO, so it holds the display lock: two layer requests at once would
	 * interleave one request's registers with the other's state swap, and
	 * the BO that gets retired would be whichever the race left behind.
	 */
	mutex_lock(&adev->dc->layer_lock);
	afb->address = loonggpu_bo_gpu_offset(rbo);
	DRM_INFO("%s fb_id:%d afb address:%#llX\n", __func__, layer_display->fb_id, afb->address);
	DRM_INFO("%s l_width:%d l_height:%d\n", __func__, layer_display->l_width, layer_display->l_height);

	video_config_ok(adev, video_num, 0);

	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	reg_val &= ~(3 << 14);
	reg_val |= (RGB8 << 16) |
		   (layer_display->format << 14) |
		   (0xff << 6) | (1 << 5) |
		   (1 << 1) | (1 << 0 );
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], 0x3ffffff);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], 0x3ffffff);
	reg_val = (layer_display->l_width << 16) | layer_display->l_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[layer_num], 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);

	reg_val = (3 << 12) | (2 << 8) | (1 << 4) | (0 << 0);
	dc_writel(adev, gdc_reg->video_reg[video_num].chnorder[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].membase_low[layer_num], afb->address & 0xffffffff);
	dc_writel(adev, gdc_reg->video_reg[video_num].membase_hig[layer_num], afb->address >> 32);

	set_layer_cache(adev, link, layer_display->layer_num);

	video_config_ok(adev, video_num, 1);

	/* The registers now point at this buffer, so the layer state takes over
	 * the pin and the reference this call took, and the generation it moved
	 * off - already replaced once - can be released.  The one-call grace is
	 * what keeps the buffer a frame in flight may still be reading alive. */
	struct loonggpu_dc_video *dc_video =
		&adev->dc->link_info[link].crtc->dc_video;
	struct loonggpu_bo *retire = dc_video->layer_config[layer_num].retired_bo;
	dc_video->layer_config[layer_num].retired_bo =
		dc_video->layer_config[layer_num].scanout_bo;
	dc_video->layer_config[layer_num].scanout_bo = rbo;

	mutex_unlock(&adev->dc->layer_lock);

	loonggpu_bo_unreserve(rbo);
	loonggpu_bo_ref(rbo);
	dc_layer_bo_retire(retire);
	drm_framebuffer_put(fb);

	return ret;
}

int video_zoom_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_video_zoom *video_zoom = data;
	struct drm_crtc *crtc;
	u32 ret = 0;
	u32 link;
	u32 reg_val;
	int video_num;
	u32 layer_num = video_zoom->layer_num;

	if (layer_num >= LOONGGPU_DC_MAX_LAYERS ||
	    !dc_layer_dims_valid(video_zoom->l_width, video_zoom->l_height) ||
	    !dc_layer_dims_valid(video_zoom->sam_width, video_zoom->sam_height))
		return -EINVAL;

	crtc = drm_crtc_find(dev, filp, video_zoom->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", video_zoom->crtc_id);
		return -ENOENT;
	}
	DRM_INFO("[CRTC:%d:%s] index:%d\n", crtc->base.id, crtc->name, crtc->index);

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	DRM_INFO("%s back_width:%d back_height:%d scr_width:%d scr_height:%d\n", __func__,
		video_zoom->back_width, video_zoom->sam_height, video_zoom->l_width, video_zoom->l_height);

	mutex_lock(&adev->dc->layer_lock);
	video_config_ok(adev, video_num, 0);

	DRM_INFO("du:%#X dv:%#X\n", video_zoom->du, video_zoom->dv);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], video_zoom->du);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], video_zoom->dv);

	reg_val = (video_zoom->l_width << 16) | video_zoom->l_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);

	reg_val = (video_zoom->sam_width << 16) | video_zoom->sam_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[layer_num], (100 << 16)|100);
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&adev->dc->layer_lock);
	return ret;
}

int layer_zoom_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_layer_zoom *layer_zoom = data;
	struct drm_crtc *crtc;
	u32 ret = 0;
	u32 link;
	u32 layer_num;
	u32 reg_val;
	int video_num;

	crtc = drm_crtc_find(dev, filp, layer_zoom->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", layer_zoom->crtc_id);
		return -ENOENT;
	}
	DRM_INFO("[CRTC:%d:%s] index:%d\n", crtc->base.id, crtc->name, crtc->index);

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	layer_num = layer_zoom->layer_num;
	if (layer_num >= LOONGGPU_DC_MAX_LAYERS ||
	    !dc_layer_dims_valid(layer_zoom->l_width, layer_zoom->l_height))
		return -EINVAL;
	DRM_INFO("%s link:%d layer_num:%d\n", __func__, link, layer_zoom->layer_num);
	DRM_INFO("%s sam_width:%d sam_height:%d l_width:%d l_height:%d\n", __func__,
		layer_zoom->sam_width, layer_zoom->sam_height, layer_zoom->l_width, layer_zoom->l_height);

	mutex_lock(&adev->dc->layer_lock);
	video_config_ok(adev, video_num, 0);

	DRM_INFO("du:%#X dv:%#X\n", layer_zoom->du, layer_zoom->dv);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydu[layer_num], layer_zoom->du);
	dc_writel(adev, gdc_reg->video_reg[video_num].laydv[layer_num], layer_zoom->dv);

	reg_val = (layer_zoom->l_width << 16) | layer_zoom->l_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].laysize[layer_num], reg_val);

	reg_val = (layer_zoom->sam_width << 16) | layer_zoom->sam_height;
	dc_writel(adev, gdc_reg->video_reg[video_num].samsize[layer_num], reg_val);
	dc_writel(adev, gdc_reg->video_reg[video_num].picsize[layer_num], reg_val);

	dc_writel(adev, gdc_reg->video_reg[video_num].laypoint[layer_num], (100 << 16)|100);
	dc_writel(adev, gdc_reg->video_reg[video_num].samoff[layer_num], 0);

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&adev->dc->layer_lock);
	return ret;
}

int layer_tile_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_layer_tile *layer_tile = data;
	struct drm_crtc *crtc;
	u32 ret = 0;
	u32 link;
	u32 layer_num;
	u32 reg_val;
	int video_num;

	crtc = drm_crtc_find(dev, filp, layer_tile->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", layer_tile->crtc_id);
		return -ENOENT;
	}
	DRM_INFO("[CRTC:%d:%s] index:%d\n", crtc->base.id, crtc->name, crtc->index);

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	layer_num = layer_tile->layer_num;
	if (layer_num >= LOONGGPU_DC_MAX_LAYERS ||
	    !dc_layer_dims_valid(layer_tile->l_width, layer_tile->l_height))
		return -EINVAL;

	mutex_lock(&adev->dc->layer_lock);
	video_config_ok(adev, video_num, 0);

	switch (layer_tile->tile_mode) {
	case 0:
		reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
		reg_val &= ~(3 << 14);
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
		break;
	case 1: /* tile4 */
		reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
		reg_val &= ~(2 << 14);
		reg_val |= (2 << 14); /* tile24 */
		dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
		break;
	}

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&adev->dc->layer_lock);
	return ret;
}

int layer_rotate_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;
	struct drm_loonggpu_layer_rotate *layer_rotate = data;
	struct drm_crtc *crtc;
	u32 ret = 0;
	u32 link;
	u32 video_num;
	u32 layer_num;
	u32 reg_val;
	u32 angle;

	crtc = drm_crtc_find(dev, filp, layer_rotate->crtc_id);
	if (!crtc) {
		DRM_INFO("Unknown CRTC ID %d\n", layer_rotate->crtc_id);
		return -ENOENT;
	}
	DRM_INFO("[CRTC:%d:%s] index:%d\n", crtc->base.id, crtc->name, crtc->index);

	link = crtc->index;
	if (link >= adev->dc->link_info_count || !adev->dc->link_info[link].crtc)
		return -ENODEV;
	video_num = adev->dc->link_info[link].crtc->dc_video.video_num;
	layer_num = layer_rotate->layer_num;
	if (layer_num >= LOONGGPU_DC_MAX_LAYERS ||
	    !dc_layer_dims_valid(layer_rotate->l_width, layer_rotate->l_height))
		return -EINVAL;

	switch (layer_rotate->rotate_angle) {
	case 0:
		angle = 0;
		break;
	case 90:
		angle = 1;
		break;
	case 180:
		angle = 2;
		break;
	case 270:
		angle = 3;
		break;
	default:
		return -EINVAL;
	}

	mutex_lock(&adev->dc->layer_lock);
	video_config_ok(adev, video_num, 0);

	DRM_INFO("%s link:%d angle:%d layer:%d\n", __func__, link, angle, layer_rotate->layer_num);
	reg_val = dc_readl(adev, gdc_reg->video_reg[video_num].layinfo[layer_num]);
	reg_val &= ~(0x3 << 20);
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);
	reg_val |= ((angle & 0x3)<< 20);
	dc_writel(adev, gdc_reg->video_reg[video_num].layinfo[layer_num], reg_val);

	video_config_ok(adev, video_num, 1);

	mutex_unlock(&adev->dc->layer_lock);
	return ret;
}

int dc_get_meta_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	(void)data;
	(void)filp;

	if (!adev->accel_working)
		return -EBUSY;

	/*
	 * The zip meta buffer is a diagnostic, readable through the
	 * "loonggpu_zip_meta" debugfs node, which is deliberately not a stable
	 * ABI.  It is not handed to userspace through this ioctl: the ioctl is
	 * DRM_AUTH|DRM_RENDER_ALLOW, and a kernel-chosen path written as an ioctl
	 * side effect would let the kernel pick the file, the mode and the
	 * moment.
	 */
	return -EOPNOTSUPP;
}

int dc_set_meta_ioctl(struct drm_device *dev, void *data, struct drm_file *filp)
{
	struct loonggpu_device *adev = dev->dev_private;

	if (!adev->accel_working)
		return -EBUSY;

	if (!adev->zip_meta.ptr)
		return -ENODEV;

	memset(adev->zip_meta.ptr, 0x00, adev->zip_meta.table_size);

	DRM_INFO("Clear meta buffer\n");

	return 0;
}
