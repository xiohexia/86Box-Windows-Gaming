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

/* PCI identity: ATI Radeon R100 (QD = 0x5144, Radeon DDR/SDR / Radeon 7200). */
#define RADEON_PCI_VENDOR           0x1002
#define RADEON_PCI_DEVICE_R100_QD   0x5144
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
   BAR0: 64 MB linear framebuffer aperture (covers full 32/64 MB VRAM cleanly on PCI/AGP)
   BAR1: 256-byte I/O register block
   BAR2: 64 KB memory-mapped register block (R100 3D/TCL regs extend past 0x2000) */
#define RADEON_LFB_SIZE             0x04000000u /* 64 MB */
#define RADEON_IO_SIZE              0x00000100u /* 256 B */
#define RADEON_MMIO_SIZE            0x00010000u /* 64 KB */
#define RADEON_ROM_SIZE             0x00020000u /* 128 KB ROM BAR window */

#define RADEON_ROM_PATH_7200        "roms/video/ati_radeon/radeon7200_155-155mhz.VBI"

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

/* Display misc / TV / FP stubs. */
#define RADEON_FP_GEN_CNTL          0x0284
#define RADEON_FP_HORZ_STRETCH      0x028c
#define RADEON_FP_VERT_STRETCH      0x0290
#define RADEON_LVDS_GEN_CNTL        0x02d0
#define RADEON_GRPH_BUFFER_CNTL     0x02f0
#define RADEON_TMDS_TRANSMITTER_CNTL 0x02a4
#define RADEON_DISP_MISC_CNTL       0x0d00
#define RADEON_DISP_PWR_MAN         0x0d08
#define RADEON_DISP_OUTPUT_CNTL     0x0d64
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
#define RADEON_SC_TOP               0x164c
#define RADEON_SC_BOTTOM            0x1650
#define RADEON_SC_LEFT              0x1640
#define RADEON_SC_RIGHT             0x1644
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
#define RADEON_DSTCACHE_CTLSTAT     0x1714
#define RADEON_WAIT_UNTIL           0x1720
#define RADEON_ISYNC_CNTL           0x1724
#define RADEON_HOST_DATA0           0x17c0
#define RADEON_HOST_DATA7           0x17dc
#define RADEON_HOST_DATA_LAST       0x17e0
#define RADEON_DP_GUI_MASTER_CNTL_C 0x1c84
#define RADEON_DST_PITCH_OFFSET_C   0x1c80

#define RADEON_RB2D_DSTCACHE_MODE   0x3428
#define RADEON_RB2D_DSTCACHE_CTLSTAT 0x342c
#define RADEON_RB3D_ZCACHE_MODE     0x3250
#define RADEON_RB3D_ZCACHE_CTLSTAT  0x3254
#define RADEON_RB3D_DSTCACHE_MODE   0x3258
#define RADEON_RB3D_DSTCACHE_CTLSTAT 0x325c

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
