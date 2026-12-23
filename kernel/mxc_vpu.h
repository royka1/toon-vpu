/*
 * Copyright 2004-2011 Freescale Semiconductor, Inc. All Rights Reserved.
 */

/*
 * The code contained herein is licensed under the GNU Lesser General
 * Public License.  You may obtain a copy of the GNU Lesser General
 * Public License Version 2.1 or later at the following locations:
 *
 * http://www.opensource.org/licenses/lgpl-license.html
 * http://www.gnu.org/copyleft/lgpl.html
 */

/*!
 * @defgroup VPU Video Processor Unit Driver
 */

/*!
 * @file arch-mxc/mxc_vpu.h
 *
 * @brief VPU system initialization and file operation definition
 *
 * @ingroup VPU
 */

#ifndef __ASM_ARCH_MXC_VPU_H__
#define __ASM_ARCH_MXC_VPU_H__

#include <linux/fs.h>

struct vpu_mem_desc {
	u32 size;
	dma_addr_t phy_addr;
	u32 cpu_addr;		/* cpu address to free the dma mem */
	u32 virt_uaddr;		/* virtual user space address */
};

/* Size for pre-allocated work buffer (must fit max contiguous DMA block) */
#define WORK_BUF_SIZE_PREALLOC	0x20000  /* 128KB */

#define VPU_IOC_MAGIC  'V'

#define VPU_IOC_PHYMEM_ALLOC	_IO(VPU_IOC_MAGIC, 0)
#define VPU_IOC_PHYMEM_FREE	_IO(VPU_IOC_MAGIC, 1)
#define VPU_IOC_WAIT4INT	_IO(VPU_IOC_MAGIC, 2)
#define VPU_IOC_PHYMEM_DUMP	_IO(VPU_IOC_MAGIC, 3)
#define VPU_IOC_REG_DUMP	_IO(VPU_IOC_MAGIC, 4)
#define VPU_IOC_VL2CC_FLUSH	_IO(VPU_IOC_MAGIC, 5)
#define VPU_IOC_IRAM_SETTING	_IO(VPU_IOC_MAGIC, 6)
#define VPU_IOC_CLKGATE_SETTING	_IO(VPU_IOC_MAGIC, 7)
#define VPU_IOC_GET_WORK_ADDR   _IO(VPU_IOC_MAGIC, 8)
#define VPU_IOC_REQ_VSHARE_MEM	_IO(VPU_IOC_MAGIC, 9)
#define VPU_IOC_SYS_SW_RESET	_IO(VPU_IOC_MAGIC, 11)
#define VPU_IOC_GET_SHARE_MEM   _IO(VPU_IOC_MAGIC, 12)
#define VPU_IOC_QUERY_BITWORK_MEM  _IO(VPU_IOC_MAGIC, 13)
#define VPU_IOC_SET_BITWORK_MEM    _IO(VPU_IOC_MAGIC, 14)

/*
 * Kernel-side VPU register access. Userspace cannot reach the i.MX27
 * peripheral bus on this device (non-privileged accesses external-abort),
 * so the library proxies register reads/writes through these ioctls.
 */
struct vpu_reg_rw {
	u32 offset;	/* byte offset within the 4K VPU register window */
	u32 value;	/* value read (REG_READ) or to write (REG_WRITE) */
};
#define VPU_IOC_REG_READ	_IO(VPU_IOC_MAGIC, 20)
#define VPU_IOC_REG_WRITE	_IO(VPU_IOC_MAGIC, 21)

/*
 * Hardware YUV420 -> RGB565 (+ resize) via the i.MX27 eMMA PrP, done in the
 * kernel (userspace can't touch the peripheral bus, and this offloads the CPU
 * color-space conversion entirely). All addresses are physical (from the VPU
 * DMA pool or the framebuffer). The source is YUV420 planar: Y at src_y, Cb at
 * src_y + src_stride*src_h, Cr after that (matches the VPU decode output).
 */
struct vpu_prp_convert {
	u32 src_y;		/* phys addr of Y plane (YUV420 planar) */
	u32 src_w, src_h;	/* source dimensions */
	u32 src_stride;		/* Y line stride (>= src_w) */
	u32 dst_rgb;		/* phys addr of RGB565 output */
	u32 dst_w, dst_h;	/* output dimensions (PrP resizes src -> dst) */
	u32 dst_stride;		/* output line stride in bytes (>= dst_w*bytes_per_pixel) */
	u32 dst_bpp;		/* output bits per pixel: 16 (RGB565) or 32 (XRGB8888) */
	u32 in_fmt;		/* 0=YUV420 (default), PRP_PIXIN_RGB565=0x2CA00565 for RGB565 input */
};
#define VPU_IOC_PRP_CONVERT	_IO(VPU_IOC_MAGIC, 22)

