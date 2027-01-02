/*
 * 86Box    A hypervisor and IBM PC system emulator that specializes in
 *          running old operating systems and software designed for IBM
 *          PC systems and compatibles from 1981 through fairly recent
 *          system designs based on the PCI bus.
 *
 *          This file is part of the 86Box distribution.
 *
 *          ATI Radeon R100 (Radeon 7200 / Rage6) -- register and identity constants.
 *
 *          Register offsets and bit definitions verified against Linux DRM
 *          r100d.h / radeon_reg.h and xf86-video-ati.
 */
#ifndef VIDEO_ATI_RADEON_REGS_H
#define VIDEO_ATI_RADEON_REGS_H
/* clang-format off */

/* PCI identity: ATI Radeon R100 (QD = 0x5144, Radeon 7200) and R200 (Radeon 8500). */
#define RADEON_PCI_VENDOR           0x1002
#define RADEON_PCI_DEVICE_R100_QD   0x5144
#define RADEON_PCI_DEVICE_R200_QL   0x514c /* Radeon 8500 Retail / LE */
#define RADEON_PCI_DEVICE_R200_QM   0x514d /* Radeon 9100 */
#define RADEON_PCI_DEVICE_R200_BB   0x4242 /* All-in-Wonder Radeon 8500DV */
#define RADEON_ROM_STRAP_SUBSYS     0x74 /* ROM bytes 0x74-0x77: subsys VID, DID (LE) */

/* PCI capability chain:
   AGP card: 0x34 -> 0x50 (AGP 2.0 4x) -> 0x5c (PMI 1.1) -> 0x00.
   PCI card: 0x34 -> 0x5c (PMI 1.1) -> 0x00. */
#define RADEON_PCI_CAP_PTR          0x50
#define RADEON_AGP_CAP_ID           0x02
#define RADEON_AGP_NEXT_PTR         0x5c
#define RADEON_AGP_REV              0x20       /* AGP 2.0 */
#define RADEON_AGP_STATUS           0x1f000207 /* RQ 0x1f, SBA, 4x/2x/1x */
#define RADEON_AGP_COMMAND_SBA_EN   0x00000200
#define RADEON_AGP_COMMAND_MASK     0xff000107
#define RADEON_PMI_CAP_ID           0x01
#define RADEON_PMI_PMC              0x0602     /* PMI 1.1, D1/D2 */

/* BAR sizes:
   BAR0: 64 MB or 128 MB linear framebuffer aperture
   BAR1: 256-byte I/O register block
   BAR2: 64 KB memory-mapped register block (R100/R200 3D/TCL regs extend past 0x2000) */
#define RADEON_LFB_SIZE             0x04000000u /* 64 MB */
#define RADEON_LFB_SIZE_128MB       0x08000000u /* 128 MB */
#define RADEON_VRAM_MAX_BLOCKS      2048u       /* 2048 x 64 KB = 128 MB max VRAM */
#define RADEON_VRAM_BLOCK_MASK      2047u
#define RADEON_IO_SIZE              0x00000100u /* 256 B */
#define RADEON_MMIO_SIZE            0x00010000u /* 64 KB */
#define RADEON_ROM_SIZE             0x00020000u /* 128 KB ROM BAR window */

#define RADEON_ROM_PATH_7200        "roms/video/ati_radeon/radeon7200_155-155mhz.VBI"
#define RADEON_ROM_PATH_8500_AIW    "roms/video/ati_radeon/radeon8500_AIW.VBI"
#define RADEON_ROM_PATH_8500        "roms/video/ati_radeon/radeon8500.VBI"

/* Reference oscillator (XTALIN): 27.00 MHz from Radeon 7200 PLL info block. */
#define RADEON_REF_FREQ_HZ          27000000.0

/* ------------------------------------------------------------------ */
/* Host / Bus / Config / Interrupt registers (0x0000 - 0x01ff).       */
/* ------------------------------------------------------------------ */
#define RADEON_MM_INDEX             0x0000
#define RADEON_MM_DATA              0x0004
#define RADEON_MM_INDEX_MM_APER     0x80000000u
#define RADEON_MM_INDEX_MM_ADDR     0x07fffffcu

#define RADEON_CLOCK_CNTL_INDEX     0x0008
#define RADEON_CLOCK_CNTL_DATA      0x000c
#define RADEON_PLL_ADDR_MASK        0x3fu      /* [5:0] 6-bit PLL register index on R100 */
#define RADEON_PLL_WR_EN            (1u << 7)
#define RADEON_PPLL_DIV_SEL_SHIFT   8          /* [9:8] */

#define RADEON_BIOS_0_SCRATCH       0x0010
#define RADEON_BIOS_1_SCRATCH       0x0014
#define RADEON_BIOS_2_SCRATCH       0x0018
#define RADEON_BIOS_3_SCRATCH       0x001c
#define RADEON_BIOS_4_SCRATCH       0x0020
#define RADEON_BIOS_5_SCRATCH       0x0024
#define RADEON_BIOS_6_SCRATCH       0x0028
#define RADEON_BIOS_7_SCRATCH       0x002c

#define RADEON_BUS_CNTL             0x0030
#define RADEON_BUS_CNTL1            0x0034
#define RADEON_BUS_CNTL_DEFAULT     0x5133a3b0u
#define RADEON_BUS_MASTER_DIS       (1u << 6)

#define RADEON_MEM_VGA_WP_SEL       0x0038
#define RADEON_MEM_VGA_RP_SEL       0x003c
#define RADEON_VGA_PAGE_SIZE        0x2000u    /* 8 KB */

#define RADEON_GEN_INT_CNTL         0x0040
#define RADEON_GEN_INT_STATUS       0x0044
#define RADEON_CRTC_VBLANK_MASK     (1u << 0)
#define RADEON_CRTC_VLINE_MASK      (1u << 1)
#define RADEON_CRTC_VSYNC_MASK      (1u << 2)
#define RADEON_SW_INT_ENABLE        (1u << 25)
#define RADEON_SW_INT_TEST          (1u << 25)
#define RADEON_SW_INT_TEST_ACK      (1u << 25)
#define RADEON_SW_INT_FIRE          (1u << 26)
#define RADEON_GUI_IDLE_MASK        (1u << 19)

#define RADEON_CRTC_GEN_CNTL        0x0050
#define RADEON_CRTC_EXT_CNTL        0x0054
#define RADEON_DAC_CNTL             0x0058
#define RADEON_CRTC_STATUS          0x005c

#define RADEON_CRTC_GEN_CNTL_DEFAULT 0x04000000u /* CRTC_DISP_REQ_EN_B = 1 */
#define RADEON_CRTC_DBL_SCAN_EN     (1u << 0)
#define RADEON_CRTC_INTERLACE_EN    (1u << 1)
#define RADEON_CRTC_PIX_WIDTH_SHIFT 8          /* [10:8] 1=4 2=8 3=15 4=16 5=24 6=32 bpp */
#define RADEON_CRTC_CUR_EN          (1u << 16)
#define RADEON_CRTC_CUR_MODE_MASK   (7u << 20)
#define RADEON_CRTC_CUR_MODE_SHIFT  20         /* 0=mono, 1=24bpp, 2=ARGB32 */
#define RADEON_CRTC_EXT_DISP_EN     (1u << 24)
#define RADEON_CRTC_EN              (1u << 25)
#define RADEON_CRTC_DISP_REQ_EN_B   (1u << 26)

#define RADEON_CRTC_EXT_CNTL_DEFAULT 0x00000000u
#define RADEON_CRTC_VGA_ATI_LINEAR  (1u << 3)
#define RADEON_CRTC_VGA_XCRT_CNT_EN (1u << 6)
#define RADEON_CRTC_HSYNC_DIS       (1u << 8)
#define RADEON_CRTC_VSYNC_DIS       (1u << 9)
#define RADEON_CRTC_DISPLAY_DIS     (1u << 10)
#define RADEON_CRTC_CRT_ON          (1u << 15)
#define RADEON_VGA_MEM_PS_EN        (1u << 19)

