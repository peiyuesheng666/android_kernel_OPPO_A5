/* SPDX-License-Identifier: GPL-2.0-only */
/* PBAM00 A.35 gralloc and Venus VE4.4 use the original two-field NV12
 * UBWC allocation, including 48 stride lines of padding. Keep the real
 * plane layout and the vb2 capacity checks; newer Venus padding belongs
 * to a different userspace ABI. Local to this device's vidc_3x decoder.
 */
#ifndef _PBAM00_VENUS_LAYOUT_H_
#define _PBAM00_VENUS_LAYOUT_H_
static inline unsigned int pbam00_nv12_ubwc_size(unsigned int width,
                                               unsigned int height)
{
#ifdef CONFIG_MACH_OPPO_A5
    const unsigned int color_fmt = COLOR_FMT_NV12_UBWC;
    const unsigned int extra_size = 16 * 1024; /* A.35 extradata */
    unsigned int y_stride, uv_stride, y_sclines, uv_sclines;
    unsigned int y_ubwc_plane, uv_ubwc_plane, y_meta_plane, uv_meta_plane;
    unsigned int y_meta_stride, y_meta_scanlines;
    unsigned int uv_meta_stride, uv_meta_scanlines, size;

    if (!width || !height)
        return 0;
    y_stride = VENUS_Y_STRIDE(color_fmt, width);
    uv_stride = VENUS_UV_STRIDE(color_fmt, width);
		y_sclines = VENUS_Y_SCANLINES(color_fmt, (height+1)>>1);
		y_ubwc_plane = MSM_MEDIA_ALIGN(y_stride * y_sclines, 4096);
		uv_sclines = VENUS_UV_SCANLINES(color_fmt, (height+1)>>1);
		uv_ubwc_plane = MSM_MEDIA_ALIGN(uv_stride * uv_sclines, 4096);
		y_meta_stride = VENUS_Y_META_STRIDE(color_fmt, width);
		y_meta_scanlines =
			VENUS_Y_META_SCANLINES(color_fmt, (height+1)>>1);
		y_meta_plane = MSM_MEDIA_ALIGN(
			y_meta_stride * y_meta_scanlines, 4096);
		uv_meta_stride = VENUS_UV_META_STRIDE(color_fmt, width);
		uv_meta_scanlines =
			VENUS_UV_META_SCANLINES(color_fmt, (height+1)>>1);
		uv_meta_plane = MSM_MEDIA_ALIGN(uv_meta_stride *
			uv_meta_scanlines, 4096);

		size = (y_ubwc_plane + uv_ubwc_plane + y_meta_plane +
			uv_meta_plane)*2 +
			((extra_size + 8192 > 48 * y_stride) ?
			 extra_size + 8192 : 48 * y_stride);
		size = MSM_MEDIA_ALIGN(size, 4096);

    return size;
#else
    return VENUS_BUFFER_SIZE(COLOR_FMT_NV12_UBWC, width, height);
#endif
}
#endif