/*
 * Hardware YUV420 -> RGB565 via the i.MX27 eMMA Post-Processor. Same ABI as
 * VPU_IOC_PRP_CONVERT so userspace can try PP first and fall back to PrP.
 * Initial kernel support is intentionally limited to 1:1 output size.
 */
struct vpu_pp_convert {
	u32 src_y;
	u32 src_w, src_h;
	u32 src_stride;
	u32 dst_rgb;
	u32 dst_w, dst_h;
	u32 dst_stride;
	u32 dst_bpp;		/* output bits per pixel: 16 or 32 */
	u32 src_qp;		/* physical addr of QP buffer for deblock; 0 = off */
};
#define VPU_IOC_PP_CONVERT	_IO(VPU_IOC_MAGIC, 23)

/*
 * Runtime PP YUV->RGB CSC adjustment. Coefficients are the raw hardware
 * fixed-point values:
 *   R = C0*(Y-X0) + C1*(Cr-128)
 *   G = C0*(Y-X0) - C2*(Cb-128) - C3*(Cr-128)
 *   B = C0*(Y-X0) + C4*(Cb-128)
 * c0..c3 are 8-bit, c4 is 9-bit, x0 is 0 or 1 (0 or 16 luma offset).
 */
struct vpu_pp_csc {
	u32 c0, c1, c2, c3, c4, x0;
};
#define VPU_IOC_PP_SET_CSC	_IO(VPU_IOC_MAGIC, 24)
#define VPU_IOC_PP_GET_CSC	_IO(VPU_IOC_MAGIC, 25)

/*
 * Like VPU_IOC_PP_CONVERT, but shows only a part of the picture (zoom): src_y
 * is the first luma sample of that part, src_cb and src_cr are the chroma
 * samples belonging to it, src_w x src_h its size and src_stride still that of
 * the whole picture. All three addresses must be a multiple of 4, so the part
 * starts at a multiple of 8 pixels, on an even line. No deblocking.
 *
 * A NULL argument fails with EFAULT. Drivers without this ioctl return 0 for
 * it, like for any other they don't know, so that is how to tell.
 */
struct vpu_pp_convert_part {
	struct vpu_pp_convert cvt;
	u32 src_cb, src_cr;
};
#define VPU_IOC_PP_CONVERT_PART	_IO(VPU_IOC_MAGIC, 26)

#define BIT_CODE_RUN			0x000
#define BIT_CODE_DOWN			0x004
#define	BIT_INT_CLEAR			0x00C
#define	BIT_INT_STATUS			0x010
#define	BIT_CODE_RESET			0x014  /* W=1: hold BIT proc in reset */

#define BIT_WORK_CTRL_BUF_BASE		0x100
#define BIT_WORK_CTRL_BUF_REG(i)	(BIT_WORK_CTRL_BUF_BASE + i * 4)
#define BIT_CODE_BUF_ADDR		BIT_WORK_CTRL_BUF_REG(0)
#define BIT_WORK_BUF_ADDR		BIT_WORK_CTRL_BUF_REG(1)
#define BIT_PARA_BUF_ADDR		BIT_WORK_CTRL_BUF_REG(2)
#define BIT_BIT_STREAM_CTRL		BIT_WORK_CTRL_BUF_REG(3)
#define BIT_FRAME_MEM_CTRL		BIT_WORK_CTRL_BUF_REG(4)
#define BIT_BIT_STREAM_PARAM		BIT_WORK_CTRL_BUF_REG(5)

#define BIT_RESET_CTRL			0x11C

/* i could be 0, 1, 2, 3 */
#define	BIT_RD_PTR_BASE			0x120
#define BIT_RD_PTR_REG(i)		(BIT_RD_PTR_BASE + i * 8)
#define BIT_WR_PTR_REG(i)		(BIT_RD_PTR_BASE + i * 8 + 4)

/* i could be 0, 1, 2, 3 */
#define BIT_FRM_DIS_FLG_BASE		0x140
#define	BIT_FRM_DIS_FLG_REG(i)		(BIT_FRM_DIS_FLG_BASE + i * 4)

#define BIT_BUSY_FLAG			0x160
#define BIT_RUN_COMMAND			0x164
#define BIT_INT_ENABLE			0x170

#define	BITVAL_PIC_RUN			8

#define	VPU_SLEEP_REG_VALUE		10
#define	VPU_WAKE_REG_VALUE		11

#endif