#define RADEON_DAC_CMP_EN           (1u << 3)
#define RADEON_DAC_CMP_OUTPUT       (1u << 7)
#define RADEON_DAC_8BIT_EN          (1u << 8)
#define RADEON_DAC_VGA_ADR_EN       (1u << 13)
#define RADEON_DAC_PDWN             (1u << 15)
#define RADEON_DAC_MASK_SHIFT       24
#define RADEON_DAC_CNTL_DEFAULT     0xff002002u /* 6-bit VGA DAC at reset (DAC_8BIT_EN=0) */

#define RADEON_CRTC_VBLANK_CUR      (1u << 0)
#define RADEON_CRTC_VBLANK_SAVE     (1u << 1)
#define RADEON_CRTC_VBLANK_SAVE_CLR (1u << 1)

/* GPIO DDC channels (0x0060 - 0x006c). */
#define RADEON_GPIO_VGA_DDC         0x0060
#define RADEON_GPIO_DVI_DDC         0x0064
#define RADEON_GPIO_MONID           0x0068
#define RADEON_GPIO_CRT2_DDC        0x006c
#define RADEON_GPIO_A_0             (1u << 0)
#define RADEON_GPIO_A_1             (1u << 1)
#define RADEON_GPIO_A_2             (1u << 2)
#define RADEON_GPIO_Y_0             (1u << 8)
#define RADEON_GPIO_Y_1             (1u << 9)
#define RADEON_GPIO_Y_2             (1u << 10)
#define RADEON_GPIO_EN_0            (1u << 16)
#define RADEON_GPIO_EN_1            (1u << 17)
#define RADEON_GPIO_EN_2            (1u << 18)
#define RADEON_GPIO_MASK_0          (1u << 24)
#define RADEON_GPIO_MASK_1          (1u << 25)
#define RADEON_GPIO_MASK_2          (1u << 26)

/* Hardware I2C master (0x0090 - 0x0098). */
#define RADEON_I2C_CNTL_0           0x0090
#define RADEON_I2C_CNTL_1           0x0094
#define RADEON_I2C_DATA             0x0098

/* Palette (0x00b0 - 0x00b8). */
#define RADEON_PALETTE_INDEX        0x00b0
#define RADEON_PALETTE_DATA         0x00b4
#define RADEON_PALETTE_30_DATA      0x00b8

/* Config & Memory Controller (0x00e0 - 0x01ff). */
#define RADEON_DAC_CNTL2            0x007c
#define RADEON_DAC2_PALETTE_ACC_CTL (1u << 5)
#define RADEON_CONFIG_CNTL          0x00e0
#define RADEON_CFG_VGA_IO_DIS       (1u << 9)
#define RADEON_CFG_ATI_REV_A13      (2u << 16)
#define RADEON_CFG_ATI_REV_ID_MASK  (0xfu << 16)
#define RADEON_CONFIG_XSTRAP        0x00e4
#define RADEON_XSTRAP_VGA_DISABLE   (1u << 0)
#define RADEON_XSTRAP_ADDIN_CARD    (1u << 28)
#define RADEON_CONFIG_BONDS         0x00e8
#define RADEON_TEST_DEBUG_CNTL      0x0120
#define RADEON_TEST_DEBUG_MUX       0x0124
#define RADEON_TEST_DEBUG_CLK_SHIFT 8
#define RADEON_RBBM_SOFT_RESET      0x00f0
#define RADEON_SOFT_RESET_CP        (1u << 0)
#define RADEON_SOFT_RESET_HI        (1u << 1)
#define RADEON_SOFT_RESET_SE        (1u << 2)
#define RADEON_SOFT_RESET_RE        (1u << 3)
#define RADEON_SOFT_RESET_PP        (1u << 4)
#define RADEON_SOFT_RESET_E2        (1u << 5)
#define RADEON_SOFT_RESET_RB        (1u << 6)
#define RADEON_SOFT_RESET_HDP       (1u << 7)

#define RADEON_CONFIG_MEMSIZE       0x00f8
#define RADEON_CONFIG_APER_0_BASE   0x0100
#define RADEON_CONFIG_APER_1_BASE   0x0104
#define RADEON_CONFIG_APER_SIZE     0x0108
#define RADEON_CONFIG_REG_1_BASE    0x010c
#define RADEON_CONFIG_REG_APER_SIZE 0x0110
#define RADEON_PAD_AGPINPUT_DELAY   0x0164
#define RADEON_PAD_CTLR_STRENGTH    0x0168
#define RADEON_PAD_CTLR_UPDATE      0x016c
#define RADEON_AGP_BASE             0x0170
#define RADEON_AGP_CNTL             0x0174
#define RADEON_HOST_PATH_CNTL       0x0130
#define RADEON_HDP_SOFT_RESET       (1u << 26)
#define RADEON_HDP_APER_CNTL        (1u << 23)

#define RADEON_MEM_CNTL             0x0140
#define RADEON_MEM_TIMING_CNTL      0x0144
#define RADEON_MC_FB_LOCATION       0x0148
#define RADEON_MC_AGP_LOCATION      0x014c
#define RADEON_MC_STATUS            0x0150
#define RADEON_MC_STATUS_IDLE       0x00000007u /* PWRUP_COMPL_A|B | MC_IDLE */
#define RADEON_MEM_INIT_LAT_TIMER   0x0154
#define RADEON_MEM_SDRAM_MODE_REG   0x0158
#define RADEON_MEM_STR_CNTL         0x0150
#define RADEON_MEM_REFRESH_CNTL     0x0178
#define RADEON_MC_AGP_BASE_2        0x015c

/* PCI GART (AIC) registers (0x01d0 - 0x01ec). */
#define RADEON_AIC_CNTL             0x01d0
#define RADEON_PCIGART_TRANSLATE_EN (1u << 0)
#define RADEON_AIC_STAT             0x01d4
#define RADEON_AIC_PT_BASE          0x01d8
#define RADEON_AIC_LO_ADDR          0x01dc
#define RADEON_AIC_HI_ADDR          0x01e0
#define RADEON_AIC_TLB_ADDR         0x01e4
#define RADEON_AIC_TLB_DATA         0x01e8

/* ------------------------------------------------------------------ */
/* CRTC & Hardware Cursor (0x0200 - 0x02ff).                          */
/* ------------------------------------------------------------------ */
#define RADEON_CRTC_H_TOTAL_DISP    0x0200
#define RADEON_CRTC_H_SYNC_STRT_WID 0x0204
#define RADEON_CRTC_V_TOTAL_DISP    0x0208
#define RADEON_CRTC_V_SYNC_STRT_WID 0x020c
#define RADEON_CRTC_VLINE_CRNT_VLINE 0x0210
#define RADEON_CRTC_CRNT_FRAME      0x0214
#define RADEON_CRTC_GUI_TRIG_VLINE  0x0218
#define RADEON_CRTC_DEBUG           0x021c
#define RADEON_CRTC_OFFSET_RIGHT    0x0220
#define RADEON_CRTC_OFFSET          0x0224
#define RADEON_CRTC_OFFSET_LOCK     (1u << 31)
#define RADEON_CRTC_OFFSET_CNTL     0x0228
#define RADEON_CRTC_TILE_EN         (1u << 15)
#define RADEON_CRTC_OFFSET_FLIP_CNTL (1u << 16)
#define RADEON_CRTC_PITCH           0x022c
#define RADEON_DISPLAY_BASE_ADDR    0x023c

#define RADEON_OVR_CLR              0x0230
#define RADEON_OVR_WID_LEFT_RIGHT   0x0234
#define RADEON_OVR_WID_TOP_BOTTOM   0x0238

#define RADEON_CUR_OFFSET           0x0260
#define RADEON_CUR_LOCK             (1u << 31)
#define RADEON_CUR_HORZ_VERT_POSN   0x0264
#define RADEON_CUR_HORZ_VERT_OFF    0x0268
#define RADEON_CUR_CLR0             0x026c
#define RADEON_CUR_CLR1             0x0270

