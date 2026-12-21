// SPDX-License-Identifier: GPL-2.0-only
/*
 * zen_mtk_ovl.c - MediaTek display overlay ioctl contract.
 *
 * The vendor mtk-drm display stack is not part of the GKI source tree, so
 * this port keeps the ABI surface: caps reports the MediaTek backend with no
 * pixel/frame or refresh capability (features = 0), and every operation that
 * would need the vendor overlay returns -EOPNOTSUPP.
 */
#include <linux/kernel.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <uapi/linux/paradise_uapi.h>

long zen_mtk_ovl_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	(void)file;

	switch (_IOC_NR(cmd)) {
	case 0x60: {
		struct paradise_msm_caps caps;

		memset(&caps, 0, sizeof(caps));
		caps.abi = PARADISE_MSM_PIXEL_ABI;
		caps.features = 0;
		caps.max_width = PARADISE_MSM_MAX_WIDTH;
		caps.max_height = PARADISE_MSM_MAX_HEIGHT;
		caps.max_frame_bytes = PARADISE_MSM_MAX_FRAME_BYTES;
		caps.format = PARADISE_MSM_FORMAT_ARGB8888_PREMULTIPLIED;
		caps.width = 0;
		caps.height = 0;
		caps.refresh_hz = 0;
		caps.attached = 0;
		return copy_to_user((void __user *)arg, &caps, sizeof(caps))
			? -EFAULT : 0;
	}
	case 0x61:	/* init */
	case 0x62:	/* submit pixels */
	case 0x63:	/* set refresh */
		return -EOPNOTSUPP;
	case 0x64:	/* close */
		return 0;
	default:
		return -ENOTTY;
	}
}