/* Display misc / TV / FP stubs & R200 dual-head CRTC2/DAC2. */
#define RADEON_FP_GEN_CNTL          0x0284
#define RADEON_FP2_GEN_CNTL         0x0288
#define RADEON_FP_HORZ_STRETCH      0x028c
#define RADEON_FP_VERT_STRETCH      0x0290
#define RADEON_LVDS_GEN_CNTL        0x02d0
#define RADEON_GRPH_BUFFER_CNTL     0x02f0
#define RADEON_TMDS_TRANSMITTER_CNTL 0x02a4
#define RADEON_CRTC2_H_TOTAL_DISP   0x0300
#define RADEON_CRTC2_H_SYNC_STRT_WID 0x0304
#define RADEON_CRTC2_V_TOTAL_DISP   0x0308
#define RADEON_CRTC2_V_SYNC_STRT_WID 0x030c
#define RADEON_CRTC2_VLINE_CRNT_VLINE 0x0310
#define RADEON_CRTC2_CRNT_FRAME     0x0314
#define RADEON_CRTC2_GUI_TRIG_VLINE 0x0318
#define RADEON_CRTC2_OFFSET         0x0324
#define RADEON_CRTC2_OFFSET_CNTL    0x0328
#define RADEON_CRTC2_PITCH          0x032c
#define RADEON_CRTC2_DISPLAY_BASE_ADDR 0x033c
#define RADEON_CUR2_OFFSET          0x0360
#define RADEON_CUR2_HORZ_VERT_POSN  0x0364
#define RADEON_CUR2_HORZ_VERT_OFF   0x0368
#define RADEON_CUR2_CLR0            0x036c
#define RADEON_CUR2_CLR1            0x0370
#define RADEON_GRPH2_BUFFER_CNTL    0x03f0
#define RADEON_CRTC2_GEN_CNTL       0x03f8
#define RADEON_CRTC2_STATUS         0x03fc
#define RADEON_TV_MASTER_CNTL       0x0800
#define RADEON_TV_DAC_CNTL          0x088c
#define RADEON_DISP_MISC_CNTL       0x0d00
#define RADEON_DISP_PWR_MAN         0x0d08
#define RADEON_DISP_HW_DEBUG        0x0d14
#define RADEON_DISP_MERGE_CNTL      0x0d60
#define RADEON_DISP_OUTPUT_CNTL     0x0d64
#define RADEON_DISP2_MERGE_CNTL     0x0d68
#define RADEON_DAC_EXT_CNTL         0x0280
#define RADEON_SE_CNTL_STATUS       0x2140

/* ------------------------------------------------------------------ */
/* Command Processor (CP) registers (0x0700 - 0x07ff, Phase 2).       */
/* ------------------------------------------------------------------ */
#define RADEON_CP_RB_BASE           0x0700
#define RADEON_CP_RB_CNTL           0x0704
#define RADEON_RB_BUFSZ_MASK        0x3fu
#define RADEON_RB_NO_UPDATE         (1u << 27)
#define RADEON_RB_RPTR_WR_ENA       (1u << 31)
#define RADEON_CP_RB_RPTR_ADDR      0x070c
#define RADEON_CP_RB_RPTR           0x0710
#define RADEON_CP_RB_WPTR           0x0714
#define RADEON_CP_RB_WPTR_DELAY     0x0718
#define RADEON_CP_RB_RPTR_WR        0x071c
#define RADEON_CP_DMA_SRC           0x0720
#define RADEON_CP_DMA_DST           0x0724
#define RADEON_CP_DMA_CMD           0x0728
#define RADEON_CP_IB2_BASE          0x0730
#define RADEON_CP_IB2_BUFSZ         0x0734
#define RADEON_CP_IB_BASE           0x0738
#define RADEON_CP_IB_BUFSZ          0x073c
#define RADEON_CP_CSQ_CNTL          0x0740
#define RADEON_CSQ_MODE_SHIFT       28
#define RADEON_CSQ_PRIDIS_INDDIS    0u
#define RADEON_CSQ_PRIPIO_INDDIS    1u
#define RADEON_CSQ_PRIBM_INDDIS     2u
#define RADEON_CSQ_PRIPIO_INDBM     3u
#define RADEON_CSQ_PRIBM_INDBM      4u
#define RADEON_CSQ_PRIPIO_INDPIO    15u
#define RADEON_CP_CSQ_MODE          0x0744
#define RADEON_SCRATCH_UMSK         0x0770
#define RADEON_SCRATCH_ADDR         0x0774
#define RADEON_DMA_GUI_STAT         0x0790
#define RADEON_DMA_VID_STAT         0x07b0
#define RADEON_CP_STAT              0x07c0
#define RADEON_CP_ME_CNTL           0x07d0
#define RADEON_CP_ME_RAM_ADDR       0x07d4
#define RADEON_CP_ME_RAM_RADDR      0x07d8
#define RADEON_CP_ME_RAM_DATAH      0x07dc
#define RADEON_CP_ME_RAM_DATAL      0x07e0
#define RADEON_CP_CSQ_ADDR          0x07f0
#define RADEON_CP_CSQ_DATA          0x07f4
#define RADEON_CP_CSQ_STAT          0x07f8
#define RADEON_CP_CSQ2_STAT         0x07fc
#define RADEON_CP_CSQ_APER_PRIMARY  0x1000
#define RADEON_CP_CSQ_APER_PRI_END  0x12fc
#define RADEON_CP_CSQ_APER_INDIRECT 0x1300
#define RADEON_CP_CSQ_APER_IND_END  0x13fc

/* PM4 Type-3 Opcodes */
#define RADEON_PKT3_NOP                   0x10
#define RADEON_PKT3_PAINT_NC              0x11
#define RADEON_PKT3_NEXT_CHAR             0x19
#define RADEON_PKT3_BITBLT_NC             0x1b
#define RADEON_PKT3_PLY_NEXTSCAN          0x1d
#define RADEON_PKT3_SET_SCISSORS          0x1e
#define RADEON_PKT3_3D_RNDR_GEN_INDX_PRIM 0x23
#define RADEON_PKT3_LOAD_MICROCODE        0x24
#define RADEON_PKT3_3D_RNDR_GEN_PRIM      0x25
#define RADEON_PKT3_WAIT_FOR_IDLE         0x26
#define RADEON_PKT3_3D_DRAW_VBUF          0x28
#define RADEON_PKT3_3D_DRAW_IMMD          0x29
#define RADEON_PKT3_3D_DRAW_INDX          0x2a
#define RADEON_PKT3_LOAD_PALETTE          0x2c
#define RADEON_PKT3_3D_LOAD_VBPNTR        0x2f
#define RADEON_PKT3_3D_CLEAR_ZMASK        0x32
#define RADEON_PKT3_INDX_BUFFER           0x33
#define RADEON_PKT3_3D_DRAW_VBUF_2        0x34
#define RADEON_PKT3_3D_DRAW_IMMD_2        0x35
#define RADEON_PKT3_3D_DRAW_INDX_2        0x36
#define RADEON_PKT3_3D_CLEAR_HIZ          0x37
#define RADEON_PKT3_CNTL_PAINT            0x91
#define RADEON_PKT3_CNTL_BITBLT           0x92
#define RADEON_PKT3_CNTL_SMALLTEXT        0x93
#define RADEON_PKT3_CNTL_HOSTDATA_BLT     0x94
#define RADEON_PKT3_CNTL_POLYLINE         0x95
#define RADEON_PKT3_CNTL_POLYSCANLINES    0x98
#define RADEON_PKT3_CNTL_PAINT_MULTI      0x9a
#define RADEON_PKT3_CNTL_BITBLT_MULTI     0x9b
#define RADEON_PKT3_CNTL_TRANS_BITBLT     0x9c

#define RADEON_GMC_LD_BRUSH_Y_X           (1u << 31)

/* ------------------------------------------------------------------ */
/* Surface aperture translation (0x0b00 - 0x0b80).                    */
/* ------------------------------------------------------------------ */
#define RADEON_SURFACE_CNTL         0x0b00
#define RADEON_SURF_TRANSLATION_DIS (1u << 8)
#define RADEON_SURFACE0_LOWER_BOUND 0x0b04
#define RADEON_SURFACE0_UPPER_BOUND 0x0b08
#define RADEON_SURFACE0_INFO        0x0b0c
#define RADEON_NUM_SURFACES         8

/* ------------------------------------------------------------------ */
/* RBBM & PCI mirror (0x0e00 - 0x0fff).                               */
/* ------------------------------------------------------------------ */
#define RADEON_RBBM_STATUS          0x0e40
#define RADEON_RBBM_FIFOCNT_IDLE    64u
#define RADEON_RBBM_ACTIVE          (1u << 31)
#define RADEON_RBBM_CNTL            0x00ec

#define RADEON_PCI_CFG_MIRROR_BASE  0x0f00
#define RADEON_PCI_CFG_MIRROR_END   0x0fff

/* ------------------------------------------------------------------ */
/* PLL indexed registers (accessed via CLOCK_CNTL_INDEX / DATA).      */
/* ------------------------------------------------------------------ */
#define RADEON_PLL_CLK_PIN_CNTL     0x01
#define RADEON_PLL_PPLL_CNTL        0x02
#define RADEON_PLL_PPLL_REF_DIV     0x03
#define RADEON_PLL_PPLL_DIV_0       0x04
#define RADEON_PLL_PPLL_DIV_1       0x05
#define RADEON_PLL_PPLL_DIV_2       0x06
#define RADEON_PLL_PPLL_DIV_3       0x07
#define RADEON_PLL_VCLK_ECP_CNTL    0x08
#define RADEON_PLL_HTOTAL_CNTL      0x09
#define RADEON_PLL_M_SPLL_REF_FB_DIV 0x0a
#define RADEON_PLL_AGP_PLL_CNTL     0x0b
#define RADEON_PLL_SPLL_CNTL        0x0c
#define RADEON_PLL_SCLK_CNTL        0x0d
#define RADEON_PLL_MPLL_CNTL        0x0e
#define RADEON_PLL_MDLL_CKO         0x0f
#define RADEON_PLL_MDLL_RDCKA       0x10
#define RADEON_PLL_MDLL_RDCKB       0x11
#define RADEON_PLL_MCLK_CNTL        0x12
#define RADEON_PLL_TEST_CNTL        0x13
#define RADEON_PLL_CLK_PWRMGT_CNTL  0x14
#define RADEON_PLL_P2PLL_CNTL       0x2a
#define RADEON_PLL_P2PLL_REF_DIV    0x2b
#define RADEON_PLL_P2PLL_DIV_0      0x2c
#define RADEON_PLL_PIXCLKS_CNTL     0x2d
#define RADEON_PLL_COUNT            64

#define RADEON_PPLL_RESET           (1u << 0)
#define RADEON_PPLL_ATOMIC_UPDATE_EN (1u << 16)
#define RADEON_PPLL_REF_DIV_MASK    0x03ffu
#define RADEON_PPLL_ATOMIC_UPDATE_W (1u << 15)
#define RADEON_PPLL_ATOMIC_UPDATE_R (1u << 15)
#define RADEON_PPLL_FB_DIV_MASK     0x07ffu
#define RADEON_PPLL_POST_DIV_SHIFT  16
#define RADEON_PPLL_POST_DIV_MASK   7u
#define RADEON_VCLK_SRC_SEL_MASK    3u
#define RADEON_VCLK_SRC_PPLL        3u
#define RADEON_PLL_DLL_READY        (1u << 19)

/* ------------------------------------------------------------------ */
/* 2D GUI engine registers (0x1400 - 0x17ff) & Scratch / Cache.       */
/* ------------------------------------------------------------------ */
#define RADEON_DST_OFFSET           0x1404
#define RADEON_DST_PITCH            0x1408
#define RADEON_DST_WIDTH            0x140c
#define RADEON_DST_HEIGHT           0x1410
#define RADEON_SRC_X                0x1414
#define RADEON_SRC_Y                0x1418
#define RADEON_DST_X                0x141c
#define RADEON_DST_Y                0x1420
#define RADEON_SRC_PITCH_OFFSET     0x1428
#define RADEON_DST_PITCH_OFFSET     0x142c
#define RADEON_SRC_Y_X              0x1434
#define RADEON_DST_Y_X              0x1438
#define RADEON_DST_HEIGHT_WIDTH     0x143c
#define RADEON_DP_GUI_MASTER_CNTL   0x146c
#define RADEON_BRUSH_SCALE          0x1470
#define RADEON_BRUSH_Y_X            0x1474
#define RADEON_DP_BRUSH_BKGD_CLR    0x1478
#define RADEON_DP_BRUSH_FRGD_CLR    0x147c
#define RADEON_BRUSH_DATA0          0x1480
#define RADEON_BRUSH_DATA63         0x157c

#define RADEON_DST_WIDTH_X          0x1588
#define RADEON_DST_HEIGHT_WIDTH_8   0x158c
#define RADEON_SRC_X_Y              0x1590
#define RADEON_DST_X_Y              0x1594
#define RADEON_DST_WIDTH_HEIGHT     0x1598
#define RADEON_DST_WIDTH_X_INCY     0x159c
#define RADEON_DST_HEIGHT_Y         0x15a0
#define RADEON_DST_X_SUB            0x15a4
#define RADEON_DST_Y_SUB            0x15a8
#define RADEON_SRC_OFFSET           0x15ac
#define RADEON_SRC_PITCH            0x15b0
#define RADEON_DST_HEIGHT_WIDTH_BW  0x15b4

#define RADEON_CLR_CMP_CNTL         0x15c0
#define RADEON_CLR_CMP_CLR_SRC      0x15c4
#define RADEON_CLR_CMP_CLR_DST      0x15c8
#define RADEON_CLR_CMP_MASK         0x15cc

#define RADEON_DP_SRC_FRGD_CLR      0x15d8
#define RADEON_DP_SRC_BKGD_CLR      0x15dc

#define RADEON_SCRATCH_REG0         0x15e0
#define RADEON_SCRATCH_REG7         0x15fc
#define RADEON_DST_LINE_START       0x1600
#define RADEON_DST_LINE_END         0x1604
#define RADEON_DST_LINE_PATCOUNT    0x1608
#define RADEON_DST_BRES_ERR         0x1628
#define RADEON_DST_BRES_INC         0x162c
#define RADEON_DST_BRES_DEC         0x1630
#define RADEON_DST_BRES_LNTH        0x1634
#define RADEON_DST_BRES_LNTH_SUB    0x1638
#define RADEON_SC_LEFT              0x1640
#define RADEON_SC_RIGHT             0x1644
#define RADEON_SC_TOP               0x1648
#define RADEON_SC_BOTTOM            0x164c
#define RADEON_SRC_SC_RIGHT         0x1654
#define RADEON_SRC_SC_BOTTOM        0x165c

#define RADEON_DP_CNTL              0x16c0
#define RADEON_DST_X_LEFT_TO_RIGHT  (1u << 0)
#define RADEON_DST_Y_TOP_TO_BOTTOM  (1u << 1)
#define RADEON_DP_DATATYPE          0x16c4
#define RADEON_DP_MIX               0x16c8
#define RADEON_DP_WRITE_MASK        0x16cc
#define RADEON_DP_CNTL_XDIR_YDIR_YMAJOR 0x16d0

#define RADEON_DEFAULT_OFFSET       0x16e0
#define RADEON_DEFAULT_PITCH        0x16e4
#define RADEON_DEFAULT_SC_BOTTOM_RIGHT 0x16e8
#define RADEON_SC_TOP_LEFT          0x16ec
#define RADEON_SC_BOTTOM_RIGHT      0x16f0
#define RADEON_SRC_SC_BOTTOM_RIGHT  0x16f4
#define RADEON_DST_TILE             0x1700
#define RADEON_FLUSH_1              0x1704
#define RADEON_DSTCACHE_CTLSTAT     0x1714
#define RADEON_WAIT_UNTIL           0x1720
#define RADEON_ISYNC_CNTL           0x1724
#define RADEON_HOST_DATA0           0x17c0
#define RADEON_HOST_DATA7           0x17dc
#define RADEON_HOST_DATA_LAST       0x17e0

#define RADEON_RB2D_DSTCACHE_MODE   0x3428
#define RADEON_RB2D_DSTCACHE_CTLSTAT 0x342c
#define RADEON_RB3D_ZCACHE_MODE     0x3250
#define RADEON_RB3D_ZCACHE_CTLSTAT  0x3254
#define RADEON_RB3D_DSTCACHE_MODE   0x3258
#define RADEON_RB3D_DSTCACHE_CTLSTAT 0x325c

/* WAIT_UNTIL bits */
#define RADEON_WAIT_2D_IDLE         (1u << 14)
#define RADEON_WAIT_3D_IDLE         (1u << 15)
#define RADEON_WAIT_2D_IDLECLEAN    (1u << 16)
#define RADEON_WAIT_3D_IDLECLEAN    (1u << 17)
#define RADEON_WAIT_HOST_IDLECLEAN  (1u << 18)

/* ------------------------------------------------------------------ */
/* 3D / Pixel Pipeline / Render Backend / Setup / TCL (0x1c00-0x26ff).*/
/* ------------------------------------------------------------------ */
#define RADEON_FOG_TABLE_INDEX              0x1a14
#define RADEON_FOG_TABLE_DATA               0x1a18
#define RADEON_PP_MISC                      0x1c14
#define RADEON_REF_ALPHA_MASK               0x000000ffu
#define RADEON_ALPHA_TEST_OP_SHIFT          8
#define RADEON_ALPHA_TEST_OP_MASK           (7u << 8)
#define RADEON_PP_FOG_COLOR                 0x1c18
#define RADEON_RE_SOLID_COLOR               0x1c1c
#define RADEON_RB3D_BLENDCNTL               0x1c20
#define RADEON_COMB_FCN_SHIFT               12
#define RADEON_COMB_FCN_MASK                (3u << 12)
#define RADEON_SRC_BLEND_SHIFT              16
#define RADEON_SRC_BLEND_MASK               (63u << 16)
#define RADEON_DST_BLEND_SHIFT              24
#define RADEON_DST_BLEND_MASK               (63u << 24)
#define RADEON_RB3D_DEPTHOFFSET             0x1c24
#define RADEON_RB3D_DEPTHPITCH              0x1c28
#define RADEON_DEPTHPITCH_MASK              0x00001ff8u
#define RADEON_RB3D_ZSTENCILCNTL            0x1c2c
#define RADEON_DEPTH_FORMAT_MASK            0x0000000fu
#define RADEON_DEPTH_FORMAT_16BIT_INT_Z     0u
#define RADEON_DEPTH_FORMAT_24BIT_INT_Z     2u
#define RADEON_DEPTH_FORMAT_24BIT_FLOAT_Z   3u
#define RADEON_DEPTH_FORMAT_32BIT_INT_Z     4u
#define RADEON_DEPTH_FORMAT_32BIT_FLOAT_Z   5u
#define RADEON_Z_TEST_SHIFT                 4
#define RADEON_Z_TEST_MASK                  (7u << 4)
#define RADEON_STENCIL_TEST_SHIFT           12
#define RADEON_STENCIL_FAIL_SHIFT           16
#define RADEON_STENCIL_ZPASS_SHIFT          20
#define RADEON_STENCIL_ZFAIL_SHIFT          24
#define RADEON_Z_WRITE_ENABLE               (1u << 30)
#define RADEON_RB3D_DEPTHXY_OFFSET          0x1c30
#define RADEON_RB3D_CLRCMP_CNTL             0x1c34
#define RADEON_PP_CNTL                      0x1c38
#define RADEON_STIPPLE_ENABLE               (1u << 0)
#define RADEON_SCISSOR_ENABLE               (1u << 1)
#define RADEON_TEX_0_ENABLE                 (1u << 4)
#define RADEON_TEX_1_ENABLE                 (1u << 5)
#define RADEON_TEX_2_ENABLE                 (1u << 6)
#define RADEON_TEX_BLEND_0_ENABLE           (1u << 12)
#define RADEON_TEX_BLEND_1_ENABLE           (1u << 13)
#define RADEON_TEX_BLEND_2_ENABLE           (1u << 14)
#define RADEON_SPECULAR_ENABLE              (1u << 21)
#define RADEON_FOG_ENABLE                   (1u << 22)
#define RADEON_ALPHA_TEST_ENABLE            (1u << 23)
#define RADEON_RB3D_CNTL                    0x1c3c
#define RADEON_ALPHA_BLEND_ENABLE           (1u << 0)
#define RADEON_PLANE_MASK_ENABLE            (1u << 1)
#define RADEON_ROP_ENABLE                   (1u << 6)
#define RADEON_STENCIL_ENABLE               (1u << 7)
#define RADEON_Z_ENABLE                     (1u << 8)
#define RADEON_RB3D_COLOR_FORMAT_SHIFT      10
#define RADEON_COLOR_FORMAT_ARGB1555        3u
#define RADEON_COLOR_FORMAT_RGB565          4u
#define RADEON_COLOR_FORMAT_ARGB8888        6u
#define RADEON_COLOR_FORMAT_RGB332          7u
#define RADEON_COLOR_FORMAT_Y8              8u
#define RADEON_COLOR_FORMAT_ARGB4444        15u
#define RADEON_RB3D_COLOROFFSET             0x1c40
#define RADEON_COLOROFFSET_MASK             0xfffffff0u
#define RADEON_RE_WIDTH_HEIGHT              0x1c44
#define RADEON_RB3D_COLORPITCH              0x1c48
#define RADEON_COLORPITCH_MASK              0x00001ff8u
#define RADEON_COLOR_TILE_ENABLE            (1u << 16)
#define RADEON_COLOR_MICROTILE_ENABLE       (1u << 17)
#define RADEON_SE_CNTL                      0x1c4c
#define RADEON_FFACE_CULL_CCW               (1u << 0)
#define RADEON_BFACE_SOLID                  (3u << 1)
#define RADEON_FFACE_SOLID                  (3u << 3)
#define RADEON_DIFFUSE_SHADE_MASK           (3u << 8)
#define RADEON_DIFFUSE_SHADE_SOLID          (0u << 8)
#define RADEON_DIFFUSE_SHADE_FLAT           (1u << 8)
#define RADEON_DIFFUSE_SHADE_GOURAUD        (2u << 8)
#define RADEON_ZBIAS_ENABLE_TRI             (1u << 18)
#define RADEON_VPORT_XY_XFORM_ENABLE        (1u << 24)
#define RADEON_VPORT_Z_XFORM_ENABLE         (1u << 25)
#define RADEON_VTX_PIX_CENTER_OGL           (1u << 27)
#define RADEON_SE_COORD_FMT                 0x1c50
#define RADEON_VTX_XY_PRE_MULT_1_OVER_W0    (1u << 0)
#define RADEON_VTX_Z_PRE_MULT_1_OVER_W0     (1u << 1)
#define RADEON_VTX_ST0_NONPARAMETRIC        (1u << 8)
#define RADEON_VTX_ST1_NONPARAMETRIC        (1u << 9)
#define RADEON_VTX_ST2_NONPARAMETRIC        (1u << 10)
#define RADEON_VTX_ST3_NONPARAMETRIC        (1u << 11)
#define RADEON_VTX_W0_NORMALIZE             (1u << 12)
#define RADEON_VTX_W0_IS_NOT_1_OVER_W0      (1u << 16)
#define RADEON_VTX_ST0_PRE_MULT_1_OVER_W0   (1u << 17)
#define RADEON_VTX_ST1_PRE_MULT_1_OVER_W0   (1u << 19)
#define RADEON_VTX_ST2_PRE_MULT_1_OVER_W0   (1u << 21)
#define RADEON_VTX_ST3_PRE_MULT_1_OVER_W0   (1u << 23)

/* Texture units 0..2 (stride 0x18) */
#define RADEON_PP_TXFILTER_0                0x1c54
#define RADEON_PP_TXFORMAT_0                0x1c58
#define RADEON_PP_TXOFFSET_0                0x1c5c
#define RADEON_PP_TXCBLEND_0                0x1c60
#define RADEON_PP_TXABLEND_0                0x1c64
#define RADEON_PP_TFACTOR_0                 0x1c68
#define RADEON_PP_TXFILTER_1                0x1c6c
#define RADEON_PP_TXFORMAT_1                0x1c70
#define RADEON_PP_TXOFFSET_1                0x1c74
#define RADEON_PP_TXCBLEND_1                0x1c78
#define RADEON_PP_TXABLEND_1                0x1c7c
#define RADEON_PP_TFACTOR_1                 0x1c80
#define RADEON_PP_TXFILTER_2                0x1c84
#define RADEON_PP_TXFORMAT_2                0x1c88
#define RADEON_PP_TXOFFSET_2                0x1c8c
#define RADEON_PP_TXCBLEND_2                0x1c90
#define RADEON_PP_TXABLEND_2                0x1c94
#define RADEON_PP_TFACTOR_2                 0x1c98

/* Texture formats (PP_TXFORMAT bits [4:0]) */
#define RADEON_TXFORMAT_I8                  0u
#define RADEON_TXFORMAT_AI88                1u
#define RADEON_TXFORMAT_RGB332              2u
#define RADEON_TXFORMAT_ARGB1555            3u
#define RADEON_TXFORMAT_RGB565              4u
#define RADEON_TXFORMAT_ARGB4444            5u
#define RADEON_TXFORMAT_ARGB8888            6u
#define RADEON_TXFORMAT_RGBA8888            7u
#define RADEON_TXFORMAT_Y8                  8u
#define RADEON_TXFORMAT_VYUY422             10u
#define RADEON_TXFORMAT_YVYU422             11u
#define RADEON_TXFORMAT_DXT1                12u
#define RADEON_TXFORMAT_DXT23               14u
#define RADEON_TXFORMAT_DXT45               15u
#define RADEON_TXFORMAT_FORMAT_MASK         0x1fu
#define RADEON_TXFORMAT_ALPHA_IN_MAP        (1u << 6)
#define RADEON_TXFORMAT_NON_POWER2          (1u << 7)
#define RADEON_TXFORMAT_WIDTH_SHIFT         8
#define RADEON_TXFORMAT_HEIGHT_SHIFT        12
#define RADEON_TXFORMAT_ST_ROUTE_SHIFT      24
#define RADEON_TXFORMAT_CUBIC_MAP_ENABLE    (1u << 30)
#define RADEON_TXFORMAT_PERSPECTIVE_ENABLE  (1u << 31)
#define RADEON_TXO_MACRO_TILE               (1u << 2)
#define RADEON_TXO_MICRO_TILE               (1u << 3)
#define RADEON_TXO_MICRO_TILE_SQUARE        (2u << 3)
#define RADEON_TXO_OFFSET_MASK              0xffffffe0u

/* Scissor / Line / Aux 3D registers */
#define RADEON_RE_LINE_PATTERN              0x1cd0
#define RADEON_RE_LINE_STATE                0x1cd4
#define RADEON_RE_SCISSOR_TL_0              0x1cd8
#define RADEON_RE_SCISSOR_BR_0              0x1cdc
#define RADEON_PP_LUM_MATRIX                0x1d00
#define RADEON_PP_TEX_SIZE_0                0x1d04
#define RADEON_PP_TEX_PITCH_0               0x1d08
#define RADEON_PP_TEX_SIZE_1                0x1d0c
#define RADEON_PP_TEX_PITCH_1               0x1d10
#define RADEON_PP_TEX_SIZE_2                0x1d14
#define RADEON_PP_TEX_PITCH_2               0x1d18
#define RADEON_PP_CUBIC_FACES_0             0x1d24
#define RADEON_PP_CUBIC_FACES_1             0x1d28
#define RADEON_PP_CUBIC_FACES_2             0x1d2c
#define RADEON_PP_CHROMA_KEY_0              0x1d38
#define RADEON_PP_CHROMA_MASK_0             0x1d3c
#define RADEON_PP_BORDER_COLOR_0            0x1d40
#define RADEON_PP_BORDER_COLOR_1            0x1d44
#define RADEON_PP_BORDER_COLOR_2            0x1d48
#define RADEON_PP_FOG_TABLE_INDEX           0x1d50
#define RADEON_PP_FOG_TABLE_DATA            0x1d54
#define RADEON_PP_ROT_MATRIX_0              0x1d58
#define RADEON_PP_ROT_MATRIX_1              0x1d5c
#define RADEON_RB3D_STENCILREFMASK          0x1d7c
#define RADEON_RB3D_ROPCNTL                 0x1d80
#define RADEON_RB3D_PLANEMASK               0x1d84
#define RADEON_SE_VPORT_XSCALE              0x1d98
#define RADEON_SE_VPORT_XOFFSET             0x1d9c
#define RADEON_SE_VPORT_YSCALE              0x1da0
#define RADEON_SE_VPORT_YOFFSET             0x1da4
#define RADEON_SE_VPORT_ZSCALE              0x1da8
#define RADEON_SE_VPORT_ZOFFSET             0x1dac
#define RADEON_SE_ZBIAS_FACTOR              0x1db0
#define RADEON_SE_ZBIAS_CONSTANT            0x1db4
#define RADEON_SE_LINE_WIDTH                0x1db8
#define RADEON_SE_FOG_W_SCALE               0x1dbc
#define RADEON_SE_FOG_W_OFFSET              0x1dc0
#define RADEON_PP_CUBIC_OFFSET_T0_0         0x1dd0
#define RADEON_PP_CUBIC_OFFSET_T2_4         0x1e24

/* Vertex Format / Command / Setup Engine */
#define RADEON_SE_VTX_FMT                   0x2080
#define RADEON_SE_VF_CNTL                   0x2084
#define RADEON_TCL_BYPASS                   (1u << 8)

/* SE_VTX_FMT bits */
#define RADEON_SE_VTX_FMT_W0                0x00000001u
#define RADEON_SE_VTX_FMT_FPCOLOR           0x00000002u
#define RADEON_SE_VTX_FMT_FPALPHA           0x00000004u
#define RADEON_SE_VTX_FMT_PKCOLOR           0x00000008u
#define RADEON_SE_VTX_FMT_FPSPEC            0x00000010u
#define RADEON_SE_VTX_FMT_FPFOG             0x00000020u
#define RADEON_SE_VTX_FMT_PKSPEC            0x00000040u
#define RADEON_SE_VTX_FMT_ST0               0x00000080u
#define RADEON_SE_VTX_FMT_ST1               0x00000100u
#define RADEON_SE_VTX_FMT_Q1                0x00000200u
#define RADEON_SE_VTX_FMT_ST2               0x00000400u
#define RADEON_SE_VTX_FMT_Q2                0x00000800u
#define RADEON_SE_VTX_FMT_ST3               0x00001000u
#define RADEON_SE_VTX_FMT_Q3                0x00002000u
#define RADEON_SE_VTX_FMT_Q0                0x00004000u
#define RADEON_SE_VTX_FMT_BLND_SHIFT        15
#define RADEON_SE_VTX_FMT_BLND_MASK         0x00038000u
#define RADEON_SE_VTX_FMT_N0                0x00040000u
#define RADEON_SE_VTX_FMT_XY1               0x08000000u
#define RADEON_SE_VTX_FMT_Z1                0x10000000u
#define RADEON_SE_VTX_FMT_W1                0x20000000u
#define RADEON_SE_VTX_FMT_N1                0x40000000u
#define RADEON_SE_VTX_FMT_Z                 0x80000000u

/* SE_VF_CNTL bits */
#define RADEON_VF_PRIM_TYPE_MASK            0x0fu
#define RADEON_VF_PRIM_TYPE_POINT_LIST      1u
#define RADEON_VF_PRIM_TYPE_LINE_LIST       2u
#define RADEON_VF_PRIM_TYPE_LINE_STRIP      3u
#define RADEON_VF_PRIM_TYPE_TRIANGLE_LIST   4u
#define RADEON_VF_PRIM_TYPE_TRIANGLE_FAN    5u
#define RADEON_VF_PRIM_TYPE_TRIANGLE_STRIP  6u
#define RADEON_VF_PRIM_TYPE_TRIANGLE_FLAG   7u
#define RADEON_VF_PRIM_TYPE_RECTANGLE_LIST  8u
#define RADEON_VF_PRIM_TYPE_POINT_LIST_3    9u
#define RADEON_VF_PRIM_TYPE_LINE_LIST_3     10u
#define RADEON_VF_PRIM_TYPE_LINE_LOOP       12u
#define RADEON_VF_PRIM_TYPE_QUAD_LIST       13u
#define RADEON_VF_PRIM_TYPE_QUAD_STRIP      14u
#define RADEON_VF_PRIM_TYPE_POLYGON         15u
#define RADEON_VF_PRIM_WALK_SHIFT           4
#define RADEON_VF_PRIM_WALK_IND             1u
#define RADEON_VF_PRIM_WALK_LIST            2u
#define RADEON_VF_PRIM_WALK_RING            3u
#define RADEON_VF_COLOR_ORDER_RGBA          (1u << 6)
#define RADEON_VF_MAOS_ENABLE               (1u << 7)
#define RADEON_VF_RADEON_MODE               (1u << 8)
#define RADEON_VF_TCL_OUTPUT_CTL_ENA        (1u << 9)
#define R200_VF_PROG_STREAM_ENA             (1u << 10)
#define RADEON_VF_INDEX_SIZE_32             (1u << 11)
#define RADEON_VF_NUM_VERTICES_SHIFT        16

/* Hardware TCL registers (0x2200 - 0x227c) */
#define RADEON_SE_TCL_VECTOR_INDX_REG       0x2200
#define RADEON_SE_TCL_VECTOR_DATA_REG       0x2204
#define RADEON_SE_TCL_SCALAR_INDX_REG       0x2208
#define RADEON_SE_TCL_SCALAR_DATA_REG       0x220c
#define RADEON_SE_TCL_MATERIAL_EMMISSIVE_RED 0x2210
#define RADEON_SE_TCL_MATERIAL_AMBIENT_RED   0x2220
#define RADEON_SE_TCL_MATERIAL_DIFFUSE_RED   0x2230
#define RADEON_SE_TCL_MATERIAL_SPECULAR_RED  0x2240
#define RADEON_SE_TCL_SHININESS             0x2250
#define RADEON_SE_TCL_OUTPUT_VTX_FMT        0x2254
#define RADEON_SE_TCL_OUTPUT_VTX_SEL        0x2258
#define RADEON_SE_TCL_MATRIX_SELECT_0       0x225c
#define RADEON_SE_TCL_MATRIX_SELECT_1       0x2260
#define RADEON_SE_TCL_UCP_VERT_BLEND_CTL    0x2264
#define RADEON_SE_TCL_TEXTURE_PROC_CTL      0x2268
#define RADEON_SE_TCL_LIGHT_MODEL_CTL       0x226c
#define RADEON_SE_TCL_PER_LIGHT_CTL_0       0x2270
#define RADEON_SE_TCL_PER_LIGHT_CTL_1       0x2274
#define RADEON_SE_TCL_PER_LIGHT_CTL_2       0x2278
#define RADEON_SE_TCL_PER_LIGHT_CTL_3       0x227c

/* TCL Vector / Scalar RAM addresses */
#define RADEON_VS_VEC_COUNT                 128
#define RADEON_SS_SCL_COUNT                 64
#define RADEON_VS_LIGHT_AMBIENT_ADDR        64
#define RADEON_VS_LIGHT_DIFFUSE_ADDR        72
#define RADEON_VS_LIGHT_SPECULAR_ADDR       80
#define RADEON_VS_LIGHT_DIRPOS_ADDR         88
#define RADEON_VS_LIGHT_HWVSPOT_ADDR        96
#define RADEON_VS_LIGHT_ATTENUATION_ADDR    104
#define RADEON_VS_MATRIX_EYE2CLIP_ADDR      112
#define RADEON_VS_UCP_ADDR                  116
#define RADEON_VS_GLOBAL_AMBIENT_ADDR       122
#define RADEON_VS_FOG_PARAM_ADDR            123
#define RADEON_VS_EYE_VECTOR_ADDR           124

/* ------------------------------------------------------------------ */
/* R200 (Radeon 8500) 3D / VAP / HW TCL / PVS 1.1 / 6-TU / PS 1.4.   */
/* ------------------------------------------------------------------ */
#define R200_PP_CNTL_TEX_0_ENABLE           (1u << 4)
#define R200_PP_CNTL_TEX_ENABLE_MASK        (0x3fu << 4)
#define R200_PP_CNTL_TEX_BLEND_7_ENABLE     (1u << 11)
#define R200_PP_CNTL_TEX_BLEND_0_ENABLE     (1u << 12)
#define R200_PP_CNTL_MULTI_PASS_ENABLE      (1u << 19)

#define R200_RB3D_SEPARATE_ALPHA_ENABLE     (1u << 16)
#define R200_RB3D_COMB_FCN_MASK             (7u << 12)
#define R200_RB3D_DEPTHXY_OFFSET            0x1d60
#define R200_RB3D_BLENDCOLOR                0x3218
#define R200_RB3D_ABLENDCNTL                0x321c
#define R200_RB3D_CBLENDCNTL                0x3220

/* R200 RE_CNTL (overlaps R100 SE_COORD_FMT at 0x1c50) */
#define R200_RE_CNTL                        0x1c50
#define R200_RE_STIPPLE_ENABLE              (1u << 0)
#define R200_RE_SCISSOR_ENABLE              (1u << 1)
#define R200_RE_PATTERN_ENABLE              (1u << 2)
#define R200_RE_PERSPECTIVE_ENABLE          (1u << 3)
#define R200_RE_POINT_SMOOTH                (1u << 5)
#define R200_RE_SCISSOR_TL_0                0x1cd8
#define R200_RE_SCISSOR_BR_0                0x1cdc
#define R200_RE_SCISSOR_TL_1                0x1ce0
#define R200_RE_SCISSOR_BR_1                0x1ce4
#define R200_RE_SCISSOR_TL_2                0x1ce8
#define R200_RE_SCISSOR_BR_2                0x1cec
#define R200_RE_POINTSIZE                   0x2648
#define R200_RE_AUX_SCISSOR_CNTL            0x26f0
#define R200_SCISSOR_ENABLE_0               (1u << 28)
#define R200_SCISSOR_ENABLE_1               (1u << 29)
#define R200_SCISSOR_ENABLE_2               (1u << 30)

/* R200 Vertex Array Processor & Setup (0x2080 - 0x2180) */
#define R200_SE_VAP_CNTL                    0x2080
#define R200_VAP_TCL_ENABLE                 (1u << 0)
#define R200_VAP_PROG_VTX_SHADER_ENABLE     (1u << 2)
#define R200_VAP_SINGLE_BUF_STATE_ENABLE    (1u << 4)
#define R200_VAP_FORCE_W_TO_ONE             (1u << 16)
#define R200_VAP_D3D_TEX_DEFAULT            (1u << 17)
#define R200_VAP_DX_CLIP_SPACE_DEF          (1u << 22)
#define R200_VF_PRIM_POINT_SPRITES          11u
#define R200_SE_VTX_FMT_0                   0x2088
#define R200_VTX_Z0                         (1u << 0)
#define R200_VTX_W0                         (1u << 1)
#define R200_VTX_WEIGHT_COUNT_SHIFT         2
#define R200_VTX_PV_MATRIX_SEL              (1u << 5)
#define R200_VTX_N0                         (1u << 6)
#define R200_VTX_POINT_SIZE                 (1u << 7)
#define R200_VTX_DISCRETE_FOG               (1u << 8)
#define R200_VTX_SHININESS_0                (1u << 9)
#define R200_VTX_SHININESS_1                (1u << 10)
#define R200_VTX_COLOR_0_SHIFT              11
#define R200_VTX_XY1                        (1u << 28)
#define R200_VTX_Z1                         (1u << 29)
#define R200_VTX_W1                         (1u << 30)
#define R200_VTX_N1                         (1u << 31)
#define R200_SE_VTX_FMT_1                   0x208c
#define R200_SE_TCL_OUTPUT_VTX_FMT_0        0x2090
#define R200_SE_TCL_OUTPUT_VTX_FMT_1        0x2094
#define R200_SE_VTE_CNTL                    0x20b0
#define R200_VPORT_X_SCALE_ENA              (1u << 0)
#define R200_VPORT_X_OFFSET_ENA             (1u << 1)
#define R200_VPORT_Y_SCALE_ENA              (1u << 2)
#define R200_VPORT_Y_OFFSET_ENA             (1u << 3)
#define R200_VPORT_Z_SCALE_ENA              (1u << 4)
#define R200_VPORT_Z_OFFSET_ENA             (1u << 5)
#define R200_VTX_XY_FMT                     (1u << 8)
#define R200_VTX_Z_FMT                      (1u << 9)
#define R200_VTX_W0_FMT                     (1u << 10)
#define R200_VTX_W0_NORMALIZE               (1u << 11)
#define R200_VTX_ST_DENORMALIZED            (1u << 12)
#define R200_SE_VTX_NUM_ARRAYS              0x20c0
#define R200_SE_VTX_AOS_ATTR01              0x20c4
#define R200_SE_VTX_AOS_ADDR11              0x2108
#define R200_SE_VF_MAX_VTX_INDX             0x210c
#define R200_SE_VF_MIN_VTX_INDX             0x2110
#define R200_VAP_PROG_STREAM_CNTL_0         0x2150
#define R200_VAP_PROG_STREAM_CNTL_7         0x216c
#define R200_SE_VTX_STATE_CNTL              0x2180
#define R200_VAP_VSM_VTX_ASSM               0x2184
#define R200_VAP_PSC_SGN_NORM_CNTL          0x21dc
#define R200_VAP_PROG_STREAM_CNTL_EXT_0     0x21e0
#define R200_VAP_PROG_STREAM_CNTL_EXT_7     0x21fc
#define R200_VAP_PVS_STATE_FLUSH_REG        0x2284

/* R200 HW TCL & PVS 1.1 registers (0x2200 - 0x22d8) */
#define R200_VS_VEC_COUNT                   448u /* 0x000..0x1BF */
#define R200_SS_SCL_COUNT                   320u /* 0x000..0x13F */
#define R200_SE_TCL_MATRIX_SEL_0            0x2230
#define R200_SE_TCL_MATRIX_SEL_1            0x2234
#define R200_SE_TCL_MATRIX_SEL_2            0x2238
#define R200_SE_TCL_MATRIX_SEL_3            0x223c
#define R200_SE_TCL_MATRIX_SEL_4            0x2240
#define R200_SE_TCL_OUTPUT_VTX_COMP_SEL     0x2250
#define R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_0 0x2254
#define R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_1 0x2258
#define R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_2 0x225c
#define R200_SE_TCL_INPUT_VTX_VECTOR_ADDR_3 0x2260
#define R200_SE_TCL_LIGHT_MODEL_CTL_0       0x2268
#define R200_SE_TCL_LIGHT_MODEL_CTL_1       0x226c
#define R200_SE_TCL_PER_LIGHT_CTL_0         0x2270
#define R200_SE_TCL_PER_LIGHT_CTL_1         0x2274
#define R200_SE_TCL_PER_LIGHT_CTL_2         0x2278
#define R200_SE_TCL_PER_LIGHT_CTL_3         0x227c
#define R200_SE_TCL_TEX_PROC_CTL_2          0x22a8
#define R200_SE_TCL_TEX_PROC_CTL_3          0x22ac
#define R200_SE_TCL_TEX_PROC_CTL_0          0x22b0
#define R200_SE_TCL_TEX_PROC_CTL_1          0x22b4
#define R200_SE_TC_TEX_CYL_WRAP_CTL         0x22b8
#define R200_SE_TCL_UCP_VERT_BLEND_CTL      0x22c0
#define R200_SE_TCL_POINT_SPRITE_CNTL       0x22c4
#define R200_VAP_PVS_CNTL_1                 0x22d0
#define R200_VAP_PVS_CNTL_2                 0x22d4

/* R200 6-TU Texture & 2-Phase PS 1.4 Pixel Pipeline (0x2c00 - 0x2ffc) */
#define R200_PP_TXFILTER_0                  0x2c00
#define R200_PP_TXMULTI_CTL_5               0x2cbc
#define R200_PP_CNTL_X                      0x2cc4
#define R200_PP_TRI_PERF                    0x2cf8
#define R200_PP_PERF_CNTL                   0x2cfc
#define R200_PP_TXOFFSET_0                  0x2d00
#define R200_PP_CUBIC_OFFSET_F5_5           0x2d8c
#define R200_PP_TAM_DEBUG3                  0x2d9c
#define R200_PP_TFACTOR_0                   0x2ee0
#define R200_PP_TFACTOR_7                   0x2efc
#define R200_PP_TXCBLEND_0                  0x2f00
#define R200_PP_TXABLEND2_15                0x2ffc

/* Extra R200 texture formats (PP_TXFORMAT[4:0]) */
#define R200_TXFORMAT_DVDU88                18u
#define R200_TXFORMAT_LDVDU655              19u
#define R200_TXFORMAT_LDVDU8888             20u
#define R200_TXFORMAT_GR1616                21u
#define R200_TXFORMAT_ABGR8888              22u
#define R200_TXFORMAT_BGR111110             23u
#define R200_TXFORMAT_LOOKUP_DISABLE        (1u << 27)

/* Raster Engine misc */
#define RADEON_RE_TOP_LEFT                  0x26c0
#define RADEON_RE_MISC                      0x26c4
#define RADEON_RE_POINTSIZE                 0x26f0

/* DP_GUI_MASTER_CNTL fields */
#define RADEON_GMC_SRC_PITCH_OFFSET_CNTL (1u << 0)
#define RADEON_GMC_DST_PITCH_OFFSET_CNTL (1u << 1)
#define RADEON_GMC_SRC_CLIPPING          (1u << 2)
#define RADEON_GMC_DST_CLIPPING          (1u << 3)
#define RADEON_GMC_BRUSH_SHIFT           4
#define RADEON_GMC_DST_DT_SHIFT          8
#define RADEON_GMC_SRC_DT_SHIFT          12
#define RADEON_GMC_BYTE_PIX_ORDER        (1u << 14)
#define RADEON_GMC_ROP3_SHIFT            16
#define RADEON_GMC_SRC_SOURCE_SHIFT      24
#define RADEON_GMC_CLR_CMP_CNTL_DIS      (1u << 28)
#define RADEON_GMC_AUX_CLIP_DIS          (1u << 29)
#define RADEON_GMC_WR_MSK_DIS            (1u << 30)

/* Datatype codes */
#define RADEON_DST_8BPP_CI          2
#define RADEON_DST_15BPP            3
#define RADEON_DST_16BPP            4
#define RADEON_DST_24BPP            5
#define RADEON_DST_32BPP            6

#define RADEON_BRUSH_8X8_MONO_FG_BG 0
#define RADEON_BRUSH_8X8_MONO_FG_LA 1
#define RADEON_BRUSH_1X8_MONO_FG_BG 4
#define RADEON_BRUSH_1X8_MONO_FG_LA 5
#define RADEON_BRUSH_32X1_MONO_FG_BG 6
#define RADEON_BRUSH_32X1_MONO_FG_LA 7
#define RADEON_BRUSH_32X32_MONO_FG_BG 8
#define RADEON_BRUSH_32X32_MONO_FG_LA 9
#define RADEON_BRUSH_8X8_COLOR      10
#define RADEON_BRUSH_1X8_COLOR      12
#define RADEON_BRUSH_SOLID_COLOR    13
#define RADEON_BRUSH_NONE           15

#define RADEON_SRC_DATATYPE_MONO_FG_BG 0
#define RADEON_SRC_DATATYPE_MONO_FG_LA 1
#define RADEON_SRC_DATATYPE_COLOR      3

#define RADEON_SRC_SOURCE_MEMORY          2
#define RADEON_SRC_SOURCE_HOST_DATA       3
#define RADEON_SRC_SOURCE_HOST_DATA_ALIGN 4

/* clang-format on */
#endif /* VIDEO_ATI_RADEON_REGS_H */
